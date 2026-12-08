/*
 * platform_x11.c - the windowed platform: plain Xlib, nothing else.
 *
 * The UI draws into an RGBA buffer this file owns; each finished frame is
 * The window presents through OpenGL/GLX when the server has it: the whole
 * frame is composited on the CPU (that is where the glyph atlas and the text
 * run) and then handed to the GPU as one texture upload. Without GL - a bare
 * Xvfb, an old server - it falls back to converting the pixels to the
 * server's TrueColor layout and pushing them with a single XPutImage, which
 * costs a full-frame conversion and a megabyte-scale copy through the X
 * socket every frame. No XRender, no XShm, no SDL/GLFW.
 *
 * Key handling goes through an X input method when one is available, so dead
 * keys, compose sequences and non-US layouts produce the right UTF-8, and
 * falls back to XLookupString.
 */
#include "platform.h"
#include "pngwrite.h"
#include "pixfmt.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef CLAYCORD_OPENGL
#include <GL/gl.h>
#include <GL/glx.h>
#endif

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
    XImage *img;             /* wraps img_mem, in the server's pixel layout */
    unsigned char *img_mem;
    unsigned char *rgba;     /* what the UI draws into */
    int screen;
    Atom wm_delete;
    PixelLayout pl;
    int bytes_pp;

    XIM im;
    XIC ic;

    bool have_selection;
    char selection[8192];
    /* A picture put on the clipboard ("Copy Image"): PNG bytes we own and
     * answer image/png requests with. */
    unsigned char *selection_png;
    size_t selection_png_len;

    /* Drag and drop (XDND): the source window of the drag in progress and the
     * files it handed over, waiting for the UI to pick them up. */
    Atom xdnd_aware, xdnd_enter, xdnd_position, xdnd_status, xdnd_drop,
         xdnd_finished, xdnd_selection, xdnd_type_list, xdnd_text_plain,
         xdnd_action_copy, xdnd_drop_prop, xdnd_leave;
    Window xdnd_source;
    /* Some sources have no text/uri-list and only serve text/plain; ask once. */
    bool drop_tried_plain;
    Window drop_owner;
    bool drop_active;   /* a drag is over the window right now */
    char drops[8][512];
    int drop_head, drop_tail;

#ifdef CLAYCORD_OPENGL
    GLXContext gl_ctx;
    GLuint gl_tex;
    int gl_w, gl_h;
    bool gl_ok;          /* context current on this window */
    const char *gl_renderer;
#endif
} X11;

#ifdef CLAYCORD_OPENGL
/* Defined further down, next to the present path they belong to; platform_open()
 * needs the first of them before the window is mapped. */
static bool gl_start(Platform *p, X11 *x);
static void gl_stop(X11 *x);
static bool gl_present(Platform *p, X11 *x);
#endif

static bool visual_is_truecolor(Visual *vis, int depth) {
    if (vis->class != TrueColor) return false;
    if (!vis->red_mask || !vis->green_mask || !vis->blue_mask) return false;
    return depth >= 15;
}

static void destroy_image(X11 *x) {
    if (x->img) {
        x->img->data = NULL;
        XDestroyImage(x->img);
        x->img = NULL;
    }
    free(x->img_mem);
    x->img_mem = NULL;
    free(x->rgba);
    x->rgba = NULL;
}

/* The pixel buffer the UI draws into, and the size the Platform reports. */
static bool alloc_framebuffer(Platform *p, X11 *x, int w, int h) {
    if (x->rgba && p->width == w && p->height == h) return true;

    /* A resize must not flash black. The new buffer starts as a copy of the
     * old picture (clipped to the overlap, the rest filled with the app
     * background), so even the frame between the resize and the next paint
     * shows a plausible window instead of a void. */
    unsigned char *fresh = calloc((size_t)w * (size_t)h * 4u, 1);
    if (!fresh) {
        fprintf(stderr, "claycord: out of memory for a %dx%d framebuffer\n", w, h);
        return false;
    }
    if (x->rgba && p->width > 0 && p->height > 0) {
        int cw = p->width < w ? p->width : w;
        int ch = p->height < h ? p->height : h;
        for (int y = 0; y < ch; y++)
            memcpy(fresh + (size_t)y * (size_t)w * 4u,
                   x->rgba + (size_t)y * (size_t)p->width * 4u,
                   (size_t)cw * 4u);
    }
    free(x->rgba);
    x->rgba = fresh;
    p->pixels = x->rgba;
    p->width = w;
    p->height = h;
    p->pitch = w * 4;
    return true;
}

/* (Re)create the framebuffer and the XImage that wraps it. XCreateImage()
 * stores the data pointer it is given and does not copy, so the buffer is
 * allocated here and released here. */
static bool make_image(Platform *p, X11 *x, int w, int h) {
    if (x->img) {
        x->img->data = NULL;
        XDestroyImage(x->img);
        x->img = NULL;
    }
    free(x->img_mem);
    x->img_mem = NULL;

    Visual *vis = DefaultVisual(x->dpy, x->screen);
    int depth = DefaultDepth(x->dpy, x->screen);

    if (!visual_is_truecolor(vis, depth)) {
        fprintf(stderr,
                "claycord: this X server's default visual is not TrueColor "
                "(class %d, depth %d, masks %lx/%lx/%lx).\n"
                "          Claycord needs a 15/16/24/30-bit TrueColor visual; run it "
                "on a normal desktop session\n"
                "          or point DISPLAY at one (Xvfb -screen 0 WxHx24 also "
                "works).\n",
                vis->class, depth, vis->red_mask, vis->green_mask, vis->blue_mask);
        return false;
    }

    int bits_pp = (depth <= 16) ? 16 : 32;
    int bytes_pp = bits_pp / 8;
    int pitch = ((w * bits_pp + 31) / 32) * 4;

    unsigned char *mem = calloc((size_t)pitch * (size_t)h, 1);
    if (!mem) {
        fprintf(stderr, "claycord: out of memory for a %dx%d framebuffer\n", w, h);
        return false;
    }
    if (!alloc_framebuffer(p, x, w, h)) {
        free(mem);
        return false;
    }

    x->img = XCreateImage(x->dpy, vis, (unsigned)depth, ZPixmap, 0, (char *)mem,
                          (unsigned)w, (unsigned)h, 32, pitch);
    if (!x->img) {
        free(mem);
        return false;
    }

    trace("framebuffer allocated");
    x->img_mem = mem;
    x->bytes_pp = bytes_pp;
    pixfmt_pl_from_masks(&x->pl, vis->red_mask, vis->green_mask, vis->blue_mask,
                         (unsigned)bytes_pp);
    return true;
}

