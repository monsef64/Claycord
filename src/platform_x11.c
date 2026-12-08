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

#include "gfx_gl.h"

#include <GL/gl.h>
#include <GL/glx.h>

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
    int screen;
    Atom wm_delete;
    Colormap cmap;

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

    GLXContext gl_ctx;
    GLXFBConfig gl_cfg;
    bool gl_ok;          /* context current on this window */
    bool msaa;           /* the surface has multisampling: that is the AA */
    const char *gl_renderer;
} X11;

/* Defined further down, next to the present path they belong to; platform_open()
 * needs the first of them before the window is mapped. */
static bool gl_start(Platform *p, X11 *x);
static void gl_stop(X11 *x);

static bool visual_is_truecolor(Visual *vis, int depth) {
    if (vis->class != TrueColor) return false;
    if (!vis->red_mask || !vis->green_mask || !vis->blue_mask) return false;
    return depth >= 15;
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

/* The window is an OpenGL surface: there is no pixel buffer to blit, so the
 * visual it is created with has to be the one the GLX config uses. Asking for
 * multisampling on the way is what gives every rounded corner and every glyph
 * edge its antialiasing - the software rasteriser had to compute that a pixel
 * at a time. */
static GLXFBConfig g_cfg;      /* chosen before the window exists */
static char g_renderer_name[96] = "OpenGL";

/* One attempt at a GLX config: RGBA, double buffered, optionally multisampled
 * and optionally with a depth buffer and an alpha channel. Drivers differ in
 * which combinations they publish - llvmpipe under Xvfb, for one, has no
 * multisampled config with both - so the caller walks a short list. */
static GLXFBConfig try_config(Display *dpy, int screen, int samples,
                              bool want_depth, bool want_alpha) {
    /* 8 attribute/value pairs, plus alpha, depth, multisampling and the None. */
    int attribs[32];
    int n = 0;
    attribs[n++] = GLX_X_RENDERABLE;
    attribs[n++] = True;
    attribs[n++] = GLX_DRAWABLE_TYPE;
    attribs[n++] = GLX_WINDOW_BIT;
    attribs[n++] = GLX_RENDER_TYPE;
    attribs[n++] = GLX_RGBA_BIT;
    attribs[n++] = GLX_X_VISUAL_TYPE;
    attribs[n++] = GLX_TRUE_COLOR;
    attribs[n++] = GLX_RED_SIZE;
    attribs[n++] = 8;
    attribs[n++] = GLX_GREEN_SIZE;
    attribs[n++] = 8;
    attribs[n++] = GLX_BLUE_SIZE;
    attribs[n++] = 8;
    attribs[n++] = GLX_DOUBLEBUFFER;
    attribs[n++] = True;
    if (want_alpha) {
        attribs[n++] = GLX_ALPHA_SIZE;
        attribs[n++] = 8;
    }
    if (want_depth) {
        attribs[n++] = GLX_DEPTH_SIZE;
        attribs[n++] = 24;
    }
    if (samples > 0) {
        attribs[n++] = GLX_SAMPLE_BUFFERS;
        attribs[n++] = 1;
        attribs[n++] = GLX_SAMPLES;
        attribs[n++] = samples;
    }
    attribs[n++] = None;
    int count = 0;
    GLXFBConfig *cfgs = glXChooseFBConfig(dpy, screen, attribs, &count);
    GLXFBConfig picked = NULL;
    for (int i = 0; cfgs && i < count && !picked; i++) {
        XVisualInfo *vi = glXGetVisualFromFBConfig(dpy, cfgs[i]);
        if (!vi) continue;
        /* Only a TrueColor visual can show the palette; nothing else is usable. */
        if (visual_is_truecolor(vi->visual, vi->depth)) picked = cfgs[i];
        XFree(vi);
    }
    if (cfgs) XFree(cfgs);
    return picked;
}

static bool choose_gl_config(X11 *x, Visual **vis_out, int *depth_out) {
    static const struct {
        int samples;
        bool depth, alpha;
    } tries[] = {
        {4, true, true},
        {4, false, false},
        {0, true, true},
        {0, false, false},
    };
    GLXFBConfig picked = NULL;
    bool msaa = false;
    for (size_t i = 0; i < sizeof tries / sizeof tries[0] && !picked; i++) {
        picked = try_config(x->dpy, x->screen, tries[i].samples, tries[i].depth,
                            tries[i].alpha);
        if (picked) msaa = tries[i].samples > 0;
    }
    if (!picked) {
        fprintf(stderr, "claycord: this X server offers no GLX config for an "
                        "RGBA window\n");
        return false;
    }
    XVisualInfo *vi = glXGetVisualFromFBConfig(x->dpy, picked);
    if (!vi) {
        fprintf(stderr, "claycord: the chosen GLX config has no visual\n");
        return false;
    }
    g_cfg = picked;
    *vis_out = vi->visual;
    *depth_out = vi->depth;
    XFree(vi);
    x->msaa = msaa;
    return true;
}

/* What is drawing: the driver's name, and whether the surface is multisampled.
 * It is filled in by gl_start(), which is the only place that knows either. */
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
    Visual *vis = NULL;
    int depth = 0;
    if (!choose_gl_config(x, &vis, &depth)) {
        XCloseDisplay(x->dpy);
        free(x);
        return false;
    }

    XSetWindowAttributes swa;
    memset(&swa, 0, sizeof swa);
    swa.background_pixel = BlackPixel(x->dpy, x->screen);
    /* A visual of our own means a colormap of our own. */
    x->cmap = XCreateColormap(x->dpy, root, vis, AllocNone);
    swa.colormap = x->cmap;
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
                           depth, InputOutput, vis,
                           CWBackPixel | CWBitGravity | CWEventMask | CWColormap,
                           &swa);
    if (!x->win) {
        fprintf(stderr, "claycord: XCreateWindow failed\n");
        XFreeColormap(x->dpy, x->cmap);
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
    p->width = width;
    p->height = height;
    p->pitch = width * 4;

    /* The window exists, so a context can be made current on it. There is no
     * fallback any more: without OpenGL there is no renderer, and saying that
     * plainly beats drawing nothing. */
    if (!gl_start(p, x)) {
        platform_shutdown(p);
        return false;
    }

    trace("framebuffer ready");
    XMapWindow(x->dpy, x->win);
    XFlush(x->dpy);
    trace("window mapped");
    return true;
}

