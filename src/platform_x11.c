/*
 * platform_x11.c - the windowed platform: plain Xlib, nothing else.
 *
 * The window owns a malloc'd/XImage framebuffer
 * that Nuklear's raw framebuffer backend writes into; each finished frame is
 * blitted with a single XPutImage. No OpenGL context, no XRender, no XShm, no
 * SDL/GLFW: just libX11.
 *
 * Key handling goes through an X input method when one is available (so
 * dead keys and non-US layouts produce the right characters) and falls back to
 * XLookupString, which is enough for ASCII tokens and passwords.
 */
#include "platform.h"
#include "pixfmt.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* CLAYCORD_TRACE=1 prints one line per startup step and per first frame; used
 * by CI to localise a crash on a machine we cannot debug interactively. */
static void trace(const char *what) {
    if (!getenv("CLAYCORD_TRACE")) return;
    fprintf(stderr, "trace: %s\n", what);
    fflush(stderr);
}

typedef struct {
    Display *dpy;
    Window win;
    GC gc;
    XImage *img;
    unsigned char *fb_mem;   /* the pixels XPutImage reads; owned by us */
    int screen;
    Atom wm_delete;

    XIM im;
    XIC ic;

    bool have_selection;
    char selection[8192];
} X11;

/* The channel layout of the default visual. A TrueColor visual always has
 * three non-empty masks; anything else (PseudoColor, GrayScale) cannot show the
 * UI's colours and is rejected in make_image() instead of being drawn as a
 * single-channel mess. */
static bool visual_is_truecolor(Visual *vis, int depth) {
    if (vis->class != TrueColor) return false;
    if (!vis->red_mask || !vis->green_mask || !vis->blue_mask) return false;
    return depth >= 15;
}

/* (Re)create the framebuffer and the XImage that wraps it.
 *
 * XCreateImage() does NOT allocate pixels when it is handed a NULL data
 * pointer - it stores the NULL and leaves the first draw to crash. So the
 * buffer is allocated here, handed to Xlib, and owned by this file: X is told
 * not to free it (data is cleared before XDestroyImage) and it is released
 * with free(). */
static void destroy_image(X11 *x) {
    if (x->img) {
        x->img->data = NULL;
        XDestroyImage(x->img);
        x->img = NULL;
    }
    free(x->fb_mem);
    x->fb_mem = NULL;
}

static bool make_image(Platform *p, X11 *x, int w, int h) {
    destroy_image(x);

    Visual *vis = DefaultVisual(x->dpy, x->screen);
    int depth = DefaultDepth(x->dpy, x->screen);

    if (!visual_is_truecolor(vis, depth)) {
        fprintf(stderr,
                "claycord: this X server's default visual is not TrueColor "
                "(class %d, depth %d, masks %lx/%lx/%lx).\n"
                "          Claycord needs a 15/16/24/30-bit TrueColor visual; "
                "run it on a normal desktop session\n"
                "          or point DISPLAY at one (Xvfb -screen 0 WxHx24 also "
                "works).\n",
                vis->class, depth, vis->red_mask, vis->green_mask, vis->blue_mask);
        return false;
    }

    /* XPutImage wants a row stride that is a multiple of the bitmap pad (32). */
    int bits_pp = (depth <= 16) ? 16 : 32;
    int bytes_pp = bits_pp / 8;
    int pitch = ((w * bits_pp + 31) / 32) * 4;

    unsigned char *mem = calloc((size_t)pitch * (size_t)h, 1);
    if (!mem) {
        fprintf(stderr, "claycord: out of memory for a %dx%d framebuffer\n", w, h);
        return false;
    }

    x->img = XCreateImage(x->dpy, vis, (unsigned)depth, ZPixmap, 0, (char *)mem,
                          (unsigned)w, (unsigned)h, 32, pitch);
    if (!x->img) {
        free(mem);
        return false;
    }

    trace("framebuffer allocated");
    x->fb_mem = mem;
    p->pixels = mem;
    p->width = w;
    p->height = h;
    p->pitch = pitch;
    pixfmt_pl_from_masks(&p->pl, vis->red_mask, vis->green_mask, vis->blue_mask,
                         (unsigned)bytes_pp);
    return true;
}

static Atom intern(Display *dpy, const char *name) {
    return XInternAtom(dpy, name, False);
}

/* ---- keyboard ------------------------------------------------------------ */