static Atom intern(Display *dpy, const char *name) {
    return XInternAtom(dpy, name, False);
}

/* ---- keyboard ------------------------------------------------------------ */

/* Map an X keysym to one of our named keys, or 0. */
static int key_from_keysym(KeySym ks) {
    switch (ks) {
        case XK_Left:   return PK_LEFT;
        case XK_Right:  return PK_RIGHT;
        case XK_Up:     return PK_UP;
        case XK_Down:   return PK_DOWN;
        case XK_Home:   return PK_HOME;
        case XK_End:    return PK_END;
        case XK_Page_Up:   return PK_PAGEUP;
        case XK_Page_Down: return PK_PAGEDOWN;
        case XK_BackSpace: return PK_BACKSPACE;
        case XK_Delete:    return PK_DELETE;
        case XK_Return:
        case XK_KP_Enter:  return PK_ENTER;
        case XK_Tab:
        case XK_ISO_Left_Tab: return PK_TAB;
        case XK_Escape:    return PK_ESCAPE;
        case XK_Shift_L:
        case XK_Shift_R:   return PK_SHIFT;
        case XK_Control_L:
        case XK_Control_R: return PK_CTRL;
        case XK_Alt_L:
        case XK_Alt_R:     return PK_ALT;
        default: return 0;
    }
}

static void sync_modifiers(Platform *p, unsigned state) {
    p->shift = (state & ShiftMask) != 0;
    p->ctrl = (state & ControlMask) != 0;
    p->alt = (state & Mod1Mask) != 0;
    p->key_down[PK_SHIFT] = p->shift;
    p->key_down[PK_CTRL] = p->ctrl;
    p->key_down[PK_ALT] = p->alt;
}

static void handle_key_press(Platform *p, X11 *x, XKeyEvent *ke) {
    KeySym ks = NoSymbol;
    char buf[64];
    int n = 0;
    Status status = 0;

    sync_modifiers(p, ke->state);

    /* Ctrl/Alt + a key is a shortcut, and it is read from the physical key
     * before the input method is asked anything: XIM turns Ctrl+V into a
     * control character (0x16) or swallows the event outright, which is why
     * pasting needed luck and usually did nothing. Ctrl+Shift+<letter> takes
     * the same path, so Ctrl+V still pastes with Shift held by accident. */
    if (p->ctrl || p->alt) {
        KeySym plain = XLookupKeysym(ke, 0);
        if (plain >= 0x20 && plain < 0x7f) {
            int ch = tolower((int)plain);
            if (!p->key_down[ch]) p->key_pressed[ch] = true;
            p->key_down[ch] = true;
            return;
        }
    }

    if (x->ic) {
        n = Xutf8LookupString(x->ic, ke, buf, (int)sizeof buf - 1, &ks, &status);
    } else {
        KeySym ks2 = NoSymbol;
        n = XLookupString(ke, buf, (int)sizeof buf - 1, &ks2, NULL);
        ks = ks2;
        status = n > 0 ? XLookupChars : XLookupKeySym;
    }
    if (n < 0) n = 0;
    buf[n] = '\0';

    int key = key_from_keysym(ks);
    if (key) {
        if (!p->key_down[key]) p->key_pressed[key] = true;
        p->key_down[key] = true;
        if (!p->ctrl && !p->alt) return; /* modifiers/specials: no text */
        if (!p->ctrl) return;
    }

    /* Ctrl+<letter> shortcuts still need to be visible to the UI. */
    if (key == 0 && ks >= 0x20 && ks < 0x7f) {
        int ch = tolower((int)ks);
        if (!p->key_down[ch]) p->key_pressed[ch] = true;
        p->key_down[ch] = true;
    }

    if (p->ctrl || p->alt) return; /* a shortcut, not a character */

    if (status == XLookupChars || status == XLookupBoth || (!x->ic && n > 0)) {
        /* Append the UTF-8 as-is: the font layer decodes and shapes it. */
        for (int i = 0; i < n && p->text_len < PL_TEXT_MAX - 1; i++)
            p->text[p->text_len++] = buf[i];
        p->text[p->text_len] = '\0';
    }
}

static void handle_key_release(Platform *p, XKeyEvent *ke) {
    KeySym ks = XLookupKeysym(ke, 0);
    sync_modifiers(p, ke->state);
    int key = key_from_keysym(ks);
    if (key) p->key_down[key] = false;
    if (ks >= 0x20 && ks < 0x7f) p->key_down[tolower((int)ks)] = false;
}

/* ---- clipboard ----------------------------------------------------------- */

/* Wait (briefly) for the SelectionNotify answering our request. A paste that
 * never answers must not freeze the UI thread. */