/* The window changed size: the viewport and the projection follow it, and the
 * kept frame is dropped because it is the wrong shape to reveal with. */
static bool fb_resize(Platform *p, X11 *x, int w, int h) {
    (void)x;
    if (w <= 0 || h <= 0) return false;
    p->width = w;
    p->height = h;
    p->pitch = w * 4;
    gfx_gl_resize(w, h);
    return true;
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
            fprintf(stderr, "claycord: the file dialog returned nothing\n");
        else if (!custom)
            fprintf(stderr, "claycord: no file dialog (install zenity or set "
                            "CLAYCORD_FILE_DIALOG)\n");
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

/* The context is created on the GLX config the window was made with (see
 * choose_gl_config), so the visual and the drawable always agree. */
static bool gl_start(Platform *p, X11 *x) {
    int major = 0, minor = 0;
    if (!glXQueryVersion(x->dpy, &major, &minor)) {
        fprintf(stderr, "claycord: this X server has no GLX extension; Claycord "
                        "draws with OpenGL and needs one\n"
                        "          (Xvfb needs +extension GLX, a remote session "
                        "needs the extension forwarded)\n");
        return false;
    }

    x->gl_cfg = g_cfg;
    x->gl_ctx = glXCreateNewContext(x->dpy, x->gl_cfg, GLX_RGBA_TYPE, NULL, True);
    if (!x->gl_ctx) {
        fprintf(stderr, "claycord: could not create an OpenGL context on this "
                        "display\n");
        return false;
    }
    if (!glXMakeCurrent(x->dpy, x->win, x->gl_ctx)) {
        fprintf(stderr, "claycord: could not make the OpenGL context current\n");
        glXDestroyContext(x->dpy, x->gl_ctx);
        x->gl_ctx = NULL;
        return false;
    }

    x->gl_renderer = (const char *)glGetString(GL_RENDERER);
    if (!x->gl_renderer) x->gl_renderer = "unknown";
    if (!gfx_gl_init()) {
        fprintf(stderr, "claycord: the OpenGL renderer could not start\n");
        return false;
    }
    gfx_gl_resize(p->width, p->height);

    x->gl_ok = true;
    snprintf(g_renderer_name, sizeof g_renderer_name, "GPU (%s%s)",
             x->gl_renderer, x->msaa ? ", 4x MSAA" : "");
    fprintf(stderr, "claycord: renderer: %s\n", g_renderer_name);
    return true;
}

static void gl_stop(X11 *x) {
    if (!x->gl_ctx) return;
    if (x->gl_ok) gfx_gl_shutdown();
    glXMakeCurrent(x->dpy, None, NULL);
    glXDestroyContext(x->dpy, x->gl_ctx);
    x->gl_ctx = NULL;
    x->gl_ok = false;
}

void platform_present(Platform *p) {
    X11 *x = p->impl;
    if (!x || !x->gl_ok) return;
    /* Keep the finished frame for one more frame: the theme reveal composites
     * the palette being left back over the new one, and a swap throws it away. */
    gfx_gl_keep_frame();
    glXSwapBuffers(x->dpy, x->win);
    static int presented;
    if (!presented) {
        presented = 1;
        trace("first frame presented");
    }
}

/* Read the frame that is on screen back as packed RGB, for --screenshot. The
 * software build copies its buffer; here the driver hands the pixels over. */
bool platform_read_rgb(Platform *p, unsigned char *rgb, int w, int h) {
    X11 *x = p->impl;
    if (!x || !x->gl_ok || !rgb || w <= 0 || h <= 0) return false;
    return gfx_gl_read_rgb(rgb, w, h);
}

void platform_shutdown(Platform *p) {
    if (!p) return;
    X11 *x = p->impl;
    if (!x) return;

    gl_stop(x);
    if (x->ic) XDestroyIC(x->ic);
    if (x->im) XCloseIM(x->im);
    if (x->gc) XFreeGC(x->dpy, x->gc);
    if (x->win) XDestroyWindow(x->dpy, x->win);
    if (x->cmap) XFreeColormap(x->dpy, x->cmap);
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