static void feed_key_sym(Platform *p, X11 *x, struct nk_context *ctx, KeySym ks, int down) {
    (void)p;
    (void)x;
    enum nk_keys key = NK_KEY_NONE;
    switch (ks) {
        case XK_Shift_L: case XK_Shift_R:       key = NK_KEY_SHIFT; break;
        case XK_Control_L: case XK_Control_R:   key = NK_KEY_CTRL; break;
        case XK_Alt_L: case XK_Alt_R:           key = NK_KEY_ALT; break;
        case XK_Return: case XK_KP_Enter:       key = NK_KEY_ENTER; break;
        case XK_Tab: case XK_ISO_Left_Tab:      key = NK_KEY_TAB; break;
        case XK_BackSpace:                      key = NK_KEY_BACKSPACE; break;
        case XK_Delete:                         key = NK_KEY_DEL; break;
        case XK_Left:                           key = NK_KEY_LEFT; break;
        case XK_Right:                          key = NK_KEY_RIGHT; break;
        case XK_Up:                             key = NK_KEY_UP; break;
        case XK_Down:                           key = NK_KEY_DOWN; break;
        case XK_Home:                           key = NK_KEY_TEXT_LINE_START; break;
        case XK_End:                            key = NK_KEY_TEXT_LINE_END; break;
        case XK_a:                              key = NK_KEY_TEXT_SELECT_ALL; break;
        case XK_c:                              key = NK_KEY_COPY; break;
        case XK_v:                              key = NK_KEY_PASTE; break;
        case XK_x:                              key = NK_KEY_CUT; break;
        case XK_z:                              key = NK_KEY_TEXT_UNDO; break;
        case XK_y:                              key = NK_KEY_TEXT_REDO; break;
        default: break;
    }
    if (key == NK_KEY_NONE) return;

    /* The a/c/v/x/z/y shortcuts only mean something with Ctrl held; without it
     * they are ordinary letters and must reach the text queue instead. */
    switch (key) {
        case NK_KEY_TEXT_SELECT_ALL: case NK_KEY_COPY: case NK_KEY_CUT:
        case NK_KEY_PASTE: case NK_KEY_TEXT_UNDO: case NK_KEY_TEXT_REDO:
            return; /* handled by key_press() once the modifier state is known */
        default: break;
    }
    nk_input_key(ctx, key, down ? nk_true : nk_false);
}

static void handle_key_press(Platform *p, X11 *x, struct nk_context *ctx, XKeyEvent *ke) {
    KeySym ks = NoSymbol;
    char buf[64];
    int n = 0;
    Status status = 0;

    if (x->ic) {
        n = Xutf8LookupString(x->ic, ke, buf, (int)sizeof buf - 1, &ks, &status);
    } else {
        KeySym ks2 = NoSymbol;
        n = XLookupString(ke, buf, (int)sizeof buf - 1, &ks2, NULL);
        ks = ks2;
        status = n > 0 ? XLookupChars : XLookupKeySym;
    }
    buf[n > 0 ? n : 0] = '\0';

    bool ctrl = (ke->state & ControlMask) != 0;
    bool shift = (ke->state & ShiftMask) != 0;
    (void)shift;

    feed_key_sym(p, x, ctx, ks, 1);

    if (ctrl) {
        switch (ks) {
            case XK_a: nk_input_key(ctx, NK_KEY_TEXT_SELECT_ALL, nk_true); return;
            case XK_c: nk_input_key(ctx, NK_KEY_COPY, nk_true); return;
            case XK_v: nk_input_key(ctx, NK_KEY_PASTE, nk_true); return;
            case XK_x: nk_input_key(ctx, NK_KEY_CUT, nk_true); return;
            case XK_z: nk_input_key(ctx, NK_KEY_TEXT_UNDO, nk_true); return;
            case XK_y: nk_input_key(ctx, NK_KEY_TEXT_REDO, nk_true); return;
            default: break;
        }
    }

    if (status == XLookupChars || status == XLookupBoth || (!x->ic && n > 0)) {
        for (int i = 0; i < n;) {
            nk_rune rune = 0;
            int len = nk_utf_decode(buf + i, &rune, n - i);
            if (len <= 0) break;
            nk_input_unicode(ctx, rune);
            i += len;
        }
    }
}

/* ---- clipboard ----------------------------------------------------------- */

static bool read_selection(Platform *p, X11 *x, Atom prop, char *out, size_t out_sz) {
    Atom type = None;
    int format = 0;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;

    if (XGetWindowProperty(x->dpy, x->win, prop, 0, (long)((out_sz + 3) / 4), False,
                           AnyPropertyType, &type, &format, &nitems, &after,
                           &data) != Success)
        return false;
    if (!data || format != 8) {
        if (data) XFree(data);
        return false;
    }

    size_t n = nitems < out_sz - 1 ? nitems : out_sz - 1;
    memcpy(out, data, n);
    out[n] = '\0';
    XFree(data);
    (void)p;
    return n > 0;
}