static bool selection_wait(X11 *x, Atom prop) {
    for (int i = 0; i < 200; i++) {
        XEvent ev;
        while (XCheckTypedWindowEvent(x->dpy, x->win, SelectionNotify, &ev)) {
            if (ev.xselection.property == None) return false;
            if (ev.xselection.property == prop) return true;
        }
        usleep(2000);
    }
    return false;
}

static bool read_selection(X11 *x, Atom prop, char *out, size_t out_sz) {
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
    return n > 0;
}

/* The whole property as bytes. Used for images, which do not fit the text
 * helper's fixed buffer. */
static unsigned char *selection_bytes(X11 *x, Atom prop, size_t *len) {
    Atom type = None;
    int format = 0;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;
    long words = (long)((64u * 1024u * 1024u) / 4u);

    *len = 0;
    if (XGetWindowProperty(x->dpy, x->win, prop, 0, words, True,
                           AnyPropertyType, &type, &format, &nitems, &after,
                           &data) != Success || !data) {
        if (data) XFree(data);
        XDeleteProperty(x->dpy, x->win, prop);
        return NULL;
    }
    unsigned char *copy = NULL;
    if (format == 8 && nitems > 0 && after == 0) {
        copy = malloc(nitems);
        if (copy) {
            memcpy(copy, data, nitems);
            *len = nitems;
        }
    }
    XFree(data);
    XDeleteProperty(x->dpy, x->win, prop);
    return copy;
}

static Atom *selection_atoms(X11 *x, Atom prop, int *count) {
    Atom type = None;
    int format = 0;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = NULL;

    *count = 0;
    if (XGetWindowProperty(x->dpy, x->win, prop, 0, 256, True, XA_ATOM,
                           &type, &format, &nitems, &after, &data) != Success ||
        !data || format != 32 || nitems == 0 || after != 0) {
        if (data) XFree(data);
        XDeleteProperty(x->dpy, x->win, prop);
        return NULL;
    }
    Atom *copy = malloc(nitems * sizeof *copy);
    if (copy) {
        memcpy(copy, data, nitems * sizeof *copy);
        *count = (int)nitems;
    }
    XFree(data);
    XDeleteProperty(x->dpy, x->win, prop);
    return copy;
}

static bool atom_has(const Atom *a, int n, Atom want) {
    for (int i = 0; i < n; i++)
        if (a[i] == want) return true;
    return false;
}

/* file://host/path -> /path, with %XX escapes decoded. */
static bool uri_path(const char *p, size_t len, char *out, size_t cap) {
    if (!p || len <= 7 || strncmp(p, "file://", 7) != 0 || cap == 0) return false;
    const char *path = p + 7;
    size_t plen = len - 7;
    if (plen >= 10 && strncmp(path, "localhost/", 10) == 0) {
        path += 9;
        plen -= 9;
    }
    size_t o = 0;
    for (size_t i = 0; i < plen && o + 1 < cap; i++) {
        if (path[i] == '%' && i + 2 < plen) {
            char hex[3] = {path[i + 1], path[i + 2], 0};
            char *end = NULL;
            long v = strtol(hex, &end, 16);
            if (end && *end == 0) {
                out[o++] = (char)v;
                i += 2;
                continue;
            }
        }
        out[o++] = path[i];
    }
    out[o] = '\0';
    return o > 0;
}

/* text/uri-list is one URI per line; x-special/gnome-copied-files starts with
 * "copy" or "cut" and then carries the same list. Anything that is not a local
 * file (http:// from a copied link) is ignored, so the text paste still works. */
static int parse_uri_list(const char *list, size_t len, char (*out)[512], int max) {
    int n = 0;
    const char *p = list, *end = list + len;
    while (p < end && n < max) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = eol ? eol : end;
        size_t l = (size_t)(line_end - p);
        while (l > 0 && (p[l - 1] == '\r' || p[l - 1] == ' ' || p[l - 1] == '\t'))
            l--;
        if (l > 7 && p[0] != '#' && uri_path(p, l, out[n], 512)) n++;
        if (!eol) break;
        p = eol + 1;
    }
    return n;
}

static bool save_clipboard_image(const unsigned char *data, size_t len,
                                 const char *ext, char *out, size_t cap) {
    if (!data || len == 0 || !ext || !ext[0]) return false;
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || !dir[0]) dir = "/tmp";
    char tmpl[600];
    snprintf(tmpl, sizeof tmpl, "%s/%sXXXXXX%s", dir, PLATFORM_PASTE_PREFIX, ext);
    int fd = mkstemps(tmpl, (int)strlen(ext));
    if (fd < 0) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w <= 0) {
            close(fd);
            unlink(tmpl);
            return false;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0) {
        unlink(tmpl);
        return false;
    }
    int wr = snprintf(out, cap, "%s", tmpl);
    if (wr < 0 || (size_t)wr >= cap) {
        unlink(tmpl);
        return false;
    }
    return true;
}

/* What a clipboard owner is willing to hand over. Asking only for UTF8_STRING
 * (the old behaviour) meant a browser that offered text/plain, or a "copy link
 * address" that offered nothing but text/uri-list, pasted nothing at all -
 * which is how a link ended up "not pasting". */
static bool clipboard_get(Platform *p, char *out, size_t out_sz) {
    X11 *x = p->impl;
    if (!x || !out || out_sz == 0) return false;
    out[0] = '\0';

    Atom clip = intern(x->dpy, "CLIPBOARD");
    Atom prop = intern(x->dpy, "CLAYCORD_CLIPBOARD");
    Atom targets = intern(x->dpy, "TARGETS");
    Atom prop_t = intern(x->dpy, "CLAYCORD_CLIPBOARD_TARGETS");

    /* Which text flavours are on offer? */
    Atom *have = NULL;
    int nt = 0;
    XConvertSelection(x->dpy, clip, targets, prop_t, x->win, CurrentTime);
    XFlush(x->dpy);
    if (selection_wait(x, prop_t)) {
        have = selection_atoms(x, prop_t, &nt);
        XDeleteProperty(x->dpy, x->win, prop_t);
    }

    static const char *wanted[] = {"UTF8_STRING", "text/plain;charset=utf-8",
                                   "text/plain", "STRING", "text/uri-list"};
    for (size_t i = 0; i < sizeof wanted / sizeof wanted[0]; i++) {
        Atom target = intern(x->dpy, wanted[i]);
        /* Without a TARGETS answer, try them in order anyway. */
        if (have && nt > 0 && !atom_has(have, nt, target)) continue;
        XConvertSelection(x->dpy, clip, target, prop, x->win, CurrentTime);
        XFlush(x->dpy);
        if (!selection_wait(x, prop)) {
            XDeleteProperty(x->dpy, x->win, prop);
            continue;
        }
        bool ok = read_selection(x, prop, out, out_sz);
        XDeleteProperty(x->dpy, x->win, prop);
        if (!ok) continue;
        /* text/uri-list is one URI per line, and a "copy link" may still carry
         * a file:// URI: hand back the first line, scheme and all, as text. */
        if (strcmp(wanted[i], "text/uri-list") == 0) {
            char *nl = strpbrk(out, "\r\n");
            if (nl) *nl = '\0';
        }
        if (have) free(have);
        return out[0] != '\0';
    }
    if (have) free(have);
    return false;
}

int platform_clipboard_get_files(Platform *p, char (*out)[512], int max) {
    X11 *x = p ? p->impl : NULL;
    if (!x || !out || max <= 0) return 0;

    Atom clip = intern(x->dpy, "CLIPBOARD");
    Atom targets = intern(x->dpy, "TARGETS");
    Atom prop = intern(x->dpy, "CLAYCORD_CLIPBOARD_FILES");

    XConvertSelection(x->dpy, clip, targets, prop, x->win, CurrentTime);
    XFlush(x->dpy);
    if (!selection_wait(x, prop)) return 0;
    int nt = 0;
    Atom *have = selection_atoms(x, prop, &nt);
    if (!have) return 0;

    int result = 0;
    Atom uri_list = intern(x->dpy, "text/uri-list");
    Atom gnome = intern(x->dpy, "x-special/gnome-copied-files");
    Atom files_target = atom_has(have, nt, uri_list) ? uri_list
                        : atom_has(have, nt, gnome) ? gnome : None;
    if (files_target != None) {
        XConvertSelection(x->dpy, clip, files_target, prop, x->win, CurrentTime);
        XFlush(x->dpy);
        if (selection_wait(x, prop)) {
            size_t n = 0;
            unsigned char *data = selection_bytes(x, prop, &n);
            if (data) {
                result = parse_uri_list((const char *)data, n, out, max);
                free(data);
            }
        }
        if (result > 0) {
            free(have);
            return result;
        }
    }

    /* A screenshot or "Copy image": ask for the picture bytes and drop them
     * into the same private temp file an attachment uses. */
    static const struct { const char *mime; const char *ext; } images[] = {
        {"image/png", ".png"}, {"image/jpeg", ".jpg"},
        {"image/jpg", ".jpg"}, {"image/gif", ".gif"},
    };
    for (size_t i = 0; i < sizeof images / sizeof images[0]; i++) {
        Atom want = intern(x->dpy, images[i].mime);
        if (!atom_has(have, nt, want)) continue;
        XConvertSelection(x->dpy, clip, want, prop, x->win, CurrentTime);
        XFlush(x->dpy);
        if (!selection_wait(x, prop)) continue;
        size_t n = 0;
        unsigned char *data = selection_bytes(x, prop, &n);
        if (!data) continue;
        if (save_clipboard_image(data, n, images[i].ext, out[0], 512)) result = 1;
        free(data);
        if (result) break;
    }

    free(have);
    return result;
}

static bool clipboard_set(Platform *p, const char *text, size_t len) {
    X11 *x = p->impl;
    if (!x || !text) return false;

    if (len >= sizeof x->selection) len = sizeof x->selection - 1;
    memcpy(x->selection, text, len);
    x->selection[len] = '\0';
    x->have_selection = true;
    free(x->selection_png);
    x->selection_png = NULL;
    x->selection_png_len = 0;

    XSetSelectionOwner(x->dpy, intern(x->dpy, "CLIPBOARD"), x->win, CurrentTime);
    return XGetSelectionOwner(x->dpy, intern(x->dpy, "CLIPBOARD")) == x->win;
}