static bool clipboard_get(Platform *p, char *out, size_t out_sz) {
    X11 *x = p->impl;
    if (!x || !out || out_sz == 0) return false;
    out[0] = '\0';

    Atom clip = intern(x->dpy, "CLIPBOARD");
    Atom utf8 = intern(x->dpy, "UTF8_STRING");
    Atom prop = intern(x->dpy, "CLAYCORD_CLIPBOARD");

    XConvertSelection(x->dpy, clip, utf8, prop, x->win, CurrentTime);
    XFlush(x->dpy);

    /* Bounded wait: a paste that never answers must not freeze the UI thread. */
    for (int i = 0; i < 200; i++) {
        XEvent ev;
        if (XCheckTypedWindowEvent(x->dpy, x->win, SelectionNotify, &ev)) {
            if (ev.xselection.property == (Atom)None) return false;
            bool ok = read_selection(p, x, ev.xselection.property, out, out_sz);
            XDeleteProperty(x->dpy, x->win, ev.xselection.property);
            return ok;
        }
        usleep(2000);
    }
    return false;
}

static bool clipboard_set(Platform *p, const char *text, size_t len) {
    X11 *x = p->impl;
    if (!x || !text) return false;

    if (len >= sizeof x->selection) len = sizeof x->selection - 1;
    memcpy(x->selection, text, len);
    x->selection[len] = '\0';
    x->have_selection = true;

    XSetSelectionOwner(x->dpy, intern(x->dpy, "CLIPBOARD"), x->win, CurrentTime);
    return XGetSelectionOwner(x->dpy, intern(x->dpy, "CLIPBOARD")) == x->win;
}

/* Answer a clipboard request from another client with the text we own. */
static void serve_selection(Platform *p, X11 *x, XSelectionRequestEvent *req) {
    XSelectionEvent reply;
    memset(&reply, 0, sizeof reply);
    reply.type = SelectionNotify;
    reply.requestor = req->requestor;
    reply.selection = req->selection;
    reply.target = req->target;
    reply.property = req->property;
    reply.time = req->time;

    if (x->have_selection && req->target != (Atom)None) {
        Atom utf8 = intern(x->dpy, "UTF8_STRING");
        if (req->target == utf8 || req->target == XA_STRING) {
            XChangeProperty(x->dpy, req->requestor, req->property, req->target, 8,
                            PropModeReplace, (const unsigned char *)x->selection,
                            (int)strlen(x->selection));
        } else {
            reply.property = None; /* unsupported target */
        }
    } else {
        reply.property = None;
    }
    XSendEvent(x->dpy, req->requestor, False, 0, (XEvent *)&reply);
    XFlush(x->dpy);
    (void)p;
}

/* ---- platform API -------------------------------------------------------- */