static void serve_selection(X11 *x, XSelectionRequestEvent *req) {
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
        Atom png = intern(x->dpy, "image/png");
        Atom targets = intern(x->dpy, "TARGETS");
        if (req->target == png && x->selection_png && x->selection_png_len) {
            XChangeProperty(x->dpy, req->requestor, req->property, png, 8,
                            PropModeReplace, x->selection_png,
                            (int)x->selection_png_len);
        } else if (req->target == targets) {
            Atom offered[3];
            int n = 0;
            offered[n++] = utf8;
            offered[n++] = XA_STRING;
            if (x->selection_png && x->selection_png_len) offered[n++] = png;
            XChangeProperty(x->dpy, req->requestor, req->property, XA_ATOM, 32,
                            PropModeReplace, (const unsigned char *)offered, n);
        } else if (req->target == utf8 || req->target == XA_STRING) {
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
}

/* ---- platform API -------------------------------------------------------- */

/* The renderer is picked before the window exists: a GLX context can only be
 * made current on a window that is already there, so the choice has to be known
 * by the time platform_open gets to it. */
static PlatformRenderer g_want_renderer = PLATFORM_RENDERER_CPU;
static PlatformRenderer g_have_renderer = PLATFORM_RENDERER_CPU;
static char g_renderer_name[96] = "CPU";

void platform_set_renderer(PlatformRenderer which) {
    g_want_renderer = which == PLATFORM_RENDERER_GPU ? PLATFORM_RENDERER_GPU
                                                     : PLATFORM_RENDERER_CPU;
}

PlatformRenderer platform_renderer(void) { return g_have_renderer; }

const char *platform_renderer_name(void) { return g_renderer_name; }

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
    /* NorthWest gravity: on resize the server moves the pixels that are
     * already in the window instead of clearing the whole thing to the
     * background. Without this every resize frame is black until our next
     * paint arrives, which is exactly the flicker you see while dragging a
     * window edge. */
    swa.bit_gravity = NorthWestGravity;
    swa.event_mask = ExposureMask | StructureNotifyMask | KeyPressMask |
                     KeyReleaseMask | ButtonPressMask | ButtonReleaseMask |
                     PointerMotionMask | EnterWindowMask | LeaveWindowMask |
                     FocusChangeMask | KeymapStateMask;

    x->win = XCreateWindow(x->dpy, root, 0, 0, (unsigned)width, (unsigned)height, 0,
                           (int)depth, InputOutput, vis,
                           CWBackPixel | CWBitGravity | CWEventMask, &swa);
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

    /* Announce that this window takes drops, so a file manager will offer
     * them. Version 5 is what every current toolkit speaks. */
    x->xdnd_aware = intern(x->dpy, "XdndAware");
    x->xdnd_enter = intern(x->dpy, "XdndEnter");
    x->xdnd_position = intern(x->dpy, "XdndPosition");
    x->xdnd_status = intern(x->dpy, "XdndStatus");
    x->xdnd_drop = intern(x->dpy, "XdndDrop");
    x->xdnd_finished = intern(x->dpy, "XdndFinished");
    x->xdnd_selection = intern(x->dpy, "XdndSelection");
    x->xdnd_type_list = intern(x->dpy, "text/uri-list");
    x->xdnd_text_plain = intern(x->dpy, "text/plain");
    x->xdnd_action_copy = intern(x->dpy, "XdndActionCopy");
    x->xdnd_drop_prop = intern(x->dpy, "CLAYCORD_DROP");
    x->xdnd_leave = intern(x->dpy, "XdndLeave");
    {
        Atom version = 5;
        XChangeProperty(x->dpy, x->win, x->xdnd_aware, XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)&version, 1);
    }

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

    bool gl = false;
    g_have_renderer = PLATFORM_RENDERER_CPU;
#ifdef CLAYCORD_OPENGL
    /* The window has to exist before a GLX context can be made current on it,
     * so this happens here rather than before XCreateWindow. Asking for the GPU
     * is not a promise that it is there: a server without GLX, or a driver that
     * will not give a context, leaves the CPU path in place. */
    if (g_want_renderer == PLATFORM_RENDERER_GPU) {
        /* The GPU path still draws with the software rasteriser into this
         * buffer; it only replaces the per-pixel blit with a texture upload. */
        gl = gl_start(p, x);
        if (!gl) {
            trace("OpenGL unavailable");
            fprintf(stderr, "claycord: GPU renderer unavailable here, "
                            "using the CPU renderer\n");
        }
    }
#else
    if (g_want_renderer == PLATFORM_RENDERER_GPU)
        fprintf(stderr, "claycord: this build has no OpenGL, "
                        "using the CPU renderer\n");
    trace("built without OpenGL");
#endif
    g_have_renderer = gl ? PLATFORM_RENDERER_GPU : PLATFORM_RENDERER_CPU;
#ifdef CLAYCORD_OPENGL
    if (gl) {
        snprintf(g_renderer_name, sizeof g_renderer_name, "GPU (%s)",
                 x->gl_renderer ? x->gl_renderer : "OpenGL");
    } else
#endif
    {
        snprintf(g_renderer_name, sizeof g_renderer_name, "CPU");
    }
    fprintf(stderr, "claycord: renderer: %s\n", g_renderer_name);

    if (gl) {
        if (!alloc_framebuffer(p, x, width, height)) {
            platform_shutdown(p);
            return false;
        }
        trace("OpenGL framebuffer allocated");
    } else if (!make_image(p, x, width, height)) {
        fprintf(stderr, "claycord: could not create the framebuffer image\n");
        platform_shutdown(p);
        return false;
    }

    trace("framebuffer ready");
    XMapWindow(x->dpy, x->win);
    XFlush(x->dpy);
    trace("window mapped");
    return true;
}

/* Resize whichever present path is in use. */
static bool fb_resize(Platform *p, X11 *x, int w, int h) {
#ifdef CLAYCORD_OPENGL
    if (x->gl_ok) return alloc_framebuffer(p, x, w, h);
#endif
    return make_image(p, x, w, h);
}

/* ---- drag and drop (XDND) ------------------------------------------------
 * A file manager asks the window whether it takes drops (the XdndAware
 * property), sends XdndPosition while the pointer is over it and XdndDrop when
 * the button is released. The payload arrives as text/uri-list through the
 * XdndSelection, which is a normal X selection conversion, so it is read in the
 * SelectionNotify that follows. Paths are queued; the UI drains the queue once
 * per frame with platform_take_drop(). */