bool platform_open(Platform *p, int width, int height, const char *title) {
    if (!p || width <= 0 || height <= 0) return false;
    memset(p, 0, sizeof *p);

    X11 *x = calloc(1, sizeof *x);
    if (!x) return false;

    x->dpy = XOpenDisplay(NULL);
    trace("display opened");
    if (!x->dpy) {
        fprintf(stderr, "claycord: cannot open display '%s' - is DISPLAY set?\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        free(x);
        return false;
    }

    x->screen = DefaultScreen(x->dpy);
    Window root = RootWindow(x->dpy, x->screen);
    Visual *vis = DefaultVisual(x->dpy, x->screen);
    unsigned depth = (unsigned)DefaultDepth(x->dpy, x->screen);

    XSetWindowAttributes swa;
    memset(&swa, 0, sizeof swa);
    swa.background_pixel = BlackPixel(x->dpy, x->screen);
    swa.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                     KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
                     PointerMotionMask | EnterWindowMask | LeaveWindowMask |
                     FocusChangeMask | KeymapStateMask;

    x->win = XCreateWindow(x->dpy, root, 0, 0, (unsigned)width, (unsigned)height, 0,
                           (int)depth, InputOutput, vis,
                           CWBackPixel | CWEventMask, &swa);
    if (!x->win) {
        fprintf(stderr, "claycord: XCreateWindow failed\n");
        XCloseDisplay(x->dpy);
        free(x);
        return false;
    }

    trace("window created");
    XStoreName(x->dpy, x->win, title ? title : "Claycord");
    x->wm_delete = intern(x->dpy, "WM_DELETE_WINDOW");
    XSetWMProtocols(x->dpy, x->win, &x->wm_delete, 1);

    x->gc = XCreateGC(x->dpy, x->win, 0, NULL);

    /* Input method: needed for anything beyond plain ASCII. Failure is fine. */
    XSetLocaleModifiers("");
    x->im = XOpenIM(x->dpy, NULL, NULL, NULL);
    if (x->im) {
        x->ic = XCreateIC(x->im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                          XNClientWindow, x->win, XNFocusWindow, x->win, NULL);
        if (!x->ic) {
            XCloseIM(x->im);
            x->im = NULL;
        }
    }

    trace("input method created");
    p->impl = x;
    p->headless = false;
    p->focused = true;

    if (!make_image(p, x, width, height)) {
        fprintf(stderr, "claycord: could not create the framebuffer image\n");
        platform_shutdown(p);
        return false;
    }

    trace("framebuffer image created");
    XMapWindow(x->dpy, x->win);
    XFlush(x->dpy);
    trace("window mapped");
    return true;
}

bool platform_poll(Platform *p, struct nk_context *ctx) {
    X11 *x = p->impl;
    if (!x) return false;

    while (XPending(x->dpy)) {
        XEvent ev;
        XNextEvent(x->dpy, &ev);

        if (x->ic && XFilterEvent(&ev, x->win)) continue;

        switch (ev.type) {
            case Expose:
                break; /* the whole window is repainted every frame */

            case ClientMessage:
                if ((Atom)ev.xclient.data.l[0] == x->wm_delete) p->quit = true;
                break;

            case ConfigureNotify: {
                int nw = ev.xconfigure.width;
                int nh = ev.xconfigure.height;
                if (nw != p->width || nh != p->height) {
                    if (make_image(p, x, nw, nh)) {
                        p->resized = true;
                        nk_set_display_size(ctx, (float)nw, (float)nh);
                    }
                }
            } break;

            case KeyPress:
                handle_key_press(p, x, ctx, &ev.xkey);
                break;

            case KeyRelease: {
                KeySym ks = XLookupKeysym(&ev.xkey, 0);
                feed_key_sym(p, x, ctx, ks, 0);
            } break;

            case ButtonPress:
                if (ev.xbutton.button == Button1) {
                    nk_input_button(ctx, NK_BUTTON_LEFT, ev.xbutton.x, ev.xbutton.y, nk_true);
                    nk_input_motion(ctx, ev.xbutton.x, ev.xbutton.y);
                } else if (ev.xbutton.button == Button3) {
                    nk_input_button(ctx, NK_BUTTON_RIGHT, ev.xbutton.x, ev.xbutton.y, nk_true);
                } else if (ev.xbutton.button == Button4) {
                    nk_input_scroll(ctx, nk_vec2(0.0f, 1.0f));
                } else if (ev.xbutton.button == Button5) {
                    nk_input_scroll(ctx, nk_vec2(0.0f, -1.0f));
                }
                break;

            case ButtonRelease:
                if (ev.xbutton.button == Button1)
                    nk_input_button(ctx, NK_BUTTON_LEFT, ev.xbutton.x, ev.xbutton.y, nk_false);
                else if (ev.xbutton.button == Button3)
                    nk_input_button(ctx, NK_BUTTON_RIGHT, ev.xbutton.x, ev.xbutton.y, nk_false);
                break;

            case MotionNotify:
                nk_input_motion(ctx, ev.xmotion.x, ev.xmotion.y);
                break;

            case FocusIn:
                p->focused = true;
                if (x->ic) XSetICFocus(x->ic);
                break;

            case FocusOut:
                p->focused = false;
                if (x->ic) XUnsetICFocus(x->ic);
                break;

            case SelectionRequest:
                serve_selection(p, x, &ev.xselectionrequest);
                break;

            case SelectionClear:
                x->have_selection = false;
                break;

            default:
                break;
        }
    }
    return !p->quit;
}

void platform_present(Platform *p) {
    X11 *x = p->impl;
    if (!x || !x->img) return;

    XPutImage(x->dpy, x->win, x->gc, x->img, 0, 0, 0, 0,
              (unsigned)p->width, (unsigned)p->height);
    XFlush(x->dpy);
    static int presented;
    if (!presented) {
        presented = 1;
        trace("first frame presented");
    }
}

void platform_shutdown(Platform *p) {
    if (!p) return;
    X11 *x = p->impl;
    if (!x) return;

    destroy_image(x);
    if (x->ic) XDestroyIC(x->ic);
    if (x->im) XCloseIM(x->im);
    if (x->gc) XFreeGC(x->dpy, x->gc);
    if (x->win) XDestroyWindow(x->dpy, x->win);
    if (x->dpy) XCloseDisplay(x->dpy);
    free(x);

    p->impl = NULL;
    p->pixels = NULL;
}

bool platform_clipboard_get(Platform *p, char *out, size_t out_sz) {
    return clipboard_get(p, out, out_sz);
}

bool platform_clipboard_set(Platform *p, const char *text, size_t len) {
    return clipboard_set(p, text, len);
}