static void xdnd_status(X11 *x, Window source, bool accept) {
    XEvent reply;
    memset(&reply, 0, sizeof reply);
    reply.xclient.type = ClientMessage;
    reply.xclient.window = source;
    reply.xclient.message_type = x->xdnd_status;
    reply.xclient.format = 32;
    reply.xclient.data.l[0] = (long)x->win;
    reply.xclient.data.l[1] = accept ? 1 : 0;
    reply.xclient.data.l[4] = accept ? (long)x->xdnd_action_copy : 0;
    XSendEvent(x->dpy, source, False, NoEventMask, &reply);
    XFlush(x->dpy);
}

static void xdnd_finished(X11 *x, bool ok) {
    if (!x->drop_owner) return;
    XEvent reply;
    memset(&reply, 0, sizeof reply);
    reply.xclient.type = ClientMessage;
    reply.xclient.window = x->drop_owner;
    reply.xclient.message_type = x->xdnd_finished;
    reply.xclient.format = 32;
    reply.xclient.data.l[0] = (long)x->win;
    reply.xclient.data.l[1] = ok ? 1 : 0;
    reply.xclient.data.l[2] = ok ? (long)x->xdnd_action_copy : 0;
    XSendEvent(x->dpy, x->drop_owner, False, NoEventMask, &reply);
    XFlush(x->dpy);
    x->drop_owner = 0;
}

static void drop_push(X11 *x, const char *uri_list) {
    const char *p = uri_list;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
        char path[512];
        bool have = uri_path(p, len, path, sizeof path);
        if (!have && len > 1 && p[0] == '/' && len < sizeof path) {
            /* text/plain: the line is the path itself, no file:// scheme. */
            memcpy(path, p, len);
            path[len] = '\0';
            have = true;
        }
        if (have) {
            int next = (x->drop_tail + 1) % 8;
            if (next != x->drop_head) {
                snprintf(x->drops[x->drop_tail], sizeof x->drops[x->drop_tail],
                         "%s", path);
                x->drop_tail = next;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
}

static void xdnd_client_message(X11 *x, XClientMessageEvent *ev) {
    if (ev->message_type == x->xdnd_enter) {
        x->xdnd_source = (Window)ev->data.l[0];
        x->drop_active = true;
        x->drop_tried_plain = false;
        /* data.l[1] is the version in the high byte; only version 3+ sends
         * the list in l[2..4], which we do not need - we ask for the URI list
         * directly on drop. */
    } else if (ev->message_type == x->xdnd_position) {
        Window source = (Window)ev->data.l[0];
        x->drop_active = true;
        xdnd_status(x, source, true);
    } else if (ev->message_type == x->xdnd_leave) {
        /* The pointer left (or the drag was cancelled): withdraw the hint. */
        x->drop_active = false;
        x->xdnd_source = 0;
    } else if (ev->message_type == x->xdnd_drop) {
        Window source = (Window)ev->data.l[0];
        x->drop_owner = source;
        x->drop_active = false;
        x->drop_tried_plain = false;
        XConvertSelection(x->dpy, x->xdnd_selection, x->xdnd_type_list,
                          x->xdnd_drop_prop, x->win, CurrentTime);
    } else if (ev->message_type == x->xdnd_finished) {
        /* Not for us: we are the target. */
    }
}

static void xdnd_selection_notify(X11 *x, XSelectionEvent *ev) {
    /* Clipboard conversions come through SelectionNotify too; only the drag
     * selection is ours to finish. */
    if (ev->selection != x->xdnd_selection) return;
    if (ev->property == None) {
        /* No text/uri-list: a source that only serves text/plain (an old
         * toolkit, a text selection dragged out of a terminal) still names a
         * path there, so ask for that once before dropping the drag. The old
         * check here compared the property against the drop property and then
         * asked whether it was None, which can never be true - a source with
         * no URI list made the drop vanish silently. */
        if (!x->drop_tried_plain) {
            x->drop_tried_plain = true;
            XConvertSelection(x->dpy, x->xdnd_selection, x->xdnd_text_plain,
                              x->xdnd_drop_prop, x->win, CurrentTime);
            return;
        }
        xdnd_finished(x, false);
        return;
    }
    if (ev->property != x->xdnd_drop_prop) return;
    Atom type = None;
    int format = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(x->dpy, x->win, x->xdnd_drop_prop, 0, 65536, True,
                           AnyPropertyType, &type, &format, &n, &after,
                           &data) == Success &&
        data) {
        drop_push(x, (const char *)data);
        XFree(data);
    }
    xdnd_finished(x, true);
}

/* ---- file dialog --------------------------------------------------------- */

bool platform_drop_active(Platform *p) {
    X11 *x = p ? p->impl : NULL;
    return x && x->drop_active;
}

int platform_pick_files(Platform *p, char (*out)[512], int max) {
    X11 *x = p ? p->impl : NULL;
    if (!x || !out || max <= 0) return 0;

    /* CLAYCORD_FILE_DIALOG lets a test (or a user without zenity) supply the
     * command; it must print one path per line on stdout. */
    const char *custom = getenv("CLAYCORD_FILE_DIALOG");
    const char *cmd = custom && custom[0]
                          ? custom
                          : "zenity --file-selection --multiple --separator='\\n' "
                            "2>/dev/null";
    FILE *fp = popen(cmd, "r");
    if (!fp) return 0;

    int n = 0;
    char line[512];
    while (n < max && fgets(line, sizeof line, fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (len == 0) continue;
        snprintf(out[n], 512, "%s", line);
        n++;
    }
    int status = pclose(fp);
    if (n == 0) {
        if (status == 0)
            fprintf(stderr, "claycord: the file dialog returned nothing\\n");
        else if (!custom)
            fprintf(stderr, "claycord: no file dialog (install zenity or set "
                            "CLAYCORD_FILE_DIALOG)\\n");
        return 0;
    }
    return n;
}

bool platform_take_drop(Platform *p, char *out, size_t out_sz) {
    X11 *x = p ? p->impl : NULL;
    if (!x || !out || out_sz == 0) return false;
    if (x->drop_head == x->drop_tail) return false;
    snprintf(out, out_sz, "%s", x->drops[x->drop_head]);
    x->drop_head = (x->drop_head + 1) % 8;
    return true;
}

bool platform_poll(Platform *p) {
    X11 *x = p->impl;
    if (!x) return false;

    /* Per-frame input, cleared before this frame's events are read. */
    p->mouse_pressed = false;
    p->mouse_released = false;
    p->right_pressed = false;
    p->wheel = 0.0f;
    p->text_len = 0;
    p->text[0] = '\0';
    memset(p->key_pressed, 0, sizeof p->key_pressed);
    p->resized = false;

    while (XPending(x->dpy)) {
        XEvent ev;
        XNextEvent(x->dpy, &ev);

        if (x->ic && XFilterEvent(&ev, x->win)) continue;

        switch (ev.type) {
            case Expose:
                break; /* the whole window is repainted every frame */

            case ClientMessage:
                if (ev.xclient.message_type == x->xdnd_enter ||
                    ev.xclient.message_type == x->xdnd_position ||
                    ev.xclient.message_type == x->xdnd_drop ||
                    ev.xclient.message_type == x->xdnd_finished) {
                    xdnd_client_message(x, &ev.xclient);
                } else if ((Atom)ev.xclient.data.l[0] == x->wm_delete) {
                    p->quit = true;
                }
                break;

            case SelectionNotify:
                xdnd_selection_notify(x, &ev.xselection);
                break;

            case ConfigureNotify: {
                int nw = ev.xconfigure.width;
                int nh = ev.xconfigure.height;
                if (nw != p->width || nh != p->height) {
                    if (fb_resize(p, x, nw, nh)) p->resized = true;
                }
            } break;

            case KeyPress:
                handle_key_press(p, x, &ev.xkey);
                break;

            case KeyRelease:
                handle_key_release(p, &ev.xkey);
                break;

            case ButtonPress:
                sync_modifiers(p, ev.xbutton.state);
                p->mouse_x = (float)ev.xbutton.x;
                p->mouse_y = (float)ev.xbutton.y;
                if (ev.xbutton.button == Button1) {
                    p->mouse_down = true;
                    p->mouse_pressed = true;
                } else if (ev.xbutton.button == Button3) {
                    /* Right button: the message and profile context menus. The
                     * position was set at the top of this branch, so it is the
                     * pointer location the menu should open at. */
                    p->right_pressed = true;
                } else if (ev.xbutton.button == Button4) {
                    /* Wheel up. Clay's scroll offset is 0 at the top and
                     * negative further down, so "up" is a positive delta;
                     * getting this backwards makes every list scroll the wrong
                     * way. */
                    p->wheel += 1.0f;
                } else if (ev.xbutton.button == Button5) {
                    p->wheel -= 1.0f;
                }
                break;

            case ButtonRelease:
                sync_modifiers(p, ev.xbutton.state);
                p->mouse_x = (float)ev.xbutton.x;
                p->mouse_y = (float)ev.xbutton.y;
                if (ev.xbutton.button == Button1) {
                    p->mouse_down = false;
                    p->mouse_released = true;
                }
                break;

            case MotionNotify:
                p->mouse_x = (float)ev.xmotion.x;
                p->mouse_y = (float)ev.xmotion.y;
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
                serve_selection(x, &ev.xselectionrequest);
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

#ifdef CLAYCORD_OPENGL
/* Pick an FBConfig whose X visual is the one the window was created with;
 * anything else needs a second window with a different visual. */
static GLXFBConfig pick_fbconfig(Display *dpy, int screen, Visual *want) {
    int attribs[] = {GLX_X_RENDERABLE,  True,
                     GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
                     GLX_RENDER_TYPE,   GLX_RGBA_BIT,
                     GLX_DOUBLEBUFFER,  True,
                     GLX_RED_SIZE,      8,
                     GLX_GREEN_SIZE,    8,
                     GLX_BLUE_SIZE,     8,
                     GLX_ALPHA_SIZE,    8,
                     None};
    int n = 0;
    GLXFBConfig *cfgs = glXChooseFBConfig(dpy, screen, attribs, &n);
    if (!cfgs) return NULL;

    GLXFBConfig chosen = NULL;
    for (int i = 0; i < n && !chosen; i++) {
        XVisualInfo *vi = glXGetVisualFromFBConfig(dpy, cfgs[i]);
        if (!vi) continue;
        if (vi->visualid == XVisualIDFromVisual(want)) chosen = cfgs[i];
        XFree(vi);
    }
    XFree(cfgs);
    return chosen;
}

static bool gl_start(Platform *p, X11 *x) {
    (void)p;
    int major = 0, minor = 0;
    if (!glXQueryVersion(x->dpy, &major, &minor)) {
        fprintf(stderr, "claycord: no GLX on this display, using the X11 blitter\n");
        return false;
    }

    GLXFBConfig cfg = pick_fbconfig(x->dpy, x->screen,
                                    DefaultVisual(x->dpy, x->screen));
    if (!cfg) {
        fprintf(stderr, "claycord: no GLX FBConfig for the window visual, "
                        "using the X11 blitter\n");
        return false;
    }

    x->gl_ctx = glXCreateNewContext(x->dpy, cfg, GLX_RGBA_TYPE, NULL, True);
    if (!x->gl_ctx) {
        fprintf(stderr, "claycord: glXCreateNewContext failed, "
                        "using the X11 blitter\n");
        return false;
    }
    if (!glXMakeCurrent(x->dpy, x->win, x->gl_ctx)) {
        fprintf(stderr, "claycord: glXMakeCurrent failed, "
                        "using the X11 blitter\n");
        glXDestroyContext(x->dpy, x->gl_ctx);
        x->gl_ctx = NULL;
        return false;
    }

    x->gl_renderer = (const char *)glGetString(GL_RENDERER);
    if (!x->gl_renderer) x->gl_renderer = "unknown";

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glGenTextures(1, &x->gl_tex);
    glBindTexture(GL_TEXTURE_2D, x->gl_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    x->gl_ok = true;
    fprintf(stderr, "claycord: present: OpenGL/GLX (%s)\n", x->gl_renderer);
    return true;
}

static void gl_stop(X11 *x) {
    if (!x->gl_ctx) return;
    if (x->gl_ok && x->gl_tex) glDeleteTextures(1, &x->gl_tex);
    x->gl_tex = 0;
    glXMakeCurrent(x->dpy, None, NULL);
    glXDestroyContext(x->dpy, x->gl_ctx);
    x->gl_ctx = NULL;
    x->gl_ok = false;
}

/* One texture upload and one quad: no per-pixel conversion, no XPutImage. */
static bool gl_present(Platform *p, X11 *x) {
    if (!x->gl_ok || !x->rgba) return false;

    if (x->gl_w != p->width || x->gl_h != p->height) {
        glBindTexture(GL_TEXTURE_2D, x->gl_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, p->width, p->height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, NULL);
        x->gl_w = p->width;
        x->gl_h = p->height;
    }

    glViewport(0, 0, p->width, p->height);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, (double)p->width, (double)p->height, 0.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, x->gl_tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, p->width, p->height, GL_RGBA,
                    GL_UNSIGNED_BYTE, x->rgba);

    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f); glVertex2f(0.0f, 0.0f);
    glTexCoord2f(1.0f, 0.0f); glVertex2f((float)p->width, 0.0f);
    glTexCoord2f(1.0f, 1.0f); glVertex2f((float)p->width, (float)p->height);
    glTexCoord2f(0.0f, 1.0f); glVertex2f(0.0f, (float)p->height);
    glEnd();
    glDisable(GL_TEXTURE_2D);

    glXSwapBuffers(x->dpy, x->win);
    return true;
}
#endif /* CLAYCORD_OPENGL */

void platform_present(Platform *p) {
    X11 *x = p->impl;
    if (!x) return;
#ifdef CLAYCORD_OPENGL
    if (x->gl_ok) {
        gl_present(p, x);
        return;
    }
#endif
    if (!x->img || !x->rgba) return;

    /* RGBA -> the server's TrueColor layout. 24/32-bit BGR(X) servers, which is
     * every normal desktop, get the fast path. */
    bool fast = x->bytes_pp == 4 && x->pl.rloss == 0 && x->pl.gloss == 0 && x->pl.bloss == 0 &&
                x->pl.rshift == 0 && x->pl.gshift == 8 && x->pl.bshift == 16;
    if (fast) {
        size_t n = (size_t)p->width * (size_t)p->height;
        /* One 32-bit store per pixel instead of four byte stores: RGBA bytes
         * becoming little-endian BGRX is a byte swap of the outer pair. Kept
         * behind an endianness test, with the byte loop for anything else. */
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        uint32_t *dst = (uint32_t *)x->img_mem;
        const uint32_t *src = (const uint32_t *)x->rgba;
        for (size_t i = 0; i < n; i++) {
            uint32_t v = src[i];
            dst[i] = ((v & 0x000000FFu) << 16) | (v & 0x0000FF00u);
            dst[i] |= (v & 0x00FF0000u) >> 16;
        }
#else
        unsigned char *dst = x->img_mem;
        unsigned char *src = x->rgba;
        for (size_t i = 0; i < n; i++) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 0;
            dst += 4;
            src += 4;
        }
#endif
    } else {
        for (int y = 0; y < p->height; y++) {
            const unsigned char *src = x->rgba + (size_t)y * (size_t)p->pitch;
            unsigned char *dst = x->img_mem + (size_t)y * (size_t)x->img->bytes_per_line;
            for (int x2 = 0; x2 < p->width; x2++) {
                unsigned long px = pixfmt_pack(&x->pl, src[0], src[1], src[2]);
                memcpy(dst, &px, (size_t)x->bytes_pp);
                src += 4;
                dst += x->bytes_pp;
            }
        }
    }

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
#ifdef CLAYCORD_OPENGL
    if (p->impl) gl_stop((X11 *)p->impl);
#endif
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

double platform_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

void platform_sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

bool platform_clipboard_get(Platform *p, char *out, size_t out_sz) {
    return clipboard_get(p, out, out_sz);
}

bool platform_clipboard_set(Platform *p, const char *text, size_t len) {
    return clipboard_set(p, text, len);
}

bool platform_clipboard_set_image(Platform *p, const unsigned char *rgba,
                                  int w, int h) {
    X11 *x = p->impl;
    if (!x || !rgba || w <= 0 || h <= 0) return false;

    size_t len = 0;
    unsigned char *png = png_encode_rgba(rgba, w, h, &len);
    if (!png) return false;

    free(x->selection_png);
    x->selection_png = png;
    x->selection_png_len = len;
    /* The text half stays usable: a program that only understands text gets
     * the picture's size instead of the previous copy. */
    snprintf(x->selection, sizeof x->selection, "image %dx%d", w, h);
    x->have_selection = true;
    XSetSelectionOwner(x->dpy, intern(x->dpy, "CLIPBOARD"), x->win, CurrentTime);
    return XGetSelectionOwner(x->dpy, intern(x->dpy, "CLIPBOARD")) == x->win;
}
