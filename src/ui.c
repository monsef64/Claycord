/*
 * ui.c - the Claycord user interface, laid out with Clay.
 *
 * Clay owns the layout: every pane, row and card below is declared as Clay
 * elements, and render.c turns the resulting command list into pixels. What
 * Clay has no concept of is text editing, so the three login fields and the
 * composer are real single-line editors (src/textfield.c): the element draws
 * its own background through Clay, and its text, selection, horizontal scroll
 * and caret are drawn onto the framebuffer afterwards, clipped to the box.
 *
 * Input arrives as a per-frame snapshot from the platform layer, so this file
 * never sees Xlib.
 */
#include "ui.h"

#include "clay.h"
#include "config.h"
#include "discord.h"
#include "font.h"
#include "gfx.h"
#include "emoji.h"
#include "prefs.h"
#include "imagecache.h"
#include "markdown.h"
#include "render.h"
#include "state.h"
#include "profile.h"
#include "textfield.h"
#include "theme.h"
#include "util.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* Which input has the keyboard. */
#define F_NONE     0
#define F_TOKEN    6
#define F_EMAIL    7
#define F_PASS     8
#define F_MFA      9
#define F_COMPOSER 10

#define C(...) (__VA_ARGS__)
/* Dynamic Clay string from a NUL-terminated buffer. */
#define DSTR(s) ((Clay_String){.chars = (const char *)(s), \
                               .length = (int32_t)strlen(s), \
                               .isStaticallyAllocated = false})

#define MAX_FIELDS 4

static Platform *g_pl;
static double g_time;
static float g_scale;
static float g_scale_override;

/* ---- palette reveal ------------------------------------------------------
 * A theme switch spreads out from the control that was clicked: the previous
 * frame is kept and the fully-new palette is revealed inside a growing circle.
 * ui_frame() starts this as soon as theme_set() has left a transition behind,
 * so it also covers a theme chosen with --theme/CLAYCORD_UI_THEME_SWITCH. */
#define REVEAL_SECONDS 0.45f
static unsigned char *g_reveal_from;
static size_t g_reveal_cap;
static int g_reveal_w, g_reveal_h;
static bool g_reveal_active;
static float g_reveal_t;
static float g_reveal_ox = -1.0f, g_reveal_oy = -1.0f;

static int  g_focus = F_TOKEN;
static bool g_focus_requested;
static int  g_login_mode; /* 0 = token, 1 = email + password */

static TextField g_tf_token, g_tf_email, g_tf_pass, g_tf_mfa, g_tf_composer;

static char g_token_input[TOKEN_MAX];
static char g_email_input[256];
static char g_password_input[256];
static char g_mfa_input[32];
static char g_composer[CONTENT_MAX];

static bool g_submit_requested;
static bool g_send_requested;
static int  g_pick_guild = -1;
static int  g_pick_channel = -1;

/* The channel whose history was last requested, so switching to a channel that
 * has no messages yet fetches it exactly once (and a guild whose channels only
 * arrived after the click still gets its messages). */
static char g_fetched_channel[32];
/* A first request can be sent before the gateway is READY, or before the token
 * is in place, and then it goes nowhere: the channel stayed empty until it was
 * clicked again. So an empty channel is asked for again a couple of times
 * before the client accepts that it really is empty. */
static int g_fetch_tries;
static unsigned long g_fetch_frame;
/* Set once the first conversation has been chosen for the user. The DM list can
 * arrive a moment after READY, so this is what keeps "open the first thing"
 * from happening later, on top of whatever was picked in the meantime. */
static bool g_auto_selected;

/* Bounding boxes captured after layout, used by the next frame to place the
 * caret and to decide which field a click landed in. */
typedef struct FieldBox {
    Clay_BoundingBox box;
    bool found;
} FieldBox;

static FieldBox g_box_token, g_box_email, g_box_pass, g_box_mfa, g_box_composer;

/* ---- images -------------------------------------------------------------
 * Avatars and server icons are PNGs from the CDN, decoded on a background
 * thread (src/imagecache.c). Clay has no concept of a bitmap, so each one is
 * declared as an ordinary Clay element - which is what gives it a position,
 * a size and a place inside the scroll containers - and the pixels are blitted
 * into that box after layout, exactly like the text fields. */

#define IMG_MAX 512

/* How dark the lightbox dims the window behind it. Low enough that the rail and
 * the avatars stay recognisable - they are painted and re-dimmed rather than
 * skipped - and dark enough that the picture is what the eye lands on. */
#define PREVIEW_SCRIM_ALPHA 140

/* Attachment limits: four files, 512-byte paths. The list is shared by the
 * paperclip, Ctrl+V of a path, and drag-and-drop, and shown above the
 * composer as chips with a thumbnail when the file is a picture. */
#define ATTACH_MAX 4
#define ATTACH_PATH_MAX 512

enum { IMG_CLIP_NONE = 0, IMG_CLIP_SIDEBAR, IMG_CLIP_MESSAGES };

typedef struct {
    Clay_ElementId id;
    char url[384];
    char path[ATTACH_PATH_MAX];  /* local file (attachment previews) */
    char link[384];              /* click opens this URL in the preview */
    int clip;
    float radius;   /* < 0 means "circle": radius = half the drawn width */
    bool fit;       /* letterbox inside the box instead of stretching */
    int inline_max_w;  /* > 0: decode a copy no wider than this (a message
                        * picture, which is drawn small anyway) */
    bool top;          /* painted above an open scrim: the preview's picture */
} UIImageSlot;

static UIImageSlot g_img[IMG_MAX];
static int g_img_count;

/* ---- rich text -----------------------------------------------------------
 * Clay draws text in one style, so message bodies are parsed and wrapped by
 * src/markdown.c and painted after Clay, exactly like the text fields. Each
 * body owns a placeholder element (which reserves its height in the scroll
 * container) and a slot pairing that element with the laid-out text. The
 * arena is reset every frame; a body that does not fit falls back to Clay's
 * plain text rather than disappearing. */
#define MD_SLOTS 256
#define MD_ARENA_BYTES (8u * 1024u * 1024u)

typedef struct {
    Clay_ElementId id;
    const MdText *text;
    bool muted;   /* a message that is not on the server yet */
} MdSlot;

static MdSlot g_md[MD_SLOTS];
static int g_md_count;
static char g_md_mem[MD_ARENA_BYTES];
static MdArena g_md_arena;

/* Width of the text column inside one message row, recomputed when the frame
 * starts; Markdown needs a width before Clay has laid anything out. */
static float g_msg_text_width;

/* True when an animated GIF was drawn in the message viewport last frame, so
 * the frame loop keeps ticking. */
static bool g_anim_visible;

/* ---- loading -------------------------------------------------------------
 * A channel that is still being fetched looks exactly like a channel with no
 * history, which is the worst thing an empty pane can say. So the moment the
 * selected channel changes, the client says "Loading messages..." over a
 * three-dot spinner until the first page lands (or it gives up, on a slow or
 * dead connection, after LOADING_GIVE_UP seconds). */
#define LOADING_GIVE_UP 12.0
static char g_load_cid[32];
static double g_load_since;
static bool g_load_active;
/* Set while a spinner is on screen, so the loop keeps drawing it. */
static bool g_spinner_visible;

/* ---- arrival animation ---------------------------------------------------
 * Every floating surface arrives the same way: its backdrop fades in and the
 * panel itself travels a few pixels into place. The value is advanced by the
 * frame's dt, not by a frame count, so the same 140 ms looks the same at 60 Hz
 * and at 120 Hz. */
enum { POP_SHEET, POP_PICKER, POP_MENU, POP_PREVIEW, POP_COUNT };
#define POP_SECONDS 0.14f
static float g_pop[POP_COUNT];
static bool g_pop_busy;

static void pop_step(int which, bool open, float dt) {
    float target = open ? 1.0f : 0.0f;
    float v = g_pop[which];
    float step = dt / POP_SECONDS;
    if (step > 1.0f) step = 1.0f;
    if (v < target) v = (v + step > target) ? target : v + step;
    else if (v > target) v = (v - step < target) ? target : v - step;
    g_pop[which] = v;
    if (v != target) g_pop_busy = true;
}

/* 0..1 arrival, eased out: quick off the mark, then settles. */
static float pop_t(int which) {
    float v = g_pop[which];
    if (v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    float inv = 1.0f - v;
    return 1.0f - inv * inv * inv;
}


/* ---- message rows -------------------------------------------------------
 * Each rendered row gets a stable Clay id and a slot here, so a click can be
 * turned back into "which message did the pointer land on" after the layout
 * has run. Clay keeps the bounding boxes, including the scroll offset, which
 * is what makes the hit test agree with what is on screen. */
#define MSG_SLOTS 256

/* Grouping: consecutive messages from the same person inside the same minute
 * are drawn as one block - one avatar, one name, tighter rows - the way Discord
 * shows a conversation that happens faster than people read it. */
static char g_prev_author_id[32];
static char g_prev_stamp[24];
static bool g_prev_groupable;

static void group_reset(void) {
    g_prev_author_id[0] = '\0';
    g_prev_stamp[0] = '\0';
    g_prev_groupable = false;
}

/* "2024-05-01T12:34:56.789+00:00" - the first sixteen characters are the
 * minute, which is all the rule needs and costs no date parsing. */
static bool same_minute(const char *a, const char *b) {
    if (!a || !b || !a[0] || !b[0]) return false;
    if (strlen(a) < 16 || strlen(b) < 16) return false;
    return strncmp(a, b, 16) == 0;
}

typedef struct {
    Clay_ElementId id;
    Clay_ElementId avatar_id;   /* the avatar bubble, for the profile card */
    bool compact;               /* grouped with the row above: no avatar */
    char id_str[32];
    char author[USERNAME_MAX];
    char author_id[32];
    char avatar[128];           /* avatar hash, empty when there is none */
    char snippet[80];
} MsgSlot;

static MsgSlot g_msg[MSG_SLOTS];
static int g_msg_count;


/* Up to four local files ride along with the next message; the path list is
 * what the paperclip, a paste and a drop all write into. */
static char g_attach[ATTACH_MAX][ATTACH_PATH_MAX];
static int g_attach_count;

/* What the login form was asked to submit. The self-test fills this instead of
 * letting a login reach the network (g_login_capture); the app never reads it
 * for anything else. */
typedef struct {
    int mode;            /* 0 = token, 1 = email + password, 2 = 2FA code */
    char email[USERNAME_MAX];
    char secret[TOKEN_MAX];
} LoginSubmission;

static LoginSubmission g_last_login;
static bool g_login_capture;

/* The picture preview: one local path or one CDN url, opened by clicking a
 * picture. Clicking the picture keeps it open; a click outside (or Escape)
 * closes it. `g_preview_pic`/`g_preview_has_pic` describe the element that was
 * laid out last frame, so the click router can tell inside from outside before
 * the new layout exists. */
static char g_preview[ATTACH_PATH_MAX];
static char g_preview_url[384];
static Clay_ElementId g_preview_pic;
static bool g_preview_has_pic;
static bool g_preview_loading;
/* True while a drag hovers the window, so the list can show where it lands. */
static bool g_drop_hint;
static bool g_test_sent;

/* ---- history pagination -------------------------------------------------
 * Scrolling to the top asks the network thread for the page before the oldest
 * message we hold. While that page is in flight we remember how tall the list
 * was, so when the older messages are inserted in front the view can be
 * shifted down by exactly the height they added - the reading position stays
 * put instead of the list jumping up a page. */
static char   g_hist_channel[32];   /* channel the bookkeeping belongs to */
static bool   g_older_pending;      /* a page has been asked for */
static double g_older_since;        /* ... at this time (g_time) */
static size_t g_older_count;        /* message count when it was asked for */
static float  g_older_content_h;    /* list height when it was asked for */
static bool   g_anchor_wait;        /* waiting to shift the view */

/* Remove a file:// prefix and the percent escapes a file manager leaves in
 * the URI form, so both spellings point at the same file. */
static void attach_normalise(const char *in, char *out, size_t cap) {
    while (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n') in++;
    if (strncmp(in, "file://", 7) == 0) {
        in += 7;
        if (strncmp(in, "localhost/", 10) == 0) in += 9;
    }
    size_t o = 0;
    for (; *in && o + 1 < cap; in++) {
        if (*in == '%' && in[1] && in[2]) {
            char hex[3] = {in[1], in[2], 0};
            char *end = NULL;
            long v = strtol(hex, &end, 16);
            if (end && *end == 0) {
                out[o++] = (char)v;
                in += 2;
                continue;
            }
        }
        if (*in == '\r' || *in == '\n') break;
        out[o++] = *in;
    }
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\r' || out[o - 1] == '\n'))
        o--;
    out[o] = 0;
}

/* Add one path if it is a readable regular file we do not already hold. */
static bool attach_add(const char *raw) {
    if (!raw || !raw[0] || g_attach_count >= ATTACH_MAX) return false;
    char path[ATTACH_PATH_MAX];
    attach_normalise(raw, path, sizeof path);
    if (path[0] != '/') return false;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    for (int i = 0; i < g_attach_count; i++)
        if (strcmp(g_attach[i], path) == 0) return true;
    snprintf(g_attach[g_attach_count], ATTACH_PATH_MAX, "%s", path);
    g_attach_count++;
    return true;
}

/* Pasted pictures are written to a private temp file by the platform. Remove
 * our copy when the attachment is dropped or sent, so /tmp does not fill with
 * screenshots nobody kept. */
static bool attach_is_temp(const char *path) {
    return path && strstr(path, PLATFORM_PASTE_PREFIX) != NULL;
}

static void attach_remove(int idx) {
    if (idx < 0 || idx >= g_attach_count) return;
    if (attach_is_temp(g_attach[idx])) remove(g_attach[idx]);
    for (int i = idx; i + 1 < g_attach_count; i++)
        memcpy(g_attach[i], g_attach[i + 1], ATTACH_PATH_MAX);
    g_attach_count--;
}

/* Closing the lightbox gives its pixels back: the preview is decoded at up to
 * 2560 px, which is tens of megabytes, and it is the one picture nothing else
 * in the client will ask for again. */
static void preview_release(void) {
    char key[IMAGE_URL_MAX];
    if (g_preview_url[0]) snprintf(key, sizeof key, "%s#full", g_preview_url);
    else if (g_preview[0]) snprintf(key, sizeof key, "%s#full", g_preview);
    else return;
    image_forget(key);
}

static void preview_dismiss_menus(void);

static void preview_close(void) {
    preview_release();
    g_preview[0] = '\0';
    g_preview_url[0] = '\0';
    g_preview_has_pic = false;
    g_preview_loading = false;
}

/* A menu that was open when the lightbox opened has no way to be above it, so
 * it is dismissed instead of being left to paint under the picture. */
static void preview_open_local(const char *path) {
    preview_dismiss_menus();
    preview_release();
    snprintf(g_preview, sizeof g_preview, "%s", path ? path : "");
    g_preview_url[0] = '\0';
    g_preview_has_pic = false;
    g_preview_loading = false;
}

static void preview_open_remote(const char *url) {
    preview_dismiss_menus();
    preview_release();
    g_preview[0] = '\0';
    str_cpy(g_preview_url, sizeof g_preview_url, url ? url : "");
    g_preview_has_pic = false;
    g_preview_loading = false;
}

static void attach_clear(void) {
    for (int i = 0; i < g_attach_count; i++)
        if (attach_is_temp(g_attach[i])) remove(g_attach[i]);
    g_attach_count = 0;
    preview_close();
}


/* The message the composer is answering (empty: a plain message). */
static char g_reply_to[32];
static char g_reply_author[USERNAME_MAX];

/* Headless testing hook: CLAYCORD_UI_WHEEL=n injects n wheel notches for the
 * first few frames, so the scroll smoothing can be screenshotted and checked
 * without a real mouse. */
static float g_test_wheel;
static int   g_test_wheel_limit = 6;
static char  g_test_send[CONTENT_MAX];
static bool  g_test_send_dm;
static int g_test_wheel_frames;
static bool g_test_wheel_done;

/* Headless testing hook: CLAYCORD_UI_THEME_SWITCH=name applies that palette on
 * frame 3, so the cross-fade can be screenshotted and compared. */
static char g_test_theme[16];
static int g_test_theme_frame;

/* Headless testing hook: CLAYCORD_UI_RENDERER=gpu|cpu presses that row of the
 * settings sheet on frame 4, so the saved preference can be checked by the
 * end-to-end run (the row itself is a plain click away from any user). */
static char g_test_renderer[8];
static int g_test_renderer_frame;

/* Headless testing hook: CLAYCORD_UI_PENDING=1 adds a not-yet-sent message on
 * frame 3, so the greyed-out row can be screenshotted without a server. */
static int g_test_pending;
static int g_test_pending_frame;

/* Headless testing hooks for the two menus: CLAYCORD_UI_CTX=1 right-clicks the
 * newest message, CLAYCORD_UI_CARD=1 clicks its avatar. Both wait for the third
 * frame, when the row has a box to point at. */
static int g_test_menu;   /* 1 = context menu, 2 = profile card */
static int g_test_menu_frame;
static int g_test_react_stage;   /* 0 = looking for a chip, 1 = pressed it */

/* ---- message context menu (right click) ---------------------------------
 * Reply, Add Reaction, Copy Text, Copy Message Link and Delete, on the message
 * the pointer was over. The menu is built from the row slots, so it always
 * names the message that is on screen - not "the one that was there when the
 * menu opened", which a live channel can change under you. */
/* The composer's own small menu (right click in the message box): Paste, Cut,
 * Copy, Clear. Separate from the message menu because it acts on the box, not
 * on a row, and because "there is nothing to paste" is otherwise a mystery. */
static bool  g_comp_menu_open;
/* Declared up here because the scroll step needs it: the picker floats over
 * the window and owns the wheel while the pointer is inside it - and because
 * opening the lightbox closes it. */
static bool g_emoji_open;
static float g_comp_menu_x, g_comp_menu_y;

#define ACT_CM_PASTE 240
#define ACT_CM_CUT   241
#define ACT_CM_COPY  242
#define ACT_CM_CLEAR 243
#define ACT_CM_CLOSE 244
#define ACT_CM_SELECT_ALL 245

static bool g_ctx_open;
static bool g_ctx_reactions;   /* the quick reaction row instead of the items */
static char g_ctx_msg[32];
static char g_ctx_channel[32];
static char g_ctx_author[USERNAME_MAX];
static char g_ctx_text[CONTENT_MAX];
static bool g_ctx_mine;
/* A right click can land on a picture instead of on the row, and a picture has
 * its own three things to offer. */
static bool g_ctx_image;

static void preview_dismiss_menus(void) {
    g_ctx_open = false;
    g_ctx_image = false;
    g_ctx_reactions = false;
    g_comp_menu_open = false;
    g_emoji_open = false;
}
static char g_ctx_img_url[384];
static char g_ctx_img_path[ATTACH_PATH_MAX];
static float g_ctx_x, g_ctx_y;
static FieldBox g_box_ctx;

/* ---- profile card (click on an avatar) ----------------------------------
 * The name, id and picture the message already carried, in a modal whose rows
 * copy the id, send a friend request or block. g_pc_anim is the open animation,
 * 0 to 1; it is advanced once per frame from the frame delta. */
static bool g_pc_open;
static float g_pc_anim;
/* Clay hands out "pressed this frame" one frame *after* the button went down,
 * so the frame that opens the card is still going to deliver that press to
 * whatever element now sits under the pointer - if the modal's Close row lands
 * there the card would shut in the same breath. Clicks on the card are ignored
 * for the two frames that follow the open. */
static unsigned long g_frame_no;
static unsigned long g_pc_open_frame;
static char g_pc_user_id[32];
static char g_pc_name[USERNAME_MAX];
static char g_pc_avatar[128];
static float g_pc_x, g_pc_y;
static FieldBox g_box_pc;

/* Settings sheet (light / dark / system). */
static bool g_settings_open;
static char g_settings_note[96];
static char g_renderer_note[96];

/* Reserve a slot for this frame and start the download. `url` may be empty:
 * the element is still declared, it just keeps its placeholder. */
static Clay_ElementId img_slot(const char *url, int clip, float radius) {
    if (g_img_count >= IMG_MAX)
        return Clay_GetElementIdWithIndex(CLAY_STRING("ImgOverflow"), 0);
    int i = g_img_count++;
    g_img[i].id = Clay_GetElementIdWithIndex(CLAY_STRING("Img"), (uint32_t)i);
    g_img[i].clip = clip;
    g_img[i].radius = radius;
    g_img[i].fit = false;
    g_img[i].inline_max_w = 0;
    g_img[i].top = false;
    g_img[i].link[0] = '\0';
    str_cpy(g_img[i].url, sizeof g_img[i].url, url ? url : "");
    g_img[i].path[0] = '\0';
    if (url && url[0]) image_request(url);
    return g_img[i].id;
}

/* Same, for a picture on this machine: an attached file. */
static Clay_ElementId img_slot_file(const char *path, int clip, float radius) {
    if (g_img_count >= IMG_MAX)
        return Clay_GetElementIdWithIndex(CLAY_STRING("ImgOverflow"), 0);
    int i = g_img_count++;
    g_img[i].id = Clay_GetElementIdWithIndex(CLAY_STRING("Img"), (uint32_t)i);
    g_img[i].clip = clip;
    g_img[i].radius = radius;
    g_img[i].fit = false;
    g_img[i].link[0] = '\0';
    g_img[i].url[0] = '\0';
    str_cpy(g_img[i].path, sizeof g_img[i].path, path ? path : "");
    if (path && path[0]) image_load_file(path);
    return g_img[i].id;
}

/* A picture inside a message: it is letterboxed in its box (the box follows
 * the attachment's aspect ratio) and a click opens it full-size. */
static Clay_ElementId img_slot_link(const char *url, int clip, float radius,
                                    bool fit, const char *link) {
    int i = g_img_count;
    Clay_ElementId id = img_slot(url, clip, radius);
    if (i < IMG_MAX && g_img_count == i + 1) {
        g_img[i].fit = fit;
        str_cpy(g_img[i].link, sizeof g_img[i].link, link ? link : "");
    }
    return id;
}

/* Same idea for a local file (the preview of a dropped/attached picture). */
static Clay_ElementId img_slot_file_link(const char *path, int clip, float radius,
                                         bool fit, const char *link) {
    int i = g_img_count;
    Clay_ElementId id = img_slot_file(path, clip, radius);
    if (i < IMG_MAX && g_img_count == i + 1) {
        g_img[i].fit = fit;
        str_cpy(g_img[i].link, sizeof g_img[i].link, link ? link : "");
    }
    return id;
}

/* Is there a picture behind this attachment? Drives the thumbnail and the
 * "click to see it" affordance in the composer. */
static bool attach_is_image(int idx) {
    if (idx < 0 || idx >= g_attach_count) return false;
    return image_load_file(g_attach[idx]) > 0;
}

/* Is this image decoded already? (Used at build time to decide whether to
 * draw the initial letter as well.) */
static bool img_ready(const char *url) {
    return url && url[0] && image_request(url) > 0;
}

/* ---- smooth scrolling ----------------------------------------------------
 * Clay jumps straight to the wheel position. Smoothness comes from easing
 * between two numbers: `target` is where Clay wants the list, `value` is what
 * is on screen. Clay's own delta is read back every frame (so momentum, drag
 * scrolling and clamping keep working) and then the drawn offset is eased
 * towards it. */
#define SCROLL_SLOTS 5

typedef struct {
    Clay_ElementId id;
    float target;
    float value;
    bool init;
} ScrollState;

static ScrollState g_scroll[SCROLL_SLOTS];
static int g_scroll_count;

static ScrollState *scroll_track(Clay_ElementId id) {
    if (g_scroll_count >= SCROLL_SLOTS) return NULL;
    ScrollState *s = &g_scroll[g_scroll_count++];
    memset(s, 0, sizeof *s);
    s->id = id;
    return s;
}

static bool g_saw_text;
static bool g_mouse_down_prev;

/* Which drawer of the picker is showing: 0 = the emoji keyboard, 1 = this
 * server's own emoji, 2 = the GIF favourites. */
static int g_pick_tab;

static void *g_clay_mem;

/* Clay stores Clay_String by reference and only reads the characters when the
 * layout is finalised, i.e. after the declaring function has returned. Any text
 * built on the stack (channel names, timestamps, initials) therefore has to be
 * copied into storage that lives until Clay_EndLayout: this pool, reset once
 * per frame.
 *
 * The pool grows instead of wrapping. It used to be a fixed 128 KB that reset
 * itself when it filled up, which meant a busy frame - a long channel, a big
 * attachment list - wrote over the strings that earlier elements in the *same*
 * frame still pointed at, and the transcript drew the wrong text. Growing by
 * doubling costs nothing once it has settled, and the memory is freed at
 * shutdown; a frame that needs 300 KB keeps 512 KB, it does not lose the text.
 */
static char *g_strpool;
static size_t g_strpool_cap, g_strpool_used;

static void strpool_reset(void) { g_strpool_used = 0; }

static bool strpool_grow(size_t need) {
    size_t cap = g_strpool_cap ? g_strpool_cap : 64 * 1024;
    while (cap < need) cap *= 2;
    char *p = realloc(g_strpool, cap);
    if (!p) return false;
    g_strpool = p;
    g_strpool_cap = cap;
    return true;
}

static const char *fs(const char *fmt, ...) {
    if (!g_strpool && !strpool_grow(64 * 1024)) return "";
    for (;;) {
        size_t room = g_strpool_cap - g_strpool_used;
        if (room < 512 && !strpool_grow(g_strpool_used + 512)) return "";
        char *dst = g_strpool + g_strpool_used;
        room = g_strpool_cap - g_strpool_used;

        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(dst, room, fmt, ap);
        va_end(ap);
        if (n < 0) return "";
        if ((size_t)n >= room) {
            /* Truncated: make room for the whole string and format again. */
            if (!strpool_grow(g_strpool_used + (size_t)n + 1)) return "";
            continue;
        }
        g_strpool_used += (size_t)n + 1;
        return dst;
    }
}

/* ---- helpers ------------------------------------------------------------ */

static float ui_f(float v) { return v * g_scale; }

static float scale_for_height(int height) {
    float s = (float)height / UI_SCALE_BASE_H;
    if (s < 0.85f) s = 0.85f;
    if (s > 1.6f) s = 1.6f;
    return s;
}

void ui_set_scale(float scale) { g_scale_override = (scale > 0.0f) ? scale : 0.0f; }
float ui_scale(void) { return g_scale; }

static Color color(enum ThemeSlot slot) { return theme_color(slot); }

static void clay_error(Clay_ErrorData error) {
    fprintf(stderr, "clay: %s (line %d)\n", error.errorText.chars,
            error.errorType);
}

/* Nearest text field for a click, using last frame's boxes. */
static int field_at(float x, float y) {
    const FieldBox *boxes[MAX_FIELDS] = {&g_box_token, &g_box_email, &g_box_pass,
                                         &g_box_mfa};
    const int ids[MAX_FIELDS] = {F_TOKEN, F_EMAIL, F_PASS, F_MFA};
    for (int i = 0; i < MAX_FIELDS; i++) {
        const FieldBox *b = boxes[i];
        if (!b->found) continue;
        if (x >= b->box.x && x <= b->box.x + b->box.width &&
            y >= b->box.y && y <= b->box.y + b->box.height)
            return ids[i];
    }
    if (g_box_composer.found && x >= g_box_composer.box.x &&
        x <= g_box_composer.box.x + g_box_composer.box.width &&
        y >= g_box_composer.box.y &&
        y <= g_box_composer.box.y + g_box_composer.box.height)
        return F_COMPOSER;
    return F_NONE;
}

static TextField *tf_for(int focus, char **buf) {
    switch (focus) {
        case F_TOKEN:    *buf = g_token_input; return &g_tf_token;
        case F_EMAIL:    *buf = g_email_input; return &g_tf_email;
        case F_PASS:     *buf = g_password_input; return &g_tf_pass;
        case F_MFA:      *buf = g_mfa_input; return &g_tf_mfa;
        case F_COMPOSER: *buf = g_composer; return &g_tf_composer;
        default: *buf = NULL; return NULL;
    }
}

/* Width of the first `n` bytes of `s`, in pixels. */
static float prefix_width(const char *s, int n, int px) {
    return font_measure(px, s, n);
}

/* Caret index (bytes) nearest to x_rel pixels from the start of the text. */
static int caret_from_x(const TextField *tf, const char *buf, int px, float x_rel) {
    int n = (int)strlen(buf);
    int best = 0;
    float bestd = 1e9f;
    for (int i = 0; i <= n; i++) {
        if (i > 0 && i < n && ((unsigned char)buf[i] & 0xC0) == 0x80) continue;
        float w = prefix_width(buf, i, px) - tf->scroll;
        float d = fabsf(w - x_rel);
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

/* ---- smooth scrolling ---------------------------------------------------- */

/* One wheel notch, in pixels, before Clay's own 10x factor. */
#define WHEEL_PIXELS 9.0f

static void scroll_step(Platform *p, float dt) {
    /* Clay decides which container the wheel is over, clamps, and runs the
     * drag momentum; its result is read back as the *target*, and the offset
     * that actually gets drawn eases towards it. */
    float before[SCROLL_SLOTS];
    for (int i = 0; i < g_scroll_count; i++) {
        ScrollState *s = &g_scroll[i];
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(s->id);
        if (!d.found || !d.scrollPosition) { s->init = false; before[i] = 0.0f; continue; }
        before[i] = d.scrollPosition->y;
        if (!s->init) {
            /* First frame for this container: no animation, start where it is. */
            s->value = s->target = before[i];
            s->init = true;
        }
    }

    Clay_Vector2 delta = {0.0f, p->wheel * ui_f(WHEEL_PIXELS)};

    /* The emoji picker floats over the window, and Clay hands the wheel to
     * every container under the pointer - so a turn over the grid also scrolled
     * the channel list behind it. When the pointer is over the picker only the
     * picker scrolls, and the containers behind it are put back where they
     * were. */
    bool picker_owns_wheel = false;
    if (g_emoji_open) {
        Clay_ElementData pick = Clay_GetElementData(CLAY_ID("EmojiPicker"));
        if (pick.found &&
            p->mouse_x >= pick.boundingBox.x &&
            p->mouse_x <= pick.boundingBox.x + pick.boundingBox.width &&
            p->mouse_y >= pick.boundingBox.y &&
            p->mouse_y <= pick.boundingBox.y + pick.boundingBox.height)
            picker_owns_wheel = true;
    }

    Clay_UpdateScrollContainers(true, delta, dt);

    for (int i = 0; i < g_scroll_count; i++) {
        ScrollState *s = &g_scroll[i];
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(s->id);
        if (!d.found || !d.scrollPosition) { s->init = false; continue; }
        if (picker_owns_wheel && s->id.id != CLAY_ID("EmojiScroll").id) {
            d.scrollPosition->y = before[i];
            s->target = s->value = before[i];
            continue;
        }

        /* Repeated notches accumulate: add Clay's step to the target, not to
         * the (lagging) drawn offset. */
        float moved = d.scrollPosition->y - before[i];
        s->target += moved;

        float min = -(d.contentDimensions.height - d.scrollContainerDimensions.height);
        if (min > 0.0f) min = 0.0f;
        if (s->target > 0.0f) s->target = 0.0f;
        if (s->target < min) s->target = min;

        s->value = util_scroll_ease(s->value, s->target, dt);
        d.scrollPosition->y = s->value;
    }
}

/* True once the container has been laid out at least once, so its offset can be
 * read: an untouched one reports 0, which is not the same as "at the top". */
static bool scroll_ready(Clay_ElementId id) {
    for (int i = 0; i < g_scroll_count; i++)
        if (g_scroll[i].id.id == id.id) return g_scroll[i].init;
    return false;
}

/* The offset currently drawn for a scroll container (0 at the top). */
static float scroll_value(Clay_ElementId id) {
    for (int i = 0; i < g_scroll_count; i++)
        if (g_scroll[i].id.id == id.id && g_scroll[i].init) return g_scroll[i].value;
    return 0.0f;
}

/* Shift the message list by `dy` pixels without animating: both the drawn
 * offset and the target move, and Clay's own scroll position is updated so the
 * next layout starts from the corrected value. */
static void scroll_shift(Clay_ElementId id, float dy) {
    if (dy == 0.0f) return;
    for (int i = 0; i < g_scroll_count; i++) {
        if (g_scroll[i].id.id != id.id) continue;
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(g_scroll[i].id);
        if (!d.found || !d.scrollPosition) return;
        float max = d.contentDimensions.height - d.scrollContainerDimensions.height;
        float min = max > 0.0f ? -max : 0.0f;
        g_scroll[i].value += dy;
        g_scroll[i].target += dy;
        if (g_scroll[i].value > 0.0f) g_scroll[i].value = 0.0f;
        if (g_scroll[i].value < min) g_scroll[i].value = min;
        if (g_scroll[i].target > 0.0f) g_scroll[i].target = 0.0f;
        if (g_scroll[i].target < min) g_scroll[i].target = min;
        d.scrollPosition->y = g_scroll[i].value;
        return;
    }
}

/* Put a container straight at its bottom (used when a channel opens). */
static void scroll_to_bottom(Clay_ElementId id) {
    for (int i = 0; i < g_scroll_count; i++) {
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(g_scroll[i].id);
        if (!d.found || !d.scrollPosition) continue;
        if (id.id != g_scroll[i].id.id) continue;
        float max = d.contentDimensions.height - d.scrollContainerDimensions.height;
        float y = max > 0.0f ? -max : 0.0f;
        d.scrollPosition->y = y;
        g_scroll[i].value = y;
        g_scroll[i].target = y;
        g_scroll[i].init = true;
        return;
    }
}

/* ---- theme-aware clay colours ------------------------------------------- */

static Clay_Color cc(Color c) {
    return (Clay_Color){(float)c.r, (float)c.g, (float)c.b, (float)c.a};
}

static Clay_Color slot(enum ThemeSlot s) { return cc(color(s)); }

static const Clay_Color AVATAR_PALETTE[] = {
    {88, 101, 242, 255}, {235, 69, 90, 255},  {67, 181, 129, 255},
    {250, 166, 26, 255}, {114, 137, 218, 255}, {149, 165, 166, 255},
    {188, 71, 209, 255}, {14, 171, 114, 255},
};

static Clay_Color avatar_color(const char *s) {
    unsigned h = 0;
    while (*s) h = h * 31 + (unsigned char)*s++;
    return AVATAR_PALETTE[h % (sizeof AVATAR_PALETTE / sizeof AVATAR_PALETTE[0])];
}

static void fmt_time(const char *iso, char *out, size_t n) {
    out[0] = '\0';
    if (!iso || !iso[0]) return;
    const char *t = strchr(iso, 'T');
    if (t && strlen(t) >= 6) snprintf(out, n, "%.5s", t + 1);
    else str_cpy(out, n, iso);
}

/* ---- text fields --------------------------------------------------------- */

typedef struct FieldSpec {
    const char *label;
    TextField *tf;
    char *buf;
    int cap;
    int focus;
    bool mask;
    Clay_ElementId id;
} FieldSpec;

/* Draw one editor into its Clay box: selection, text and caret, all clipped. */
static void draw_field(const FieldSpec *f, const FieldBox *fb, Color fg,
                       Color sel_bg, Color caret_c, int px) {
    if (!fb->found || !f->buf[0]) {
        /* Nothing to draw, but a focused empty field still shows a caret. */
        if (g_focus != f->focus || !fb->found) return;
    }
    float pad = ui_f(12);
    float x = fb->box.x + pad;
    float y = fb->box.y;
    float w = fb->box.width - pad * 2.0f;
    float h = fb->box.height;
    if (w <= 2.0f) return;

    float tw = prefix_width(f->buf, (int)strlen(f->buf), px);
    /* Keep the caret visible: scroll so that it is never outside [0, w]. */
    float caret_x = prefix_width(f->buf, f->tf->caret, px);
    if (caret_x - f->tf->scroll > w - 2.0f)
        f->tf->scroll = caret_x - w + 2.0f;
    if (caret_x - f->tf->scroll < 0.0f) f->tf->scroll = caret_x;
    if (f->tf->scroll > tw - w && tw > w) f->tf->scroll = tw - w;
    if (f->tf->scroll < 0.0f) f->tf->scroll = 0.0f;

    gfx_scissor_push((int)x, (int)y, (int)w, (int)h);

    float baseline = y + (h + font_ascent(px) - font_descent(px)) * 0.5f;

    /* Selection behind the text. */
    if (f->focus == g_focus && tf_has_selection(f->tf)) {
        float x0 = prefix_width(f->buf, tf_sel_start(f->tf), px) - f->tf->scroll;
        float x1 = prefix_width(f->buf, tf_sel_end(f->tf), px) - f->tf->scroll;
        gfx_rect(NULL, 0, 0, 0, 0, (Color){0, 0, 0, 0}); /* no-op, keeps intent */
        if (x1 > x0) {
            Surface s = platform_surface(g_pl);
            gfx_rect(&s, x + x0, y + ui_f(6), x1 - x0, h - ui_f(12), sel_bg);
        }
    }

    Surface surf = platform_surface(g_pl);
    if (f->mask) {
        /* One '*' per code point, so a password of Arabic characters still
         * looks like a password. */
        char stars[512];
        int k = 0;
        for (const char *p = f->buf; *p && k < (int)sizeof stars - 1; p++)
            if (((unsigned char)*p & 0xC0) != 0x80) stars[k++] = '*';
        stars[k] = '\0';
        font_draw(&surf, x - f->tf->scroll, baseline, px, fg, stars, k);
    } else {
        font_draw(&surf, x - f->tf->scroll, baseline, px, fg, f->buf, -1);
    }

    /* Caret: solid for the first half of the blink, gone for the second. */
    if (f->focus == g_focus && fmod(g_time, 1.06) < 0.62) {
        float cx = x + caret_x - f->tf->scroll;
        gfx_rect(&surf, cx, y + ui_f(8), 1.6f, h - ui_f(16), caret_c);
    }
    gfx_scissor_pop();
}

/* ---- click routing ------------------------------------------------------- */

#define ACT_NONE          0
#define ACT_LOGIN         1
#define ACT_TOGGLE        2
#define ACT_SETTINGS      3
#define ACT_CLOSE_SETTINGS 4
#define ACT_THEME_LIGHT   5
#define ACT_THEME_DARK    6
#define ACT_THEME_SYSTEM  7
/* One id per saved login, and one to forget it: 16..23 and 24..31. */
#define ACT_PROFILE       16
#define ACT_PROFILE_FORGET (ACT_PROFILE + PROFILE_MAX)
/* Clicking an attached picture: 48..51 open it. */
#define ACT_ATTACH_PREVIEW 48
/* Emoji picker: one action per cell, over the whole keyboard, so the range is
 * wide and starts above every other action. */
#define EMOJI_ALL_MAX     2048
#define EMOJI_CELL_TOTAL  (EMOJI_ALL_MAX + GUILD_EMOJI_MAX)
#define ACT_PICK_TAB_EMOJI  250
#define ACT_PICK_TAB_CUSTOM 251
#define ACT_PICK_TAB_GIF    252
#define ACT_IMG_FAVORITE    253
#define ACT_GIF_INSERT      300   /* + PREFS_GIF_MAX */
#define ACT_EMOJI_INSERT  400
#define ACT_EMOJI_ATTACH  (ACT_EMOJI_INSERT + EMOJI_CELL_TOTAL + 1)
#define ACT_EMOJI_CLOSE   (ACT_EMOJI_ATTACH + 1)
/* Reaction chips are pressed like buttons: one action per chip *on screen this
 * frame*, with the message and the emoji recorded in the table below while the
 * row is built. */
#define ACT_REACTION_BASE (ACT_EMOJI_CLOSE + 1)
#define ACT_REACTION_MAX  128

/* One entry per reaction chip laid out this frame: what a press on it should
 * toggle. Filled in while the row is built, read by the click handler in the
 * same frame, because the action id only carries an index. */
typedef struct {
    char channel[32];
    char message[32];
    char emoji[32];
    char emoji_id[24];
    bool me;
    /* Where the chip was drawn last frame. The press is matched against this
     * box by hand: the transcript's scroll offset is applied when the frame is
     * painted, which Clay's own hit test does not know about. */
    Clay_BoundingBox box;
} ReactSlot;
static ReactSlot g_react_slot[ACT_REACTION_MAX];
static int g_react_slot_count;
/* Frame of the last chip press handled by hand in handle_click(). Clay can
 * report the same press as a hover a frame later; that echo must not toggle
 * the reaction a second time (two toggles look like nothing happened). */
static unsigned long g_react_handled_frame;
static bool g_react_handled;

/* The message context menu (right click) and the profile card (click on an
 * avatar). Kept clear of the emoji ids above. */
#define ACT_CTX_REPLY      192
#define ACT_CTX_REACT      193
#define ACT_CTX_COPY       194
#define ACT_CTX_LINK       195
#define ACT_CTX_DELETE     196
#define ACT_CTX_CLOSE      197
#define ACT_CTX_EMOJI_BASE 200   /* +8: the quick reactions in the menu */
#define ACT_CTX_COUNT      8

#define ACT_IMG_OPEN       232   /* right click on a picture */
#define ACT_IMG_LINK       233
#define ACT_IMG_COPY       234
#define ACT_PC_MENU        224   /* retired with the three dots: kept so the
                                  * numbers below do not move */
#define ACT_PC_COPY_ID     225
#define ACT_NAMES_DISPLAY  236
#define ACT_NAMES_USERNAME 237
#define ACT_RENDERER_CPU   238
#define ACT_RENDERER_GPU   239
#define ACT_PC_BLOCK       226
#define ACT_PC_FRIEND      227
#define ACT_PC_CLOSE       228

/* A compact, fixed palette of unicode emoji for the picker. The emoji font
 * draws them as pictures; there is no network involved and no ordering that
 * depends on the locale. */
static const char *const EMOJI_PICKER[] = {
    "\xF0\x9F\x98\x80", /* grinning */
    "\xF0\x9F\x98\x82", /* joy */
    "\xF0\x9F\xA4\xA3", /* rofl */
    "\xF0\x9F\x98\x8A", /* blush */
    "\xF0\x9F\x98\x8D", /* heart eyes */
    "\xF0\x9F\x98\x98", /* kiss */
    "\xF0\x9F\x98\x8E", /* cool */
    "\xF0\x9F\xA4\x94", /* thinking */
    "\xF0\x9F\x98\x85", /* sweat smile */
    "\xF0\x9F\x98\xAD", /* sob */
    "\xF0\x9F\x98\xA2", /* cry */
    "\xF0\x9F\x98\xA1", /* rage */
    "\xF0\x9F\xA5\xBA", /* pleading */
    "\xF0\x9F\x98\xB4", /* sleep */
    "\xF0\x9F\xA4\xAF", /* exploding head */
    "\xF0\x9F\xA5\xB3", /* party face */
    "\xF0\x9F\x91\x8D", /* thumbs up */
    "\xF0\x9F\x91\x8E", /* thumbs down */
    "\xF0\x9F\x91\x8F", /* clap */
    "\xF0\x9F\x99\x8F", /* pray */
    "\xF0\x9F\x92\xAA", /* muscle */
    "\xF0\x9F\x91\x80", /* eyes */
    "\xF0\x9F\xA4\x9D", /* handshake */
    "\xE2\x9C\x8C\xEF\xB8\x8F", /* victory */
    "\xF0\x9F\x91\x8B", /* wave */
    "\xF0\x9F\x99\x8C", /* raised hands */
    "\xF0\x9F\x94\xA5", /* fire */
    "\xE2\x9C\xA8", /* sparkles */
    "\xF0\x9F\x8E\x89", /* tada */
    "\xF0\x9F\x92\xAF", /* hundred */
    "\xE2\x9D\xA4\xEF\xB8\x8F", /* heart */
    "\xF0\x9F\x92\x94", /* broken heart */
    "\xE2\xAD\x90", /* star */
    "\xF0\x9F\x8C\x9F", /* glowing star */
    "\xE2\x9C\x85", /* check */
    "\xE2\x9D\x8C", /* cross */
    "\xE2\x9A\xA0\xEF\xB8\x8F", /* warning */
    "\xE2\x9D\x93", /* question */
    "\xE2\x9D\x97", /* exclamation */
    "\xF0\x9F\x92\xA1", /* bulb */
    "\xF0\x9F\x93\x8C", /* pin */
    "\xF0\x9F\x8E\xB5", /* music */
    "\xE2\x98\x95", /* coffee */
    "\xF0\x9F\x8D\x95", /* pizza */
    "\xF0\x9F\x8D\xBA", /* beer */
    "\xF0\x9F\x90\xB1", /* cat */
    "\xF0\x9F\x90\xB6", /* dog */
    "\xF0\x9F\x8C\x88", /* rainbow */
};
#define EMOJI_PICKER_COUNT \
    ((int)(sizeof EMOJI_PICKER / sizeof EMOJI_PICKER[0]))

static int g_pending_action;

/* Saved logins, decrypted once at startup (and after any change). */
static Profile g_profiles[PROFILE_MAX];
static int g_profiles_count;

static void profiles_reload(void) {
    g_profiles_count = profile_load_all(g_profiles, PROFILE_MAX);
}

/* Clay calls this while laying out any element the pointer is over, so a
 * press is recorded once, in layout order. */
static void on_hover(Clay_ElementId id, Clay_PointerData pd, void *userData) {
    (void)id;
    if (pd.state == CLAY_POINTER_DATA_PRESSED_THIS_FRAME) {
        g_pending_action = (int)(intptr_t)userData;
    }
}

/* Forward: build_main() lays these out before their bodies in the file. */
static void build_preview(void);
static void build_drop_hint(void);
static void build_ctx_menu(void);
static void build_profile_card(void);
static void build_emoji_picker(void);
/* Declared here because the paint passes that run after Clay (fields, pictures,
 * Markdown) all consult it, and they are defined before the menus. */
static Clay_Color fade(Clay_Color c, float t);
static bool scrim_open(void);
static float scrim_dim(void);
static bool panel_covers(const Clay_BoundingBox *box);
static Color dim_color(Color c, float dim);
static bool pointer_on_settings_panel(void);
static bool attach_is_image(int idx);

/* ---- login screen -------------------------------------------------------- */

static void build_field(const char *label, const char *text_hint, bool focused,
                        bool mask, Clay_ElementId id) {
    (void)text_hint;
    (void)mask;
    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(16)}}}) {
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(12), .textColor = slot(T_TEXT_MUTED)}));
    }

    CLAY(id, {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(40)},
                   .padding = CLAY_PADDING_ALL((uint16_t)ui_f(12)),
                   .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = focused ? slot(T_BG_INPUT) : slot(T_BG_HOVER),
        .cornerRadius = CLAY_CORNER_RADIUS(4),
        .border = focused ? (Clay_BorderElementConfig){
                      .width = {2, 2, 2, 2}, .color = slot(T_ACCENT)}
                          : (Clay_BorderElementConfig){0}}) {
        /* The text is drawn by draw_field() once the box is known. */
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(1)}}}) {}
    }
}

static void build_login(void) {
    CLAY(CLAY_ID("Root"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = slot(T_BG_APP)}) {
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(440)),
                                            CLAY_SIZING_FIT()},
                                 .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                 .padding = {ui_f(28), ui_f(28), ui_f(28), ui_f(28)},
                                 .childGap = (uint16_t)ui_f(12)},
                      .backgroundColor = slot(T_BG_SIDEBAR),
                      .cornerRadius = CLAY_CORNER_RADIUS(10),
                      .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
            /* Title */
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                CLAY_TEXT(CLAY_STRING("Claycord"), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(28), .textColor = slot(T_TEXT_BRIGHT)}));
            }
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                CLAY_TEXT(CLAY_STRING("Native Discord client - C, Clay and HarfBuzz"),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(13),
                                            .textColor = slot(T_TEXT_MUTED)}));
            }

            /* Saved logins: click a name to sign in without retyping anything.
             * The tokens are decrypted from ~/.config/claycord/profiles; the
             * file only ever holds AES-256-GCM ciphertext. */
            if (g_profiles_count > 0) {
                CLAY(CLAY_ID("SavedProfiles"), {
                    .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                               .layoutDirection = CLAY_TOP_TO_BOTTOM,
                               .childGap = (uint16_t)ui_f(4),
                               .padding = CLAY_PADDING_ALL((uint16_t)ui_f(8))},
                    .backgroundColor = slot(T_BG_APP),
                    .cornerRadius = CLAY_CORNER_RADIUS(8)}) {
                    CLAY_TEXT(CLAY_STRING("Saved profiles"),
                              CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(11),
                                                .textColor = slot(T_TEXT_MUTED)}));
                    for (int i = 0; i < g_profiles_count; i++) {
                        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                            CLAY_SIZING_FIXED(32)},
                                                 .childGap = (uint16_t)ui_f(6),
                                                 .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                                    CLAY_ALIGN_Y_CENTER}},
                                      .cornerRadius = CLAY_CORNER_RADIUS(4)}) {
                            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                                CLAY_SIZING_FIXED(32)},
                                                     .childGap = (uint16_t)ui_f(8),
                                                     .padding = {ui_f(8), ui_f(8), 0, 0},
                                                     .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                                        CLAY_ALIGN_Y_CENTER}},
                                          .cornerRadius = CLAY_CORNER_RADIUS(4)}) {
                                Clay_OnHover(on_hover, (void *)(intptr_t)(ACT_PROFILE + i));
                                CLAY_TEXT(DSTR(g_profiles[i].name), CLAY_TEXT_CONFIG(
                                    {.fontSize = (uint16_t)ui_f(14),
                                     .textColor = slot(T_TEXT_BRIGHT)}));
                                CLAY_TEXT(CLAY_STRING("sign in"), CLAY_TEXT_CONFIG(
                                    {.fontSize = (uint16_t)ui_f(11),
                                     .textColor = slot(T_ACCENT_SOFT)}));
                            }
                            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIXED(32),
                                                               CLAY_SIZING_FIXED(32)},
                                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                                        CLAY_ALIGN_Y_CENTER}},
                                          .cornerRadius = CLAY_CORNER_RADIUS(4)}) {
                                Clay_OnHover(on_hover, (void *)(intptr_t)(ACT_PROFILE_FORGET + i));
                                CLAY_TEXT(CLAY_STRING("x"), CLAY_TEXT_CONFIG(
                                    {.fontSize = (uint16_t)ui_f(12),
                                     .textColor = slot(T_TEXT_MUTED)}));
                            }
                        }
                    }
                }
            }

            /* Mode switch: token <-> email + password */
            CLAY(CLAY_ID("LoginModeLink"), {
                                     .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                Clay_OnHover(on_hover, (void *)(intptr_t)ACT_TOGGLE);
                CLAY_TEXT(DSTR(g_login_mode == 0 ? "Login with email & password"
                                                 : "Use a token instead"),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(13),
                                            .textColor = slot(T_ACCENT_SOFT)}));
            }

            if (g_app.needs_mfa) {
                build_field("2FA code", "", g_focus == F_MFA, false,
                            CLAY_ID("mfa_field"));
            } else if (g_login_mode == 0) {
                build_field("Token", "", g_focus == F_TOKEN, false,
                            CLAY_ID("token_field"));
            } else {
                build_field("Email", "", g_focus == F_EMAIL, false,
                            CLAY_ID("email_field"));
                build_field("Password", "", g_focus == F_PASS, true,
                            CLAY_ID("pass_field"));
            }

            /* Login button */
            bool can_go = g_app.needs_mfa ? g_mfa_input[0] != '\0'
                          : (g_login_mode == 0 ? g_token_input[0] != '\0'
                                               : (g_email_input[0] && g_password_input[0]));
            CLAY(CLAY_ID("LoginButton"), {
                          .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(44)},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}},
                          .backgroundColor = can_go ? slot(T_ACCENT) : slot(T_BG_HOVER),
                          .cornerRadius = CLAY_CORNER_RADIUS(6)}) {
                /* This used to be wired to ACT_TOGGLE - the same action as the
                 * "use a token instead" link above it - so pressing Login just
                 * switched the form back and forth and never logged in. */
                Clay_OnHover(on_hover, (void *)(intptr_t)ACT_LOGIN);
                CLAY_TEXT(DSTR(g_app.connecting ? "Connecting..." : "Login"),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(16),
                                            .textColor = slot(T_TEXT_BRIGHT)}));
            }

            if (g_app.error[0]) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()}}}) {
                    CLAY_TEXT(DSTR(g_app.error), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_RED),
                         .wrapMode = CLAY_TEXT_WRAP_WORDS}));
                }
            } else if (g_app.status_text[0]) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()}}}) {
                    CLAY_TEXT(DSTR(g_app.status_text), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_GREEN),
                         .wrapMode = CLAY_TEXT_WRAP_WORDS}));
                }
            }
        }
    }
}

/* ---- main screen --------------------------------------------------------- */

/* The rail needs the guild list; gather it once per frame into a small array. */
#define RAIL_MAX 200
typedef struct RailEntry {
    char name[USERNAME_MAX];
    char id[32];
    char icon[128];
    bool is_dm;
} RailEntry;

static RailEntry g_rail[RAIL_MAX];
static size_t g_rail_count;

static void rail_collect(const Guild *g, size_t index, void *ud) {
    (void)ud;
    if (index >= RAIL_MAX) return;
    str_cpy(g_rail[index].name, USERNAME_MAX, g->name);
    str_cpy(g_rail[index].id, sizeof g_rail[index].id, g->id);
    str_cpy(g_rail[index].icon, sizeof g_rail[index].icon, g->icon);
    g_rail[index].is_dm = g->is_dm;
    if (index + 1 > g_rail_count) g_rail_count = index + 1;
}

/* Where each rail tile sits on screen, in the order they are drawn: the DMs
 * pinned at the top first, then the servers, which scroll. RailTile<k> is the
 * element id of the k-th tile, so a click can be matched against the boxes Clay
 * actually laid out - which already account for the server list's scroll
 * offset. */
static int g_rail_display[RAIL_MAX];
static int g_rail_display_count;

/* One 48 px tile: the guild's icon when the CDN has delivered it, its initial
 * otherwise, rounded, and highlighted when it is the open guild. */
static void rail_tile(size_t i, int selected) {
    bool sel = (int)i == selected;
    const char *label = fs("%c", g_rail[i].is_dm
                                    ? '@'
                                    : (g_rail[i].name[0] ? g_rail[i].name[0] : '#'));

    /* A guild has an icon *hash*; the pixels are a CDN URL. DMs have neither,
     * so they keep the @ tile. */
    char url[320] = "";
    if (!g_rail[i].is_dm && g_rail[i].icon[0] && g_rail[i].id[0]) {
        snprintf(url, sizeof url, "%s/icons/%s/%s.png?size=64",
                 DISCORD_CDN_BASE, g_rail[i].id, g_rail[i].icon);
    }
    bool have_px = img_ready(url);
    Clay_ElementId tile = img_slot(url, IMG_CLIP_NONE, sel ? ui_f(16) : ui_f(24));

    CLAY(tile, {
        .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(48)), CLAY_SIZING_FIXED(ui_f(48))},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = sel ? slot(T_ACCENT) : slot(T_BG_HOVER),
        .cornerRadius = CLAY_CORNER_RADIUS(sel ? ui_f(16) : ui_f(24))}) {
        if (!have_px) {
            CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(18),
                 .textColor = slot(sel ? T_ON_ACCENT : T_TEXT_NORMAL)}));
        }
    }
}

static void build_guild_rail(void) {
    g_rail_count = 0;
    state_for_each_guild(rail_collect, NULL);

    int selected = state_selected_guild();

    /* Direct messages stay where they are; the servers scroll under them, the
     * way the real client keeps the DMs button pinned. */
    int dms = 0, servers = 0;
    g_rail_display_count = 0;
    for (size_t i = 0; i < g_rail_count; i++) {
        if (!g_rail[i].is_dm) continue;
        g_rail_display[g_rail_display_count++] = (int)i;
        dms++;
    }
    for (size_t i = 0; i < g_rail_count; i++) {
        if (g_rail[i].is_dm) continue;
        if (g_rail_display_count < RAIL_MAX) g_rail_display[g_rail_display_count++] = (int)i;
        servers++;
    }

    CLAY(CLAY_ID("Rail"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(72)), CLAY_SIZING_GROW(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM,
                   .padding = {0, 0, ui_f(12), ui_f(12)},
                   .childGap = (uint16_t)ui_f(8),
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_TOP}},
        .backgroundColor = slot(T_BG_RAIL)}) {
        /* The DMs button and the servers are one column: the rail is short on a
         * laptop, and a DM icon pinned above a list that scrolls under it ends
         * up with its own half of the column scrolling while it cannot - so
         * everything here scrolls together, with a rule between the two. */
        CLAY(CLAY_ID("GuildScroll"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .padding = {ui_f(12), ui_f(12), 0, 0},
                       .childGap = (uint16_t)ui_f(8),
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_TOP}},
            .clip = {.vertical = true, .childOffset = Clay_GetScrollOffset()}}) {
            int k = 0;
            for (int d = 0; d < dms; d++, k++) {
                CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("RailTile"), (uint32_t)k), {
                    .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(48)),
                                          CLAY_SIZING_FIXED(ui_f(48))}}}) {
                    rail_tile((size_t)g_rail_display[k], selected);
                }
            }
            /* A thin rule separates the DMs from the servers, and only when
             * both halves are there. */
            if (dms > 0 && servers > 0) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(32)),
                                                    CLAY_SIZING_FIXED(1)}},
                              .backgroundColor = slot(T_DIVIDER)}) {
                }
            }
            for (int s = 0; s < servers && k < RAIL_MAX; s++, k++) {
                CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("RailTile"), (uint32_t)k), {
                    .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(48)),
                                          CLAY_SIZING_FIXED(ui_f(48))}}}) {
                    rail_tile((size_t)g_rail_display[k], selected);
                }
            }
        }
    }
}

static void build_channel_rows(void);

/* The user panel: pinned to the bottom of the sidebar, outside the scroll
 * container, so it stays put while the channel list scrolls under it. */
static void build_profile_panel(void) {
    char uname[USERNAME_MAX] = "";
    str_cpy(uname, sizeof uname, g_app.user_name[0] ? g_app.user_name : "you");
    const char *status = g_app.gateway_ready ? "Online"
                         : (g_app.connecting ? "Connecting..." : "Offline");

    char url[320] = "";
    if (g_app.avatar_url[0]) str_cpy(url, sizeof url, g_app.avatar_url);
    bool have_px = img_ready(url);
    Clay_ElementId bubble = img_slot(url, IMG_CLIP_NONE, -1.0f);

    CLAY(CLAY_ID("Profile"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(58))},
                   .padding = {ui_f(10), ui_f(10), ui_f(8), ui_f(8)},
                   .childGap = (uint16_t)ui_f(8),
                   .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = slot(T_BG_RAIL),
        .border = {.width = {0, 0, 1, 0}, .color = slot(T_DIVIDER)}}) {
        CLAY(bubble, {.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(34)),
                                            CLAY_SIZING_FIXED(ui_f(34))},
                                 .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                    CLAY_ALIGN_Y_CENTER}},
                      .backgroundColor = avatar_color(uname),
                      .cornerRadius = CLAY_CORNER_RADIUS(ui_f(17))}) {
            if (!have_px) {
                CLAY_TEXT(DSTR(fs("%c", uname[0])), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(15), .textColor = slot(T_ON_ACCENT)}));
            }
        }

        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                 .layoutDirection = CLAY_TOP_TO_BOTTOM, .childGap = 1}}) {
            CLAY_TEXT(DSTR(fs("%s", uname)), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(14), .textColor = slot(T_TEXT_BRIGHT)}));
            CLAY_TEXT(DSTR(status), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
        }

        /* Settings lives here (bottom-left, like Discord) rather than in a menu
         * bar nobody would find in a borderless window. */
        CLAY(CLAY_ID("SettingsButton"), {
            .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(58)), CLAY_SIZING_FIXED(ui_f(24))},
                       .padding = {ui_f(6), ui_f(6), 0, 0},
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
            .backgroundColor = slot(T_BG_HOVER),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(5))}) {
            Clay_OnHover(on_hover, (void *)(intptr_t)ACT_SETTINGS);
            CLAY_TEXT(CLAY_STRING("Settings"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_NORMAL)}));
        }
    }
}

static void build_sidebar(void) {
    char gname[USERNAME_MAX] = "";
    state_selected_guild_name(gname, sizeof gname);
    if (!gname[0]) str_cpy(gname, sizeof gname, "Claycord");
    const char *gtitle = fs("%s", gname);

    /* The selected server's icon, if it has one, sits left of its name. */
    char gicon_url[320] = "";
    char gid[32] = "", gicon[128] = "";
    for (size_t i = 0; i < g_rail_count; i++) {
        if ((int)i != state_selected_guild()) continue;
        str_cpy(gid, sizeof gid, g_rail[i].id);
        str_cpy(gicon, sizeof gicon, g_rail[i].icon);
    }
    if (gid[0] && gicon[0])
        snprintf(gicon_url, sizeof gicon_url, "%s/icons/%s/%s.png?size=64",
                 DISCORD_CDN_BASE, gid, gicon);
    bool have_icon = img_ready(gicon_url);
    Clay_ElementId header_icon = img_slot(gicon_url, IMG_CLIP_NONE, ui_f(6));

    CLAY(CLAY_ID("Sidebar"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(240)), CLAY_SIZING_GROW(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM},
        .backgroundColor = slot(T_BG_SIDEBAR)}) {
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(48)},
                                 .padding = {ui_f(12), ui_f(16), 0, 0},
                                 .childGap = (uint16_t)ui_f(8),
                                 .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                      .border = {.width = {0, 0, 1, 0}, .color = slot(T_DIVIDER)}}) {
            if (gicon_url[0]) {
                CLAY(header_icon, {
                    .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(22)),
                                          CLAY_SIZING_FIXED(ui_f(22))}},
                    .backgroundColor = slot(T_BG_HOVER),
                    .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
                    if (!have_icon) {
                        CLAY_TEXT(DSTR(fs("%c", gname[0])), CLAY_TEXT_CONFIG(
                            {.fontSize = (uint16_t)ui_f(12),
                             .textColor = slot(T_TEXT_NORMAL)}));
                    }
                }
            }
            CLAY_TEXT(DSTR(gtitle), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(15), .textColor = slot(T_TEXT_BRIGHT)}));
        }

        CLAY(CLAY_ID("ChannelScroll"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .padding = {ui_f(8), ui_f(8), ui_f(8), ui_f(8)},
                       .childGap = 2},
            .clip = {.vertical = true, .childOffset = Clay_GetScrollOffset()}}) {
            build_channel_rows();
        }

        build_profile_panel();
    }
}

/* Channel rows are declared from the state callback, so the array is walked
 * once and each row declared inline. */
static int g_channel_index;
static int g_channel_selected;

static void channel_row(const Channel *c, size_t index, void *ud) {
    (void)ud;
    bool sel = (int)index == g_channel_selected;
    bool dm = c->type == 1 || c->type == 3;
    const char *sigil = dm ? "@" : "#";
    /* A DM is a person: show the display name or the handle, whichever the
     * settings sheet was last set to. */
    const char *who = dm ? prefs_person_name(c->name, c->username) : c->name;
    const char *label = fs("%s %s", sigil, who);
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("Channel"), (uint32_t)index), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(34))},
                   .padding = {ui_f(8), ui_f(8), ui_f(8), ui_f(8)},
                   .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = sel ? slot(T_BG_ACTIVE) : slot(T_BG_SIDEBAR),
        .cornerRadius = CLAY_CORNER_RADIUS(4)}) {
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(15),
             .textColor = sel ? slot(T_TEXT_BRIGHT) : slot(T_TEXT_MUTED)}));
    }
    g_channel_index++;
}

static void build_channel_rows(void) {
    g_channel_index = 0;
    g_channel_selected = state_selected_channel();
    state_for_each_channel(channel_row, NULL);
}

/* ---- messages ------------------------------------------------------------ */

/* "👍 3" for a unicode reaction, or the CDN picture's code point followed by
 * the count for a custom one. Both are ordinary text to the renderer, so a
 * custom emoji in a chip is drawn by the same code that draws it in a message. */
static const char *reaction_label(const Reaction *r) {
    if (r->emoji_id[0]) {
        char token[80], pic[16];
        snprintf(token, sizeof token, "<:%s:%s>", r->emoji, r->emoji_id);
        emoji_rewrite(token, pic, (int)sizeof pic);
        return fs("%s %d", pic, r->count);
    }
    return fs("%s %d", r->emoji[0] ? r->emoji : "?", r->count);
}

/* ---- rich message bodies ------------------------------------------------- */

static MdColors md_theme_colors(void) {
    MdColors c;
    c.text = color(T_TEXT_NORMAL);
    c.muted = color(T_TEXT_MUTED);
    c.accent = color(T_ACCENT);
    c.code_bg = color(T_BG_COMPOSER);
    c.code_text = color(T_TEXT_BRIGHT);
    c.spoiler = color(T_TEXT_MUTED);
    c.quote_bar = color(T_ACCENT_SOFT);
    return c;
}

/* The same colours, darkened: used for message text that sits behind a modal's
 * scrim (everything drawn after Clay is above the scrim, so it has to be dimmed
 * by hand). */
static void md_dim_colors(MdColors *c, float dim) {
    if (!c || dim <= 0.0f) return;
    c->text = dim_color(c->text, dim);
    c->muted = dim_color(c->muted, dim);
    c->accent = dim_color(c->accent, dim);
    c->code_bg = dim_color(c->code_bg, dim);
    c->code_text = dim_color(c->code_text, dim);
    c->spoiler = dim_color(c->spoiler, dim);
    c->quote_bar = dim_color(c->quote_bar, dim);
}

static bool md_slot_add(const MdText *t, Clay_ElementId *out, bool muted) {
    if (!t || g_md_count >= MD_SLOTS) return false;
    MdSlot *s = &g_md[g_md_count];
    s->id = Clay_GetElementIdWithIndex(CLAY_STRING("MdText"),
                                       (uint32_t)g_md_count);
    s->text = t;
    s->muted = muted;
    g_md_count++;
    *out = s->id;
    return true;
}

/* Reserve room for a Markdown body at `width` pixels. The element itself is
 * empty: the painted glyphs arrive after render_clay(), which is what lets
 * message rows keep one style per span without Clay knowing about styles. */
static void md_block_ex(const char *src, int px, float width, bool muted) {
    if (!src || !src[0] || width < 8.0f) return;
    MdText *t = md_layout(&g_md_arena, src, -1, px, width);
    Clay_ElementId id;
    if (t && md_slot_add(t, &id, muted)) {
        CLAY(id, {.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                        CLAY_SIZING_FIXED(t->height)}}}) {
        }
        return;
    }
    /* Arena full (or nothing drawable): keep the message readable. */
    CLAY_TEXT(DSTR(fs("%s", src)), CLAY_TEXT_CONFIG(
        {.fontSize = (uint16_t)px,
         .textColor = slot(muted ? T_TEXT_MUTED : T_TEXT_NORMAL),
         .wrapMode = CLAY_TEXT_WRAP_WORDS}));
}

static void md_block(const char *src, int px, float width) {
    md_block_ex(src, px, width, false);
}

/* Choose the on-screen box for a picture. Known dimensions keep their aspect
 * ratio inside max_w x max_h; unknown ones get a 16:9 preview slot that the
 * decoder fills when the download lands. Tiny images are lifted to a legible
 * thumbnail, the way Discord does. */
static void image_box_size(int iw, int ih, float max_w, float max_h,
                           float *out_w, float *out_h) {
    float w, h;
    if (iw > 0 && ih > 0) {
        w = (float)iw;
        h = (float)ih;
        float sc = 1.0f;
        if (w > max_w) sc = max_w / w;
        if (h * sc > max_h) sc = max_h / h;
        w *= sc;
        h *= sc;
        if (w < ui_f(48) && h < ui_f(48) && max_w >= ui_f(48)) {
            float up = ui_f(48) / (w < h ? w : h);
            w *= up;
            h *= up;
        }
    } else {
        w = max_w < ui_f(300) ? max_w : ui_f(300);
        h = w * 9.0f / 16.0f;
        if (h > max_h) {
            h = max_h;
            w = h * 16.0f / 9.0f;
        }
    }
    if (w > max_w) w = max_w;
    if (h > max_h) h = max_h;
    if (w < ui_f(32)) w = ui_f(32);
    if (h < ui_f(24)) h = ui_f(24);
    *out_w = w;
    *out_h = h;
}

/* How wide an inline copy may be: comfortably more than any message column,
 * and small enough that a 4000 px screenshot costs 0.8 MB instead of 64. */
#define INLINE_IMAGE_MAX_W 720

static void image_element(const char *url, int iw, int ih, float max_w,
                          float max_h, const char *link) {
    if (!url || !url[0]) return;
    float dw, dh;
    image_box_size(iw, ih, max_w, max_h, &dw, &dh);
    int at = g_img_count;
    Clay_ElementId id = img_slot_link(url, IMG_CLIP_MESSAGES, ui_f(4), true,
                                      link);
    if (at < IMG_MAX && g_img_count == at + 1)
        g_img[at].inline_max_w = INLINE_IMAGE_MAX_W;
    CLAY(id, {.layout = {.sizing = {CLAY_SIZING_FIXED(dw),
                                    CLAY_SIZING_FIXED(dh)}},
              .backgroundColor = slot(T_BG_INPUT),
              .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4))}) {
        /* Pixels come from draw_images(). */
    }
}

static const char *attach_base_name(int idx) {
    const char *slash = strrchr(g_attach[idx], '/');
    return slash ? slash + 1 : g_attach[idx];
}

/* Split "holiday-photo-of-the-harbour-at-sunset.PNG" into the part worth
 * reading and the part worth labelling: the chip shows a shortened base name
 * and a small badge with the extension, which is what tells a .png from a .zip
 * at a glance. A file with no extension keeps its whole (shortened) name. */
static void split_name(const char *name, char *base, size_t base_sz,
                       char *ext, size_t ext_sz) {
    base[0] = '\0';
    ext[0] = '\0';
    if (!name || !name[0] || base_sz < 4) return;

    const char *slash = strrchr(name, '/');
    const char *start = slash ? slash + 1 : name;
    const char *dot = strrchr(start, '.');
    if (dot == start) dot = NULL;   /* ".bashrc" is a name, not an extension */

    size_t len = dot ? (size_t)(dot - start) : strlen(start);
    bool cut = len > 22;
    if (cut) len = 22;
    if (len > base_sz - 4) len = base_sz - 4;
    memcpy(base, start, len);
    base[len] = '\0';
    if (cut) str_cpy(base + len, base_sz - len, "\xE2\x80\xA6");   /* ... */

    if (dot && dot[1] && ext_sz > 2) {
        snprintf(ext, ext_sz, "%s", dot + 1);
        for (char *s = ext; *s; s++)
            if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
    }
}

/* Last path segment of a URL or a path, without the query string: the menu
 * header for a picture. Points into a static buffer, so it is used at once. */
static const char *url_basename(const char *url) {
    static char out[96];
    out[0] = '\0';
    if (!url || !url[0]) return out;
    size_t n = strcspn(url, "?#");
    const char *start = url;
    for (size_t i = 0; i < n; i++)
        if (url[i] == '/') start = url + i + 1;
    size_t len = (size_t)(url + n - start);
    if (len >= sizeof out) len = sizeof out - 1;
    memcpy(out, start, len);
    out[len] = '\0';
    return out;
}

/* The little rounded tag after a shortened file name. `ext` is copied into the
 * frame pool: Clay reads the characters after this function has returned, so a
 * caller's stack buffer would be gone by then. */
static void ext_badge(const char *ext) {
    if (!ext || !ext[0]) return;
    ext = fs("%s", ext);
    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()},
                             .padding = {ui_f(4), ui_f(4), ui_f(1), ui_f(1)}},
                  .backgroundColor = slot(T_BG_ACTIVE),
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4))}) {
        CLAY_TEXT(DSTR(ext), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(9), .textColor = slot(T_TEXT_MUTED)}));
    }
}

/* A non-picture attachment: the name, its size, and a paperclip. */
static void attachment_block(const Attachment *a, float max_w) {
    if (attachment_is_image(a)) {
        image_element(a->url, a->width, a->height, max_w, ui_f(320), a->url);
        return;
    }
    char size[24] = "";
    if (a->size >= 1024 * 1024)
        snprintf(size, sizeof size, "%.1f MB", (double)a->size / (1024.0 * 1024.0));
    else if (a->size >= 1024)
        snprintf(size, sizeof size, "%.0f KB", (double)a->size / 1024.0);
    else if (a->size > 0)
        snprintf(size, sizeof size, "%ld B", a->size);

    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()},
                             .padding = {ui_f(9), ui_f(9), ui_f(5), ui_f(5)},
                             .childGap = (uint16_t)ui_f(6),
                             .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                CLAY_ALIGN_Y_CENTER}},
                  .backgroundColor = slot(T_BG_INPUT),
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(5)),
                  .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
        CLAY_TEXT(CLAY_STRING("\xF0\x9F\x93\x8E"), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_TEXT_MUTED)}));
        char base_name[64], ext[16];
        split_name(a->filename[0] ? a->filename : "attachment", base_name,
                   sizeof base_name, ext, sizeof ext);
        /* Copied out of the stack frame: Clay reads these after we return. */
        const char *base_p = fs("%s", base_name);
        const char *size_p = fs("%s", size);
        CLAY_TEXT(DSTR(base_p), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_TEXT_NORMAL)}));
        ext_badge(ext);
        if (size_p[0]) {
            CLAY_TEXT(DSTR(size_p), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
        }
    }
}

/* An embed's accent: the colour the bot chose, or the theme's accent. */
static Clay_Color embed_accent(const Embed *e) {
    if (e->color) {
        return (Clay_Color){(float)((e->color >> 16) & 0xFF),
                            (float)((e->color >> 8) & 0xFF),
                            (float)(e->color & 0xFF), 255.0f};
    }
    return slot(T_ACCENT);
}

static bool url_has_suffix(const char *url, const char *ext) {
    if (!url || !url[0]) return false;
    size_t n = strcspn(url, "?#");
    size_t e = strlen(ext);
    if (n < e) return false;
    return strncasecmp(url + n - e, ext, e) == 0;
}

/* A GIF / picture preview: Discord marks it "gifv", "image" or "video" and
 * shows the media on its own, without the link-preview card around it. */
static bool embed_is_media(const Embed *e) {
    if (!e) return false;
    if (!strcasecmp(e->type, "gifv") || !strcasecmp(e->type, "image") ||
        !strcasecmp(e->type, "video"))
        return true;
    /* Some bots omit the type. A lone .gif with no card text is still a GIF,
     * so render it like one instead of wrapping it in a title/footer card. */
    if (e->image_url[0] && !e->title[0] && !e->description[0] &&
        !e->author[0] && !e->footer[0] &&
        (url_has_suffix(e->image_url, ".gif") ||
         url_has_suffix(e->url, ".gif")))
        return true;
    return false;
}

static bool message_has_media_embed(const Message *m) {
    for (int i = 0; i < m->embed_count; i++)
        if (embed_is_media(&m->embeds[i])) return true;
    return false;
}

/* True when the whole body is one or more bare URLs. Discord hides that text
 * when the preview already shows the picture, so a message that is only a GIF
 * link must not display the link above the GIF. */
static bool text_is_only_urls(const char *s) {
    bool any = false;
    while (s && *s) {
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        if (!*s) break;
        if (*s == '<') {
            s++;
            if (strncmp(s, "http://", 7) != 0 && strncmp(s, "https://", 8) != 0)
                return false;
            while (*s && *s != '>' && *s != ' ' && *s != '\t' &&
                   *s != '\r' && *s != '\n')
                s++;
            if (*s != '>') return false;
            s++;
            any = true;
            continue;
        }
        if (strncmp(s, "http://", 7) != 0 && strncmp(s, "https://", 8) != 0)
            return false;
        any = true;
        while (*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') s++;
    }
    return any;
}

static void embed_text_column(const Embed *e, float text_w) {
    if (e->author[0]) {
        CLAY_TEXT(DSTR(e->author), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED),
             .wrapMode = CLAY_TEXT_WRAP_WORDS}));
    }
    if (e->title[0]) {
        CLAY_TEXT(DSTR(e->title), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(15), .textColor = slot(T_TEXT_BRIGHT),
             .wrapMode = CLAY_TEXT_WRAP_WORDS}));
    }
    if (e->description[0])
        md_block(e->description, (int)ui_f(14), text_w);

    for (int i = 0; i < e->field_count; i++) {
        const EmbedField *f = &e->fields[i];
        if (f->name[0]) {
            CLAY_TEXT(DSTR(f->name), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(12), .textColor = slot(T_TEXT_BRIGHT),
                 .wrapMode = CLAY_TEXT_WRAP_WORDS}));
        }
        if (f->value[0]) {
            CLAY_TEXT(DSTR(f->value), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_TEXT_NORMAL),
                 .wrapMode = CLAY_TEXT_WRAP_WORDS}));
        }
    }

    if (e->image_url[0])
        image_element(e->image_url, e->image_w, e->image_h, text_w,
                      ui_f(240), e->image_url);

    if (e->footer[0]) {
        CLAY_TEXT(DSTR(e->footer), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED),
             .wrapMode = CLAY_TEXT_WRAP_WORDS}));
    }
}

/* One embed card: accent rule, author/title/description, fields, picture and
 * footer, with the thumbnail on the right when Discord sent one. Media embeds
 * (GIFs and single pictures) skip the card entirely and are drawn as a plain
 * picture, the way Discord shows them. */
static void embed_block(const Embed *e, float max_w) {
    if (embed_is_media(e)) {
        const char *pic = e->image_url[0] ? e->image_url : e->thumbnail_url;
        if (pic[0]) {
            int iw = e->image_url[0] ? e->image_w : e->thumbnail_w;
            int ih = e->image_url[0] ? e->image_h : e->thumbnail_h;
            image_element(pic, iw, ih, max_w, ui_f(360), pic);
        }
        return;
    }

    float pad = ui_f(10);
    float gap = ui_f(8);
    float text_w = max_w - pad * 2.0f - ui_f(3);
    bool thumb = e->thumbnail_url[0] != '\0';
    if (thumb) text_w -= ui_f(64) + gap;
    if (text_w < ui_f(80)) text_w = ui_f(80);
    Clay_Color accent = embed_accent(e);

    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                             .layoutDirection = CLAY_TOP_TO_BOTTOM,
                             .padding = CLAY_PADDING_ALL((uint16_t)pad),
                             .childGap = (uint16_t)ui_f(3)},
                  .backgroundColor = slot(T_BG_INPUT),
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6)),
                  .border = {.width = {3, 0, 0, 0}, .color = accent}}) {
        if (thumb) {
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                CLAY_SIZING_FIT()},
                                     .childGap = (uint16_t)gap,
                                     .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                        CLAY_ALIGN_Y_TOP}}}) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                    CLAY_SIZING_FIT()},
                                         .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                         .childGap = (uint16_t)ui_f(3)}}) {
                    embed_text_column(e, text_w);
                }
                Clay_ElementId thumb_id = img_slot_link(
                    e->thumbnail_url, IMG_CLIP_MESSAGES, ui_f(4), true,
                    e->thumbnail_url);
                CLAY(thumb_id, {
                    .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(64)),
                                          CLAY_SIZING_FIXED(ui_f(64))}},
                    .backgroundColor = slot(T_BG_COMPOSER),
                    .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4))}) {
                }
            }
        } else {
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                CLAY_SIZING_FIT()},
                                     .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                     .childGap = (uint16_t)ui_f(3)}}) {
                embed_text_column(e, text_w);
            }
        }
    }
}

/* ---- big emoji -----------------------------------------------------------
 * Discord draws a message that is nothing but emoji as emoji, not as text:
 * three of them fill a line, and the more of them there are, the smaller they
 * get - a hundred thumbs-up should not be a hundred 40 px pictures. A message
 * with any other character in it keeps the ordinary text path.
 */
typedef struct {
    Clay_ElementId id;
    uint32_t cp;
    int px;
} BigEmoji;

static BigEmoji g_big_emoji[64];
static int g_big_emoji_count;

/* Decode one UTF-8 code point; returns the bytes consumed (0 at the end). */
static int utf8_next(const char *s, uint32_t *out) {
    const unsigned char *u = (const unsigned char *)s;
    if (!u[0]) return 0;
    int n;
    uint32_t cp;
    if (u[0] < 0x80) { *out = u[0]; return 1; }
    else if ((u[0] & 0xE0) == 0xC0) { n = 2; cp = u[0] & 0x1Fu; }
    else if ((u[0] & 0xF0) == 0xE0) { n = 3; cp = u[0] & 0x0Fu; }
    else if ((u[0] & 0xF8) == 0xF0) { n = 4; cp = u[0] & 0x07u; }
    else { *out = 0xFFFD; return 1; }
    for (int i = 1; i < n; i++) {
        if ((u[i] & 0xC0) != 0x80) { *out = 0xFFFD; return 1; }
        cp = (cp << 6) | (u[i] & 0x3Fu);
    }
    *out = cp;
    return n;
}

/* Is `content` nothing but emoji (and whitespace)? Fills `out` with the code
 * points to draw and returns how many, or -1 when there is anything else in
 * the message. Custom emoji are rewritten first, so a message of them lands
 * here too. */
static int emoji_only(const char *content, uint32_t *out, int cap) {
    if (!content || !content[0]) return -1;
    char rewritten[CONTENT_MAX];
    emoji_rewrite(content, rewritten, (int)sizeof rewritten);

    int n = 0;
    const char *p = rewritten;
    while (*p) {
        uint32_t cp = 0;
        int used = utf8_next(p, &cp);
        if (!used) break;
        p += used;
        if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r') continue;
        /* Joiners and variation selectors belong to the emoji before them. */
        if (cp == 0xFE0F || cp == 0xFE0E || cp == 0x200D) continue;
        if (cp >= 0x1F3FB && cp <= 0x1F3FF) continue;   /* skin tones */
        if (!emoji_has_picture(cp)) return -1;         /* text: not jumbo */
        if (n >= cap) return -1;                        /* too many to be jumbo */
        out[n++] = cp;
    }
    return n > 0 ? n : -1;
}

/* How big one emoji is when a message holds `n` of them. */
static int emoji_size_for(int n) {
    if (n <= 3) return 40;
    if (n <= 6) return 32;
    if (n <= 12) return 26;
    if (n <= 24) return 21;
    return 18;
}

static void big_emoji_row(const uint32_t *cps, int n) {
    int px = emoji_size_for(n);
    float side = ui_f((float)px * 1.15f);
    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                             .childGap = (uint16_t)ui_f(3),
                             .padding = {0, 0, ui_f(2), ui_f(2)},
                             .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                CLAY_ALIGN_Y_CENTER}}}) {
        for (int i = 0; i < n && g_big_emoji_count < (int)(sizeof g_big_emoji / sizeof g_big_emoji[0]); i++) {
            Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("BigEmoji"),
                                                           (uint32_t)g_big_emoji_count);
            CLAY(id, {.layout = {.sizing = {CLAY_SIZING_FIXED(side),
                                            CLAY_SIZING_FIXED(side)}}}) {
                /* Pixels come from draw_big_emoji(). */
            }
            BigEmoji *b = &g_big_emoji[g_big_emoji_count++];
            b->id = id;
            b->cp = cps[i];
            b->px = px;
        }
    }
}

static void message_row(const Message *m, void *ud) {
    /* The channel id is handed down rather than read here: this callback runs
     * with the state lock held, so asking state_* for it would deadlock. */
    const char *channel = (const char *)ud;
    char timebuf[16];
    fmt_time(m->timestamp, timebuf, sizeof timebuf);
    const char *when = fs("%s", timebuf);
    /* The name on the row follows the same preference as the DM list: display
     * name by default, the @handle when that is what was asked for. */
    const char *author = prefs_person_name(m->author_name, m->author_username);
    const char *init = fs("%c", author[0] ? author[0] : '?');

    char avatar_url[320] = "";
    if (m->author_avatar[0] && m->author_id[0])
        snprintf(avatar_url, sizeof avatar_url, "%s/avatars/%s/%s.png?size=64",
                 DISCORD_CDN_BASE, m->author_id, m->author_avatar);
    bool have_px = img_ready(avatar_url);
    /* Grouped with the row above? Same person, same minute, and neither row is
     * a reply or still sending (both carry their own header line). */
    bool compact = g_prev_groupable && m->author_id[0] &&
                   strcmp(g_prev_author_id, m->author_id) == 0 &&
                   same_minute(g_prev_stamp, m->timestamp) &&
                   !m->has_reply && !m->pending;
    g_prev_groupable = !m->has_reply && !m->pending;
    str_cpy(g_prev_author_id, sizeof g_prev_author_id, m->author_id);
    str_cpy(g_prev_stamp, sizeof g_prev_stamp, m->timestamp);
    Clay_ElementId bubble =
        compact ? Clay_GetElementIdWithIndex(CLAY_STRING("MsgAvatar"), 0)
                : img_slot(avatar_url, IMG_CLIP_MESSAGES, -1.0f);

    Clay_ElementId row_id = Clay_GetElementIdWithIndex(CLAY_STRING("MsgRow"), 0);
    if (g_msg_count < MSG_SLOTS) {
        MsgSlot *slot = &g_msg[g_msg_count];
        slot->id = Clay_GetElementIdWithIndex(CLAY_STRING("MsgRow"),
                                              (uint32_t)g_msg_count);
        row_id = slot->id;
        slot->avatar_id = bubble;
        slot->compact = compact;
        str_cpy(slot->id_str, sizeof slot->id_str, m->id);
        str_cpy(slot->author, sizeof slot->author, author);
        str_cpy(slot->author_id, sizeof slot->author_id, m->author_id);
        str_cpy(slot->avatar, sizeof slot->avatar, m->author_avatar);
        str_cpy(slot->snippet, sizeof slot->snippet, m->content);
        g_msg_count++;
    }

    CLAY(row_id, {.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                             .childGap = (uint16_t)ui_f(12),
                             .padding = {ui_f(16), ui_f(16),
                                         compact ? ui_f(2) : ui_f(8), ui_f(2)},
                             .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_TOP}}}) {
        if (compact) {
            /* The avatar column is kept so the text lines up with the rows
             * above: 40px bubble + the 12px gap. */
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(40)),
                                                CLAY_SIZING_FIXED(ui_f(1))}}}) {
            }
        } else {
            CLAY(bubble, {.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(40)),
                                                CLAY_SIZING_FIXED(ui_f(40))},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}},
                          .backgroundColor = avatar_color(m->author_name),
                          .cornerRadius = CLAY_CORNER_RADIUS(ui_f(20))}) {
                if (!have_px) {
                    CLAY_TEXT(DSTR(init), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_ON_ACCENT)}));
                }
            }
        }
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                 .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                 .childGap = 2}}) {
            if (!compact) {
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                     .childGap = (uint16_t)ui_f(8),
                                     .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                CLAY_TEXT(DSTR(author), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(15),
                     .textColor = m->bot ? slot(T_GREEN) : slot(T_TEXT_BRIGHT)}));
                if (m->pending) {
                    /* Greyed text and a quiet "sending" are the whole signal:
                     * the row is real, the server just has not agreed yet. */
                    CLAY_TEXT(CLAY_STRING("sending..."), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
                } else if (timebuf[0]) {
                    CLAY_TEXT(DSTR(when), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
                }
            }
            }
            if (m->has_reply) {
                /* The answered message as one quiet line: a short rule, the
                 * author, then as much of their text as fits. The full parent
                 * is normally a few rows above anyway. */
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                         .childGap = (uint16_t)ui_f(6),
                                         .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                            CLAY_ALIGN_Y_CENTER}}}) {
                    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(2)),
                                                        CLAY_SIZING_FIXED(ui_f(12))}},
                                  .backgroundColor = slot(T_TEXT_MUTED)}) {
                    }
                    CLAY_TEXT(DSTR(fs("%s", m->reply_author[0] ? m->reply_author
                                                              : "a message")),
                              CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                                .textColor = slot(T_ACCENT_SOFT)}));
                    if (m->reply_content[0]) {
                        CLAY_TEXT(DSTR(fs("%s", m->reply_content)),
                                  CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                                    .textColor = slot(T_TEXT_MUTED),
                                                    .wrapMode = CLAY_TEXT_WRAP_NONE}));
                    }
                }
            }
            /* A message that is only a media URL (Tenor, Giphy, a direct .gif)
             * keeps the URL out of the transcript: the picture below is the
             * message, exactly as Discord shows it. */
            if (m->content[0] &&
                !(message_has_media_embed(m) && text_is_only_urls(m->content))) {
                uint32_t emo[64];
                int en = m->pending ? -1 : emoji_only(m->content, emo, 64);
                /* Without a colour font there is no picture to draw, so the
                 * text path keeps the characters on screen instead of leaving
                 * an empty row. Custom emoji come from the image cache and are
                 * drawn whether or not a font is installed. */
                if (en > 0 && !emoji_available()) {
                    for (int k = 0; k < en; k++)
                        if (!emoji_is_custom(emo[k])) { en = -1; break; }
                }
                if (en > 0) big_emoji_row(emo, en);
                else
                    md_block_ex(m->content, (int)ui_f(15), g_msg_text_width,
                                m->pending);
            }

            if (m->attachment_count > 0 || m->embed_count > 0) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                    CLAY_SIZING_FIT()},
                                         .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                         .childGap = (uint16_t)ui_f(6),
                                         .padding = {0, 0, ui_f(2), 0}}}) {
                    for (int a = 0; a < m->attachment_count; a++) {
                        if (!m->attachments[a].url[0]) continue;
                        attachment_block(&m->attachments[a], g_msg_text_width);
                    }
                    for (int e = 0; e < m->embed_count; e++)
                        embed_block(&m->embeds[e], g_msg_text_width);
                }
            }
            if (m->reaction_count > 0) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                         .childGap = (uint16_t)ui_f(4),
                                         .padding = {0, 0, ui_f(4), 0},
                                         .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                            CLAY_ALIGN_Y_CENTER}}}) {
                    for (int r = 0; r < m->reaction_count; r++) {
                        /* A chip is a button: clicking one of ours takes the
                         * reaction back, clicking somebody else's adds ours.
                         * The slot is recorded now because the action only
                         * carries an index into this frame's table. */
                        int cell = -1;
                        if (g_react_slot_count < ACT_REACTION_MAX) {
                            cell = g_react_slot_count++;
                            memset(&g_react_slot[cell], 0, sizeof g_react_slot[cell]);
                            str_cpy(g_react_slot[cell].channel,
                                    sizeof g_react_slot[cell].channel,
                                    channel ? channel : "");
                            str_cpy(g_react_slot[cell].message,
                                    sizeof g_react_slot[cell].message, m->id);
                            str_cpy(g_react_slot[cell].emoji,
                                    sizeof g_react_slot[cell].emoji,
                                    m->reactions[r].emoji);
                            str_cpy(g_react_slot[cell].emoji_id,
                                    sizeof g_react_slot[cell].emoji_id,
                                    m->reactions[r].emoji_id);
                            g_react_slot[cell].me = m->reactions[r].me;
                        }
                        CLAY(cell >= 0
                                 ? Clay_GetElementIdWithIndex(CLAY_STRING("Reaction"),
                                                              (uint32_t)cell)
                                 : Clay_GetElementIdWithIndex(CLAY_STRING("ReactionX"),
                                                              (uint32_t)r),
                             {.layout = {.sizing = {CLAY_SIZING_FIT(),
                                                    CLAY_SIZING_FIT()},
                                         .padding = {ui_f(7), ui_f(7),
                                                     ui_f(2), ui_f(2)}},
                              .backgroundColor = slot(m->reactions[r].me
                                                          ? T_ACCENT_SOFT
                                                          : T_BG_INPUT),
                              .cornerRadius = CLAY_CORNER_RADIUS(ui_f(10)),
                              .border = {.width = {1, 1, 1, 1},
                                         .color = slot(T_DIVIDER)}}) {
                            if (cell >= 0)
                                Clay_OnHover(on_hover,
                                             (void *)(intptr_t)(ACT_REACTION_BASE + cell));
                            CLAY_TEXT(DSTR(reaction_label(&m->reactions[r])),
                                      CLAY_TEXT_CONFIG(
                                          {.fontSize = (uint16_t)ui_f(13),
                                           .textColor = slot(T_TEXT_NORMAL)}));
                        }
                    }
                }
            }
        }
    }
}

static void loading_note_channel(void) {
    char cid[32] = "";
    state_selected_channel_id(cid, sizeof cid);
    double now = platform_time();
    if (strcmp(cid, g_load_cid) != 0) {
        str_cpy(g_load_cid, sizeof g_load_cid, cid);
        g_load_since = now;
        g_load_active = cid[0] != '\0';
    }
    if (!g_load_active) return;
    if (state_selected_message_count() > 0 || now - g_load_since > LOADING_GIVE_UP)
        g_load_active = false;
}

/* Three dots breathing in turn. The phase comes from the wall clock, so two
 * spinners on screen are in step and a redraw at any rate looks the same. */
static void spinner_dots(int which, float size) {
    g_spinner_visible = true;
    /* g_time, not the wall clock: it is the frame clock the tests drive. */
    float t = (float)g_time;
    Clay_ElementId id = Clay_GetElementIdWithIndex(CLAY_STRING("Spinner"),
                                                   (uint32_t)which);
    CLAY(id, {.layout = {.sizing = {CLAY_SIZING_FIXED(size * 3.0f + ui_f(8)),
                                    CLAY_SIZING_FIXED(size)},
                         .childGap = (uint16_t)ui_f(4),
                         .childAlignment = {CLAY_ALIGN_X_LEFT,
                                            CLAY_ALIGN_Y_CENTER}}}) {
        for (int i = 0; i < 3; i++) {
            float phase = t * 5.0f - (float)i * 0.6f;
            float a = 0.2f + 0.8f * (0.5f + 0.5f * sinf(phase));
            Color dotc = color(T_TEXT_MUTED);
            Clay_Color dot = {dotc.r, dotc.g, dotc.b, (float)(255.0f * a)};
            CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("SpinnerDot"),
                                            (uint32_t)(which * 8 + i)),
                 {.layout = {.sizing = {CLAY_SIZING_FIXED(size),
                                        CLAY_SIZING_FIXED(size)}},
                  .backgroundColor = dot,
                  .cornerRadius = CLAY_CORNER_RADIUS(size * 0.5f)}) {
            }
        }
    }
}

static unsigned g_stat_hovers, g_stat_clicks, g_stat_chars, g_stat_keys;

static void build_chat(void) {
    char cname[USERNAME_MAX] = "";
    char ctopic[1024] = "";
    state_selected_channel_info(cname, sizeof cname, ctopic, sizeof ctopic);
    int ctype = state_selected_channel_type();
    if (ctype == 1 || ctype == 3) {
        char handle[USERNAME_MAX] = "";
        state_selected_channel_username(handle, sizeof handle);
        str_cpy(cname, sizeof cname, prefs_person_name(cname, handle));
    }
    const char *sigil = (ctype == 1 || ctype == 3) ? "@" : "#";
    const char *cname_p = fs("%s", cname[0] ? cname : "No channel");
    const char *ctopic_p = fs("%s", ctopic);

    CLAY(CLAY_ID("Chat"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM},
        .backgroundColor = slot(T_BG_CHAT)}) {
        /* Header */
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(48)},
                                 .padding = {ui_f(16), ui_f(16), 0, 0},
                                 .childGap = (uint16_t)ui_f(8),
                                 .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                      .border = {.width = {0, 0, 1, 0}, .color = slot(T_DIVIDER)}}) {
            CLAY_TEXT(DSTR(sigil), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(18), .textColor = slot(T_TEXT_MUTED)}));
            CLAY_TEXT(DSTR(cname_p), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_TEXT_BRIGHT)}));
            if (ctopic[0]) {
                CLAY_TEXT(DSTR(ctopic_p), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(13), .textColor = slot(T_TEXT_MUTED)}));
            }
        }

        /* Messages */
        CLAY(CLAY_ID("Messages"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       /* Bottom padding is what keeps the newest message off
                        * the composer when the list is scrolled to the end. */
                       .padding = {0, 0, ui_f(8), ui_f(22)}},
            .clip = {.vertical = true, .childOffset = Clay_GetScrollOffset()}}) {
            loading_note_channel();
            if (state_selected_message_count() == 0 && g_load_active) {
                /* Nothing yet, but something is on its way: say so, moving. */
                CLAY(CLAY_ID("LoadingRow"), {
                    .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                               .padding = {ui_f(16), ui_f(16), ui_f(8), ui_f(8)},
                               .childGap = (uint16_t)ui_f(10),
                               .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                  CLAY_ALIGN_Y_CENTER}}}) {
                    spinner_dots(0, ui_f(6));
                    CLAY_TEXT(CLAY_STRING("Loading messages..."), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(14),
                         .textColor = slot(T_TEXT_MUTED)}));
                }
            } else if (state_selected_message_count() == 0) {
                /* Say where you are, not just that the box is empty: a DM with
                 * no history looks like a broken pane otherwise. */
                const char *empty = state_selected_is_dm()
                    ? fs("This is the beginning of your direct messages with %s.",
                         cname[0] ? cname : "them")
                    : "No messages in this channel yet";
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                         .padding = {ui_f(16), ui_f(16), ui_f(8), ui_f(8)}}}) {
                    CLAY_TEXT(DSTR(empty),
                              CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(14),
                                                .textColor = slot(T_TEXT_MUTED)}));
                }
            }
            group_reset();
            g_react_slot_count = 0;
            char row_channel[32] = "";
            state_selected_channel_id(row_channel, sizeof row_channel);
            state_for_each_message(message_row, row_channel);
        }

        /* Files waiting to be sent, one chip each with its own remove box. */
        if (g_attach_count > 0) {
            CLAY(CLAY_ID("AttachStrip"), {
                .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(30))},
                           .padding = {ui_f(16), ui_f(12), 0, 0},
                           .childGap = (uint16_t)ui_f(6),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                .backgroundColor = slot(T_BG_INPUT)}) {
                for (int i = 0; i < g_attach_count; i++) {
                    bool picture = attach_is_image(i);
                    /* The thumbnail element has to exist in the layout for the
                     * image pass to find a box for it, so it is reserved here
                     * even though the pixels are blitted later. */
                    Clay_ElementId thumb = picture
                        ? img_slot_file(g_attach[i], IMG_CLIP_NONE, ui_f(4))
                        : (Clay_ElementId){0};
                    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("AttachChip"),
                                                    (uint32_t)i), {
                        .layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()},
                                   .padding = picture ? (Clay_Padding){ui_f(3), ui_f(6), 0, 0}
                                                      : (Clay_Padding){ui_f(8), ui_f(6),
                                                                       ui_f(2), ui_f(2)},
                                   .childGap = (uint16_t)ui_f(6),
                                   .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                      CLAY_ALIGN_Y_CENTER}},
                        .backgroundColor = slot(T_BG_CHAT),
                        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(9)),
                        .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
                        /* A picture gets a thumbnail, and clicking it opens
                         * the full-size preview - the same gesture as clicking
                         * an image in the channel. Anything else stays a named
                         * chip. */
                        if (picture) {
                            /* Clicking anywhere on the chip shows the picture. */
                            Clay_OnHover(on_hover,
                                         (void *)(intptr_t)(ACT_ATTACH_PREVIEW + i));
                            CLAY(thumb, {.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(24)),
                                                               CLAY_SIZING_FIXED(ui_f(24))}},
                                         .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4))}) {
                                /* Pixels come from draw_images(). */
                            }
                        }
                        /* A long file name is shortened rather than widening
                         * the strip, and the extension gets its own badge so
                         * the two halves stay readable. */
                        char base_name[64], ext[16];
                        split_name(attach_base_name(i), base_name, sizeof base_name,
                                   ext, sizeof ext);
                        CLAY_TEXT(DSTR(fs("%s", base_name[0] ? base_name
                                                             : attach_base_name(i))),
                                  CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                                    .textColor = slot(T_TEXT_NORMAL)}));
                        ext_badge(ext);
                        CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("AttachRemove"),
                                                        (uint32_t)i), {
                            .layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()},
                                       .padding = {ui_f(4), ui_f(4), 0, 0}},
                            .backgroundColor = slot(T_BG_INPUT),
                            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(7))}) {
                            CLAY_TEXT(CLAY_STRING("x"), CLAY_TEXT_CONFIG(
                                {.fontSize = (uint16_t)ui_f(11),
                                 .textColor = slot(T_TEXT_BRIGHT)}));
                        }
                    }
                }
            }
        }

        /* "Replying to ..." sits directly above the input, the way Discord
         * shows it, and has its own dismiss button. */
        if (g_reply_to[0]) {
            CLAY(CLAY_ID("ReplyStrip"), {
                .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(26))},
                           .padding = {ui_f(16), ui_f(12), 0, 0},
                           .childGap = (uint16_t)ui_f(8),
                           .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                .backgroundColor = slot(T_BG_INPUT)}) {
                CLAY_TEXT(DSTR(fs("Replying to %s",
                                  g_reply_author[0] ? g_reply_author : "a message")),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                            .textColor = slot(T_TEXT_MUTED)}));
                CLAY(CLAY_ID("ReplyCancel"), {
                    .layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_FIT()},
                               .padding = {ui_f(6), ui_f(6), ui_f(1), ui_f(1)}},
                    .backgroundColor = slot(T_BG_CHAT),
                    .cornerRadius = CLAY_CORNER_RADIUS(ui_f(9))}) {
                    CLAY_TEXT(CLAY_STRING("x"),
                              CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                                .textColor = slot(T_TEXT_BRIGHT)}));
                }
            }
        }

        /* Composer row: the input box takes the width, the paperclip button
         * sits to its right. The button is a plain "+" tile rather than a
         * glyph, because a paperclip needs an emoji font that may not be
         * installed and a missing glyph would leave an empty box. */
        /* Height is FIT, not fixed: the row is its padding (8 + 8) plus the
         * box (48). A fixed row shorter than that drew the box past the bottom
         * edge of the window, which clipped its lower half. */
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT(0)},
                                 .padding = {ui_f(12), ui_f(12), ui_f(8), ui_f(8)},
                                 .childGap = (uint16_t)ui_f(6),
                                 .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                    CLAY_ALIGN_Y_CENTER}}}) {
        /* The box is filled with a colour of its own, so it is visible even
         * when the channel above it is empty - that is where typing happens,
         * and it has to look like it. The text, the placeholder and the caret
         * are drawn in draw_fields(), on top of this box. */
        CLAY(CLAY_ID("composer_field"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(48))},
                       .padding = {ui_f(12), ui_f(12), ui_f(8), ui_f(8)},
                       .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
            .backgroundColor = slot(T_BG_COMPOSER),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(8))}) {
        }
        CLAY(CLAY_ID("AttachButton"), {
            .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(30)),
                                  CLAY_SIZING_FIXED(ui_f(30))},
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
            .backgroundColor = slot(T_BG_COMPOSER),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(8))}) {
            CLAY_TEXT(CLAY_STRING("+"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(18), .textColor = slot(T_TEXT_MUTED)}));
        }
        }
    }
}

/* ---- settings sheet ------------------------------------------------------ */

/* A two-choice row for the names preference: the value is the bool the
 * preference holds, so the sheet cannot drift from the file on disk. */
static void name_option(const char *label, const char *hint, bool value,
                        int action) {
    bool active = prefs_display_names() == value;
    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(36))},
                             .padding = {ui_f(12), ui_f(12), 0, 0},
                             .childGap = (uint16_t)ui_f(8),
                             .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                  .backgroundColor = active ? slot(T_BG_ACTIVE) : slot(T_BG_HOVER),
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6)),
                  .border = active ? (Clay_BorderElementConfig){
                                .width = {2, 2, 2, 2}, .color = slot(T_ACCENT)}
                            : (Clay_BorderElementConfig){0}}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)action);
        /* The check rides on the label rather than sitting in a third child:
         * with a long hint after it, a separate element can be pushed past the
         * row's edge and clipped, which made the selected row look unselected. */
        const char *title = active ? fs("%s \xE2\x9C\x93", label) : label;
        CLAY_TEXT(DSTR(title), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(14),
             .textColor = active ? slot(T_TEXT_BRIGHT) : slot(T_TEXT_NORMAL)}));
        CLAY_TEXT(DSTR(hint), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
    }
}

/* The same two-choice row for the renderer. It is saved immediately, like the
 * names, but it is read when the window is made - so the note says so. */
static void renderer_option(const char *label, const char *hint, bool value,
                            int action) {
    bool active = prefs_renderer_gpu() == value;
    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(36))},
                             .padding = {ui_f(12), ui_f(12), 0, 0},
                             .childGap = (uint16_t)ui_f(8),
                             .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                  .backgroundColor = active ? slot(T_BG_ACTIVE) : slot(T_BG_HOVER),
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6)),
                  .border = active ? (Clay_BorderElementConfig){
                                .width = {2, 2, 2, 2}, .color = slot(T_ACCENT)}
                            : (Clay_BorderElementConfig){0}}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)action);
        const char *title = active ? fs("%s \xE2\x9C\x93", label) : label;
        CLAY_TEXT(DSTR(title), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(14),
             .textColor = active ? slot(T_TEXT_BRIGHT) : slot(T_TEXT_NORMAL)}));
        CLAY_TEXT(DSTR(hint), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
    }
}

/* One row of the appearance picker. Active row: accent border + a checkmark. */
static void theme_option(const char *label, const char *mode, int action) {
    bool active = strcasecmp(theme_mode(), mode) == 0;
    CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(36))},
                             .padding = {ui_f(12), ui_f(12), 0, 0},
                             .childGap = (uint16_t)ui_f(8),
                             .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
                  .backgroundColor = active ? slot(T_BG_ACTIVE) : slot(T_BG_HOVER),
                  .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6)),
                  .border = active ? (Clay_BorderElementConfig){
                                .width = {2, 2, 2, 2}, .color = slot(T_ACCENT)}
                            : (Clay_BorderElementConfig){0}}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)action);
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(14),
             .textColor = active ? slot(T_TEXT_BRIGHT) : slot(T_TEXT_NORMAL)}));
        if (active) {
            CLAY_TEXT(CLAY_STRING("\xE2\x9C\x93"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(14), .textColor = slot(T_ACCENT)}));
        }
    }
}

/* ---- emoji picker --------------------------------------------------------
 * The + button opens the whole keyboard, not a fixed palette: the custom emoji
 * of the server come first - that is the part a fixed list could never have -
 * and behind them is every emoji the colour font can actually draw, which is
 * about 1400 of them on a normal Noto build. The grid scrolls, because a list
 * that long is a list you scroll.
 *
 * A cell is a text element holding one code point: custom emoji are inserted
 * as <:name:id> into the message, but drawn here as the private-use code point
 * emoji_rewrite() gives them, which the text pipeline already knows how to
 * paint as a picture.
 */

/* Clay keeps the pointer it is handed until the frame is drawn, so every cell
 * owns its own small string - a rotating buffer would have the whole grid
 * showing the last few emoji written. */
static char g_cell_text[EMOJI_CELL_TOTAL][8];

static char *u8(uint32_t cp) {
    static char scratch[8];
    char *out = scratch;
    int n = 0;
    if (cp < 0x80) {
        out[n++] = (char)cp;
    } else if (cp < 0x800) {
        out[n++] = (char)(0xC0 | (cp >> 6));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[n++] = (char)(0xE0 | (cp >> 12));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[n++] = (char)(0xF0 | (cp >> 18));
        out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    }
    out[n] = '\0';
    return out;
}

/* Every emoji this machine can draw, in keyboard order. Built once, lazily:
 * it depends on which colour font was found, which is known by the time the
 * first frame is built. */
static uint32_t g_emoji_all[EMOJI_ALL_MAX];
static int g_emoji_all_count;
static bool g_emoji_all_built;

static void emoji_all_build(void) {
    if (g_emoji_all_built) return;
    g_emoji_all_built = true;
    g_emoji_all_count = emoji_unicode_list(g_emoji_all, EMOJI_ALL_MAX);
    if (g_emoji_all_count > 0) return;

    /* No colour font: fall back to the fixed palette, decoded once, so the
     * picker still offers something rather than an empty box. */
    for (int i = 0; i < EMOJI_PICKER_COUNT && i < EMOJI_ALL_MAX; i++) {
        const unsigned char *s = (const unsigned char *)EMOJI_PICKER[i];
        uint32_t cp = 0;
        if (s[0] < 0x80) cp = s[0];
        else if ((s[0] & 0xE0) == 0xC0) cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
        else if ((s[0] & 0xF0) == 0xE0)
            cp = ((uint32_t)(s[0] & 0x0F) << 12) |
                 ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        else
            cp = ((uint32_t)(s[0] & 0x07) << 18) |
                 ((uint32_t)(s[1] & 0x3F) << 12) |
                 ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        g_emoji_all[g_emoji_all_count++] = cp;
    }
}

/* The custom emoji of the open guild, ready to draw: the token that goes into
 * the message and the code point that draws it. Rebuilt whenever the list the
 * network thread delivered changes. */
typedef struct {
    char token[96];
    uint32_t cp;
} PickerCustom;

static PickerCustom g_pick_custom[GUILD_EMOJI_MAX];
static int g_pick_custom_count;
static unsigned long g_pick_custom_version = (unsigned long)-1;

static void picker_custom_sync(void) {
    unsigned long v = state_version();
    if (v == g_pick_custom_version) return;
    g_pick_custom_version = v;
    g_pick_custom_count = 0;

    int n = state_guild_emoji_count();
    for (int i = 0; i < n && g_pick_custom_count < GUILD_EMOJI_MAX; i++) {
        const GuildEmoji *e = state_guild_emoji(i);
        if (!e) continue;
        char token[96], rewritten[96];
        snprintf(token, sizeof token, "<%s:%s:%s>", e->animated ? "a" : "",
                 e->name, e->id);
        if (!emoji_rewrite(token, rewritten, (int)sizeof rewritten)) continue;
        /* The rewritten form is exactly one private-use code point. */
        uint32_t cp = 0;
        const unsigned char *s = (const unsigned char *)rewritten;
        if ((s[0] & 0xF0) == 0xE0)
            cp = ((uint32_t)(s[0] & 0x0F) << 12) |
                 ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        if (!emoji_is_custom(cp)) continue;
        PickerCustom *p = &g_pick_custom[g_pick_custom_count++];
        str_cpy(p->token, sizeof p->token, token);
        p->cp = cp;
    }
}

/* UTF-8 of `cp`, written into the cell's own buffer (see u8()). */
static const char *u8_cell(int idx, uint32_t cp) {
    if (idx < 0 || idx >= EMOJI_CELL_TOTAL) return u8(cp);
    char *out = g_cell_text[idx];
    int n = 0;
    if (cp < 0x80) {
        out[n++] = (char)cp;
    } else if (cp < 0x800) {
        out[n++] = (char)(0xC0 | (cp >> 6));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[n++] = (char)(0xE0 | (cp >> 12));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[n++] = (char)(0xF0 | (cp >> 18));
        out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    }
    out[n] = '\0';
    return out;
}

/* What clicking cell `idx` puts in the message: the token for a custom emoji,
 * the character itself for a Unicode one. Used by the click handler and by
 * --self-test, so the two cannot disagree. */
static const char *picker_insert_text(int idx) {
    static char buf[96];
    picker_custom_sync();
    if (idx >= 0 && idx < g_pick_custom_count)
        return g_pick_custom[idx].token;
    int k = idx - g_pick_custom_count;
    if (k < 0 || k >= g_emoji_all_count) return "";
    uint32_t cp = g_emoji_all[k];
    int n = 0;
    if (cp < 0x80) {
        buf[n++] = (char)cp;
    } else if (cp < 0x800) {
        buf[n++] = (char)(0xC0 | (cp >> 6));
        buf[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        buf[n++] = (char)(0xE0 | (cp >> 12));
        buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        buf[n++] = (char)(0xF0 | (cp >> 18));
        buf[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[n++] = (char)(0x80 | (cp & 0x3F));
    }
    buf[n] = '\0';
    return buf;
}

/* One key in the grid: a hit box that records the chosen index. */
static void emoji_cell(int idx, uint32_t cp, bool custom) {
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("EmojiCell"), (uint32_t)idx), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(34)),
                              CLAY_SIZING_FIXED(ui_f(34))},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = custom ? slot(T_ACCENT_SOFT) : (Clay_Color){0, 0, 0, 0},
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)(ACT_EMOJI_INSERT + idx));
        CLAY_TEXT(DSTR(u8_cell(idx, cp)), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(20),
             .textColor = slot(T_TEXT_BRIGHT)}));
    }
}

/* One drawer label in the picker's header. The active one is a filled chip so
 * it is obvious which drawer a click will fill the box from. */
static void picker_tab(const char *label, int action, int index) {
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("PickTab"), (uint32_t)action), {
        .layout = {.sizing = {CLAY_SIZING_FIT(), CLAY_SIZING_GROW(0)},
                   .padding = {ui_f(8), ui_f(8), 0, 0},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = g_pick_tab == index ? slot(T_ACCENT_SOFT)
                                              : (Clay_Color){0, 0, 0, 0},
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(5))}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)action);
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(11),
             .textColor = g_pick_tab == index ? slot(T_TEXT_BRIGHT)
                                              : slot(T_TEXT_MUTED)}));
    }
}

/* A saved GIF in the drawer: the picture itself, downloaded through the same
 * image cache the transcript uses, and a click puts its URL in the box. */
static void gif_cell(int idx, float cell) {
    const char *url = prefs_gif(idx);
    if (!url[0]) return;
    Clay_ElementId img = img_slot(url, IMG_CLIP_NONE, ui_f(4));
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("GifCell"), (uint32_t)idx), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(cell), CLAY_SIZING_FIXED(cell)}},
        .backgroundColor = slot(T_BG_INPUT),
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4))}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)(ACT_GIF_INSERT + idx));
        CLAY(img, {.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)}},
                   .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4))}) {
        }
    }
}

/* The + button opens this above the composer: the keyboard, and the file
 * picker that used to live on the button itself. Floating with
 * CLAY_ATTACH_TO_ELEMENT_WITH_ID puts it directly over the button and the
 * pointer is captured, so a click can never leak through to a message. */
static void build_emoji_picker(void) {
    if (!g_emoji_open) return;
    emoji_all_build();
    picker_custom_sync();

    float cell = ui_f(34);
    float gap = ui_f(4);
    float pad = ui_f(10);
    float width = pad * 2.0f + cell * 8.0f + gap * 7.0f;

    int count = g_pick_tab == 1 ? g_pick_custom_count
              : g_pick_tab == 2 ? prefs_gif_count()
                                : g_emoji_all_count;
    int rows = (count + 7) / 8;
    if (rows < 3) rows = 3;       /* a short drawer still reads as a drawer */
    if (rows > 9) rows = 9;       /* about 350 px: a keyboard, not a web page */
    float grid_h = (float)rows * (cell + gap) - gap;

    static bool tracked;
    if (!tracked) {
        if (scroll_track(CLAY_ID("EmojiScroll"))) tracked = true;
    }

    CLAY(CLAY_ID("EmojiPicker"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(width), CLAY_SIZING_FIT(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM,
                   .padding = CLAY_PADDING_ALL((uint16_t)pad),
                   .childGap = (uint16_t)ui_f(6)},
        .floating = {.attachTo = CLAY_ATTACH_TO_ELEMENT_WITH_ID,
                     .parentId = CLAY_ID("AttachButton").id,
                     .zIndex = 24,
                     .attachPoints = {CLAY_ATTACH_POINT_RIGHT_BOTTOM,
                                      CLAY_ATTACH_POINT_RIGHT_TOP},
                     .offset = {0, -ui_f(8) - (1.0f - pop_t(POP_PICKER)) * ui_f(12)}},
        .backgroundColor = fade(slot(T_BG_SIDEBAR), pop_t(POP_PICKER)),
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(10)),
        .border = {.width = {1, 1, 1, 1},
                   .color = fade(slot(T_DIVIDER), pop_t(POP_PICKER))}}) {
        /* Three drawers: the emoji keyboard, this server's own emoji, and the
         * GIFs somebody saved. `native` in Discord's sense: the custom ones are
         * the guild's, inserted as <:name:id> rather than as a picture. */
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                            CLAY_SIZING_FIXED(ui_f(22))},
                                 .childGap = (uint16_t)ui_f(4),
                                 .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                    CLAY_ALIGN_Y_CENTER}}}) {
            picker_tab("Emoji", ACT_PICK_TAB_EMOJI, 0);
            picker_tab(g_pick_custom_count > 0 ? fs("Custom (%d)", g_pick_custom_count)
                                              : "Custom",
                       ACT_PICK_TAB_CUSTOM, 1);
            picker_tab("GIFs", ACT_PICK_TAB_GIF, 2);
        }

        CLAY(CLAY_ID("EmojiScroll"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0),
                                  CLAY_SIZING_FIXED(grid_h)},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .childGap = (uint16_t)gap},
            .clip = {.vertical = true, .childOffset = Clay_GetScrollOffset()}}) {
            for (int row = 0; row * 8 < count; row++) {
                CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_FIT(0),
                                                    CLAY_SIZING_FIXED(cell)},
                                         .layoutDirection = CLAY_LEFT_TO_RIGHT,
                                         .childGap = (uint16_t)gap}}) {
                    for (int col = 0; col < 8; col++) {
                        int idx = row * 8 + col;
                        if (idx >= count) break;
                        if (g_pick_tab == 1) emoji_cell(idx, g_pick_custom[idx].cp, true);
                        else if (g_pick_tab == 2) gif_cell(idx, cell);
                        else emoji_cell(idx, g_emoji_all[idx], false);
                    }
                }
            }
        }

        if (g_pick_tab == 2 && prefs_gif_count() == 0) {
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                CLAY_SIZING_FIXED(ui_f(32))},
                                     .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                CLAY_TEXT(CLAY_STRING("Right click a GIF or picture and pick "
                                      "\"Save to GIF Favourites\"."),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(11),
                                            .textColor = slot(T_TEXT_MUTED),
                                            .wrapMode = CLAY_TEXT_WRAP_WORDS}));
            }
        }

        /* The file picker lives here now, under the keyboard: one button, two
         * kinds of thing to add to a message. */
        CLAY(CLAY_ID("EmojiAttach"), {
            .layout = {.sizing = {CLAY_SIZING_GROW(0),
                                  CLAY_SIZING_FIXED(ui_f(32))},
                       .padding = {ui_f(8), ui_f(8), 0, 0},
                       .childGap = (uint16_t)ui_f(7),
                       .childAlignment = {CLAY_ALIGN_X_LEFT,
                                          CLAY_ALIGN_Y_CENTER}},
            .backgroundColor = slot(T_BG_HOVER),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
            Clay_OnHover(on_hover, (void *)(intptr_t)ACT_EMOJI_ATTACH);
            CLAY_TEXT(CLAY_STRING("\xF0\x9F\x93\x8E"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(15),
                 .textColor = slot(T_TEXT_NORMAL)}));
            CLAY_TEXT(CLAY_STRING("Attach a file"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(13),
                 .textColor = slot(T_TEXT_NORMAL)}));
        }
    }
}

/* Full-size view of a picture. The scrim is a floating root, so it swallows
 * clicks meant for the panes; handle_click() decides whether a press landed on
 * the picture (keep it open) or outside it (close it). The overlay is built
 * even before the download finishes, so the first frame already blocks input
 * and shows "Loading picture..." instead of letting the click fall through. */
static void build_preview(void) {
    bool remote = g_preview_url[0] != '\0';
    if (!remote && !g_preview[0]) {
        g_preview_has_pic = false;
        g_preview_loading = false;
        return;
    }

    int iw = 0, ih = 0;
    /* The preview is the one place that wants the whole picture: the inline
     * copy in the transcript is deliberately small. */
    ImageId id = remote ? image_request_full(g_preview_url)
                        : image_load_file_full(g_preview);
    int frame = id > 0 ? image_frame_at(id, platform_time() * 1000.0) : 0;
    const unsigned char *px = id > 0 ? image_frame_pixels(id, frame, &iw, &ih)
                                     : NULL;
    g_preview_loading = (px == NULL);

    float dw, dh;
    if (px && iw > 0 && ih > 0) {
        float avail_w = (float)g_pl->width * 0.82f;
        float avail_h = (float)g_pl->height * 0.78f;
        float scale = avail_w / (float)iw;
        if (avail_h / (float)ih < scale) scale = avail_h / (float)ih;
        if (scale > 2.0f) scale = 2.0f;   /* a 24 px icon should not fill the screen */
        /* Whole pixels: the scaled copy is cached at this size, and a fractional
         * box would miss that cache on every frame. */
        dw = floorf((float)iw * scale + 0.5f);
        dh = floorf((float)ih * scale + 0.5f);
    } else {
        /* No dimensions yet: a neutral portrait-ish box, so the scrim has a
         * visible centre and the user knows the click was received. */
        dw = (float)g_pl->width * 0.46f;
        dh = (float)g_pl->height * 0.50f;
        if (dw < ui_f(260)) dw = ui_f(260);
        if (dh < ui_f(170)) dh = ui_f(170);
        if (dw > (float)g_pl->width * 0.82f) dw = (float)g_pl->width * 0.82f;
        if (dh > (float)g_pl->height * 0.78f) dh = (float)g_pl->height * 0.78f;
    }

    Clay_ElementId pic = {0};
    bool have_pic = px != NULL;
    if (have_pic) {
        pic = remote
            ? img_slot_link(g_preview_url, IMG_CLIP_NONE, ui_f(6), true, "")
            : img_slot_file_link(g_preview, IMG_CLIP_NONE, ui_f(6), true, "");
    }
    g_preview_pic = pic;
    g_preview_has_pic = have_pic;
    /* The preview's own picture is the one thing that must be painted *over*
     * the dimming scrim; everything else stays under it. */
    if (have_pic && g_img_count > 0) {
        int last = g_img_count - 1;
        if (g_img[last].id.id == pic.id && g_img[last].id.offset == pic.offset)
            g_img[last].top = true;
        else
            for (int i = g_img_count - 1; i >= 0; i--)
                if (g_img[i].id.id == pic.id && g_img[i].id.offset == pic.offset) {
                    g_img[i].top = true;
                    break;
                }
    }

    CLAY(CLAY_ID("PreviewOverlay"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM,
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER},
                   .childGap = (uint16_t)ui_f(10)},
        .floating = {.attachTo = CLAY_ATTACH_TO_ROOT, .offset = {0, 0}, .zIndex = 45},
        .backgroundColor = {0, 0, 0, PREVIEW_SCRIM_ALPHA * pop_t(POP_PREVIEW)}}) {
        if (have_pic) {
            CLAY(pic, {.layout = {.sizing = {CLAY_SIZING_FIXED(dw),
                                             CLAY_SIZING_FIXED(dh)}},
                       .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
                /* Pixels come from draw_images(). */
            }
        } else {
            CLAY(CLAY_ID("PreviewLoading"), {
                .layout = {.sizing = {CLAY_SIZING_FIXED(dw), CLAY_SIZING_FIXED(dh)},
                           .layoutDirection = CLAY_TOP_TO_BOTTOM,
                           .childGap = (uint16_t)ui_f(10),
                           .childAlignment = {CLAY_ALIGN_X_CENTER,
                                              CLAY_ALIGN_Y_CENTER}},
                .backgroundColor = slot(T_BG_MODAL),
                .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
                spinner_dots(1, ui_f(7));
                CLAY_TEXT(CLAY_STRING("Loading picture..."), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(14),
                     .textColor = slot(T_TEXT_MUTED)}));
            }
        }
        if (have_pic) {
            CLAY_TEXT(DSTR(fs("%dx%d - click outside or press Esc to close",
                              iw, ih)),
                      CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                        .textColor = {230, 230, 235, 220}}));
        } else {
            CLAY_TEXT(CLAY_STRING("click outside or press Esc to close"),
                      CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                        .textColor = {230, 230, 235, 220}}));
        }
    }
}

/* "Drop a file here": a dashed frame over the message list while a drag is
 * hovering. We cannot see the picture before the drop - XDND only offers the
 * data on release - so this is the preview the drag can honestly give. */
static void build_drop_hint(void) {
    if (!g_drop_hint) return;
    CLAY(CLAY_ID("DropHint"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
        .floating = {.attachTo = CLAY_ATTACH_TO_ROOT, .offset = {0, 0}, .zIndex = 25},
        .backgroundColor = {0, 0, 0, 0},
        .border = {.width = {2, 2, 2, 2}, .color = slot(T_ACCENT)}}) {
        CLAY(CLAY_ID("DropHintLabel"), {
            .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(300)), CLAY_SIZING_FIXED(ui_f(44))},
                       .padding = CLAY_PADDING_ALL((uint16_t)ui_f(12)),
                       .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
            .backgroundColor = slot(T_BG_SIDEBAR),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(8))}) {
            CLAY_TEXT(CLAY_STRING("Drop to attach - pictures preview on click"),
                      CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(13),
                                        .textColor = slot(T_TEXT_BRIGHT)}));
        }
    }
}

/* ---- message context menu ------------------------------------------------ */

/* One row of the context menu. `danger` is the red Delete row. */
static void ctx_item(const char *label, int action, bool danger) {
    /* A stable id per action: the self-test clicks these rows by name, and a
     * future keyboard path can focus them the same way. */
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("CtxItem"), (uint32_t)action), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(30))},
                   .padding = {ui_f(10), ui_f(10), 0, 0},
                   .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = Clay_Hovered() ? slot(T_BG_ACTIVE) : (Clay_Color){0, 0, 0, 0},
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(4))}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)action);
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(13),
             .textColor = danger ? slot(T_RED) : slot(T_TEXT_NORMAL)}));
    }
}

/* One of the quick reactions: the same palette the composer's picker uses. */
static void ctx_emoji_cell(int idx) {
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("CtxEmoji"), (uint32_t)idx), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(30)),
                              CLAY_SIZING_FIXED(ui_f(30))},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = Clay_Hovered() ? slot(T_BG_ACTIVE) : slot(T_BG_HOVER),
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)(ACT_CTX_EMOJI_BASE + idx));
        CLAY_TEXT(DSTR(EMOJI_PICKER[idx]), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(18), .textColor = slot(T_TEXT_BRIGHT)}));
    }
}

/* Right click on a message. Delete is only offered for our own messages: the
 * client does not know whether the account may moderate the channel, and a menu
 * entry that is refused more often than not is worse than no entry. */
/* Every row in the menu is 30 tall, the author line 22, the emoji row 34, and
 * the panel has 6 of padding and 2 between children. */
static float ctx_menu_height(void) {
    /* The picture menu grew a fourth row when "Save to GIF Favourites" arrived;
     * counting three here is what pushed it off the bottom of the window. */
    int rows = g_ctx_image ? 4 : (g_ctx_reactions ? 1 : 4 + (g_ctx_mine ? 1 : 0));
    int children = g_ctx_reactions ? 3 : rows + 1;
    float h = ui_f(12) + ui_f(22) + (float)rows * ui_f(30) +
              (float)(children - 1) * ui_f(2);
    if (g_ctx_reactions) h += ui_f(34);
    return h;
}

static void build_ctx_menu(void) {
    if (!g_ctx_open || !g_app.logged_in) return;

    /* The reaction row is eight 30px cells inside the same padding, so the
     * panel has to be wider while it is open or the last cells spill out. */
    float width = ui_f(g_ctx_reactions ? 272 : 216);
    /* The height is counted from the rows that are about to be declared rather
     * than measured from the last frame: measuring meant the clamp near the
     * bottom edge used the *previous* menu's height, so a taller menu opened
     * with its last rows below the window. */
    float height = ctx_menu_height();
    float x = g_ctx_x, y = g_ctx_y;
    if (x + width > (float)g_pl->width - ui_f(8))
        x = (float)g_pl->width - width - ui_f(8);
    if (y + height > (float)g_pl->height - ui_f(8))
        y = (float)g_pl->height - height - ui_f(8);
    if (x < ui_f(4)) x = ui_f(4);
    if (y < ui_f(4)) y = ui_f(4);

    CLAY(CLAY_ID("CtxMenu"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(width), CLAY_SIZING_FIT(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM,
                   .padding = CLAY_PADDING_ALL((uint16_t)ui_f(6)),
                   .childGap = (uint16_t)ui_f(2)},
        .floating = {.attachTo = CLAY_ATTACH_TO_ROOT,
                     .offset = {x, y + (1.0f - pop_t(POP_MENU)) * ui_f(6)},
                     .zIndex = 30},
        .backgroundColor = fade(slot(T_BG_SIDEBAR), pop_t(POP_MENU)),
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(8)),
        .border = {.width = {1, 1, 1, 1},
                   .color = fade(slot(T_DIVIDER), pop_t(POP_MENU))}}) {
        /* Whose message this is, so a right click in a busy channel is never
         * ambiguous about which row the menu belongs to. */
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                            CLAY_SIZING_FIXED(ui_f(22))},
                                 .padding = {ui_f(10), ui_f(10), 0, 0},
                                 .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                    CLAY_ALIGN_Y_CENTER}}}) {
            CLAY_TEXT(DSTR(fs("%s", g_ctx_image
                                       ? url_basename(g_ctx_img_path[0]
                                                          ? g_ctx_img_path
                                                          : g_ctx_img_url)
                                       : (g_ctx_author[0] ? g_ctx_author : "message"))),
                      CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(11),
                                        .textColor = slot(T_TEXT_MUTED)}));
        }

        if (g_ctx_image) {
            ctx_item("Open Full Size", ACT_IMG_OPEN, false);
            ctx_item("Copy Image Link", ACT_IMG_LINK, false);
            ctx_item("Copy Image", ACT_IMG_COPY, false);
            if (prefs_gif_contains(g_ctx_img_url))
                ctx_item("Saved to GIF Favourites", ACT_IMG_FAVORITE, false);
            else
                ctx_item("Save to GIF Favourites", ACT_IMG_FAVORITE, false);
        } else if (g_ctx_reactions) {
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                CLAY_SIZING_FIXED(ui_f(34))},
                                     .childGap = (uint16_t)ui_f(2),
                                     .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                        CLAY_ALIGN_Y_CENTER}}}) {
                for (int i = 0; i < ACT_CTX_COUNT && i < EMOJI_PICKER_COUNT; i++)
                    ctx_emoji_cell(i);
            }
            ctx_item("Back", ACT_CTX_REACT, false);
        } else {
            ctx_item("Reply", ACT_CTX_REPLY, false);
            ctx_item("Add Reaction", ACT_CTX_REACT, false);
            ctx_item("Copy Text", ACT_CTX_COPY, false);
            ctx_item("Copy Message Link", ACT_CTX_LINK, false);
            if (g_ctx_mine) ctx_item("Delete Message", ACT_CTX_DELETE, true);
        }
    }
}

/* The composer's menu: right click in the message box. It exists mostly for
 * Paste - a shortcut that depends on an input method and a clipboard owner both
 * behaving is not something to make people guess about. */
static void build_composer_menu(void) {
    if (!g_comp_menu_open) return;
    float width = ui_f(178);
    float rows = 5.0f;
    float height = ui_f(12) + rows * ui_f(30);
    float x = g_comp_menu_x, y = g_comp_menu_y - height - ui_f(6);
    if (y < ui_f(4)) y = g_comp_menu_y + ui_f(6);
    if (x + width > (float)g_pl->width - ui_f(8))
        x = (float)g_pl->width - width - ui_f(8);
    if (x < ui_f(4)) x = ui_f(4);

    CLAY(CLAY_ID("ComposerMenu"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(width), CLAY_SIZING_FIT(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM,
                   .padding = CLAY_PADDING_ALL((uint16_t)ui_f(6)),
                   .childGap = (uint16_t)ui_f(2)},
        .floating = {.attachTo = CLAY_ATTACH_TO_ROOT,
                     .offset = {x, y + (1.0f - pop_t(POP_MENU)) * ui_f(6)},
                     .zIndex = 31},
        .backgroundColor = fade(slot(T_BG_SIDEBAR), pop_t(POP_MENU)),
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(8)),
        .border = {.width = {1, 1, 1, 1},
                   .color = fade(slot(T_DIVIDER), pop_t(POP_MENU))}}) {
        ctx_item("Paste", ACT_CM_PASTE, false);
        ctx_item("Cut", ACT_CM_CUT, false);
        ctx_item("Copy", ACT_CM_COPY, false);
        ctx_item("Select All", ACT_CM_SELECT_ALL, false);
        ctx_item("Clear", ACT_CM_CLEAR, true);
    }
}

/* ---- profile card -------------------------------------------------------- */

/* A very small helper so the card can fade in: Clay takes a colour per element,
 * so the animation is carried by the alpha of every colour it draws. */
static Clay_Color fade(Clay_Color c, float t) {
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    c.a = (uint8_t)((float)c.a * t);
    return c;
}

/* One row of the card: the same shape as a context-menu row, but full width and
 * part of the modal rather than a menu hanging off a button. */
static void pc_row(const char *label, int action, bool danger, float t) {
    CLAY(Clay_GetElementIdWithIndex(CLAY_STRING("CtxItem"), (uint32_t)action), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(34))},
                   .padding = {ui_f(12), ui_f(12), 0, 0},
                   .childAlignment = {CLAY_ALIGN_X_LEFT, CLAY_ALIGN_Y_CENTER}},
        .backgroundColor = Clay_Hovered() ? fade(slot(T_BG_ACTIVE), t)
                                          : fade(slot(T_BG_HOVER), t),
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
        Clay_OnHover(on_hover, (void *)(intptr_t)action);
        CLAY_TEXT(DSTR(label), CLAY_TEXT_CONFIG(
            {.fontSize = (uint16_t)ui_f(13),
             .textColor = fade(slot(danger ? T_RED : T_TEXT_NORMAL), t)}));
    }
}

/* The card is a modal: a scrim over the window and a centred panel, so it is
 * never clipped by an edge and never fights with the row that opened it. It
 * fades and slides in over ~160 ms (g_pc_anim), which also gives the click a
 * visible answer on a slow connection. */
static void build_profile_card(void) {
    if (!g_pc_open || !g_app.logged_in) return;

    float t = g_pc_anim;
    /* Ease-out on the slide, linear on the fade: the panel arrives quickly and
     * settles instead of stopping dead. */
    float slide = 1.0f - t;
    slide = slide * slide;

    char avatar_url[320] = "";
    if (g_pc_avatar[0] && g_pc_user_id[0])
        snprintf(avatar_url, sizeof avatar_url, "%s/avatars/%s/%s.png?size=128",
                 DISCORD_CDN_BASE, g_pc_user_id, g_pc_avatar);
    bool have = img_ready(avatar_url);
    Clay_ElementId pic = img_slot(avatar_url, IMG_CLIP_NONE, -1.0f);
    const char *init = fs("%c", g_pc_name[0] ? g_pc_name[0] : '?');

    bool is_self = g_pc_user_id[0] && g_app.user_id[0] &&
                   strcmp(g_pc_user_id, g_app.user_id) == 0;
    bool is_friend = !is_self && state_is_friend(g_pc_user_id);
    bool is_blocked = !is_self && state_is_blocked(g_pc_user_id);

    float width = ui_f(300);

    CLAY(CLAY_ID("ProfileScrim"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER},
                   /* Half of this lands as an upward slide of the panel: the
                    * content box shrinks from the top, so its centre sits a
                    * few pixels lower at t = 0. */
                   .padding = {0, 0, (uint16_t)(ui_f(14) * slide), 0}},
        .floating = {.attachTo = CLAY_ATTACH_TO_ROOT, .offset = {0, 0},
                     .zIndex = 38},
        .backgroundColor = {0, 0, 0, (uint8_t)(150.0f * t)}}) {
    /* Not a floating box of its own: it is centred by the scrim, the way the
     * settings sheet is, which is the only layout that stays put on every
     * window size. */
    CLAY(CLAY_ID("ProfileCard"), {
        .layout = {.sizing = {CLAY_SIZING_FIXED(width), CLAY_SIZING_FIT(0)},
                   .layoutDirection = CLAY_TOP_TO_BOTTOM,
                   .padding = {ui_f(16), ui_f(16), ui_f(14), ui_f(14)},
                   .childGap = (uint16_t)ui_f(10)},
        .backgroundColor = fade(slot(T_BG_SIDEBAR), t),
        .cornerRadius = CLAY_CORNER_RADIUS(ui_f(12)),
        .border = {.width = {1, 1, 1, 1}, .color = fade(slot(T_DIVIDER), t)}}) {
        CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIT()},
                                 .childGap = (uint16_t)ui_f(12),
                                 .childAlignment = {CLAY_ALIGN_X_LEFT,
                                                    CLAY_ALIGN_Y_CENTER}}}) {
            CLAY(pic, {.layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(56)),
                                             CLAY_SIZING_FIXED(ui_f(56))},
                                  .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                     CLAY_ALIGN_Y_CENTER}},
                       .backgroundColor = fade(avatar_color(g_pc_name), t),
                       .cornerRadius = CLAY_CORNER_RADIUS(ui_f(28))}) {
                if (!have) {
                    CLAY_TEXT(DSTR(init), CLAY_TEXT_CONFIG(
                        {.fontSize = (uint16_t)ui_f(22),
                         .textColor = fade(slot(T_ON_ACCENT), t)}));
                }
            }
            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0),
                                                CLAY_SIZING_FIT()},
                                     .layoutDirection = CLAY_TOP_TO_BOTTOM,
                                     .childGap = (uint16_t)ui_f(2)}}) {
                CLAY_TEXT(DSTR(g_pc_name), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(16),
                     .textColor = fade(slot(T_TEXT_BRIGHT), t)}));
                CLAY_TEXT(DSTR(fs("id: %s", g_pc_user_id)), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(11),
                     .textColor = fade(slot(T_TEXT_MUTED), t)}));
            }
        }

        /* The actions are rows, not a menu: this is a modal, there is room, and
         * a menu inside a modal is one click too many. What is offered depends
         * on who the card belongs to - your own account has nothing to block or
         * befriend, and a friend has no request left to send. */
        pc_row("Copy ID", ACT_PC_COPY_ID, false, t);
        if (!is_self && !is_friend && !is_blocked)
            pc_row("Send Friend Request", ACT_PC_FRIEND, false, t);
        if (!is_self && !is_blocked)
            pc_row("Block", ACT_PC_BLOCK, true, t);
        pc_row("Close", ACT_PC_CLOSE, false, t);
    }
    }
}

static void build_settings_sheet(void) {
    if (!g_settings_open) return;
    bool system_mode = strcasecmp(theme_mode(), "system") == 0;

    CLAY(CLAY_ID("SettingsOverlay"), {
        /* The padding is the arrival: while the sheet is coming in it sits a
         * few pixels lower and slides up into the middle. */
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)},
                   .childAlignment = {CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER},
                   .padding = {0, 0, (uint16_t)((1.0f - pop_t(POP_SHEET)) * ui_f(18)),
                               0}},
        /* Above every popup: a modal that a menu can be drawn over is not a
         * modal. zIndex 40 clears the emoji picker (24), the drop hint (25),
         * the profile card (29) and the context menus (30). */
        .floating = {.attachTo = CLAY_ATTACH_TO_ROOT,
                     .offset = {0, 0}, .zIndex = 40},
        .backgroundColor = {0, 0, 0, 130.0f * pop_t(POP_SHEET)}}) {
        CLAY(CLAY_ID("SettingsPanel"), {
            .layout = {.sizing = {CLAY_SIZING_FIXED(ui_f(340)), CLAY_SIZING_FIT()},
                       .layoutDirection = CLAY_TOP_TO_BOTTOM,
                       .padding = CLAY_PADDING_ALL((uint16_t)ui_f(16)),
                       /* Snug on purpose: the sheet has to fit a window of
                        * 800 px and scale with it, and every gap is height the
                        * rows cannot use. At a larger gap Clay clamps the panel
                        * to the window and starts shrinking the rows, which
                        * made a wrapped line overlap the row below it. */
                       .childGap = (uint16_t)ui_f(6)},
            .backgroundColor = slot(T_BG_SIDEBAR),
            .cornerRadius = CLAY_CORNER_RADIUS(ui_f(10)),
            .border = {.width = {1, 1, 1, 1}, .color = slot(T_DIVIDER)}}) {
            CLAY_TEXT(CLAY_STRING("Appearance"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_TEXT_BRIGHT)}));
            CLAY_TEXT(CLAY_STRING("Light, dark, or whatever the desktop is using."),
                      CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                        .textColor = slot(T_TEXT_MUTED),
                                        .wrapMode = CLAY_TEXT_WRAP_WORDS}));

            theme_option("Light", "light", ACT_THEME_LIGHT);
            theme_option("Dark", "dark", ACT_THEME_DARK);
            theme_option("Match the system", "system", ACT_THEME_SYSTEM);

            if (system_mode) {
                CLAY_TEXT(DSTR(fs("The desktop asked for %s.", theme_name())),
                          CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(11),
                                            .textColor = slot(T_TEXT_MUTED)}));
            } else if (g_settings_note[0]) {
                CLAY_TEXT(DSTR(g_settings_note), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
            }

            CLAY_TEXT(CLAY_STRING("Names"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_TEXT_BRIGHT)}));
            CLAY_TEXT(CLAY_STRING("Discord gives people a display name and a "
                                  "handle. A direct message can show either."),
                      CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(12),
                                        .textColor = slot(T_TEXT_MUTED),
                                        .wrapMode = CLAY_TEXT_WRAP_WORDS}));
            name_option("Display names", "Amal, not @amal_97", true,
                        ACT_NAMES_DISPLAY);
            name_option("Usernames", "@amal_97, not Amal", false,
                        ACT_NAMES_USERNAME);

            /* No paragraph under this heading: the two rows say what each path
             * is, and every extra wrapped line pushes the sheet past the height
             * of an 800-pixel window, where Clay starts shrinking the rows. */
            CLAY_TEXT(CLAY_STRING("Renderer"), CLAY_TEXT_CONFIG(
                {.fontSize = (uint16_t)ui_f(16), .textColor = slot(T_TEXT_BRIGHT)}));
            renderer_option("CPU", "Software blit - recommended", false,
                            ACT_RENDERER_CPU);
            renderer_option("GPU", "Texture upload through OpenGL", true,
                            ACT_RENDERER_GPU);
            CLAY_TEXT(DSTR(fs("In use now: %s", platform_renderer_name())),
                      CLAY_TEXT_CONFIG({.fontSize = (uint16_t)ui_f(11),
                                        .textColor = slot(T_TEXT_MUTED)}));
            if (g_renderer_note[0]) {
                CLAY_TEXT(DSTR(g_renderer_note), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(11), .textColor = slot(T_TEXT_MUTED)}));
            }

            CLAY_AUTO_ID({.layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_FIXED(ui_f(36))},
                                     .childAlignment = {CLAY_ALIGN_X_CENTER,
                                                        CLAY_ALIGN_Y_CENTER}},
                          .backgroundColor = slot(T_ACCENT),
                          .cornerRadius = CLAY_CORNER_RADIUS(ui_f(6))}) {
                Clay_OnHover(on_hover, (void *)(intptr_t)ACT_CLOSE_SETTINGS);
                CLAY_TEXT(CLAY_STRING("Done"), CLAY_TEXT_CONFIG(
                    {.fontSize = (uint16_t)ui_f(14), .textColor = slot(T_ON_ACCENT)}));
            }
        }
    }
}

static void build_main(void) {
    CLAY(CLAY_ID("Root"), {
        .layout = {.sizing = {CLAY_SIZING_GROW(0), CLAY_SIZING_GROW(0)}},
        .backgroundColor = slot(T_BG_APP)}) {
        build_guild_rail();
        build_sidebar();
        build_chat();
    }
    /* Floating, so they are painted over the panes regardless of layout
     * order: the drag hint, the emoji picker, the picture preview, the
     * settings sheet. */
    build_drop_hint();
    build_emoji_picker();
    build_ctx_menu();
    build_composer_menu();
    build_profile_card();
    build_preview();
    build_settings_sheet();
}

/* ---- input --------------------------------------------------------------- */

static void insert_text(TextField *tf, char *buf, int cap, const char *text) {
    if (!tf || !buf || !text || !text[0]) return;
    tf_insert(tf, buf, cap, text);
}

/* Paste what the clipboard holds into a text field. Files and pictures first:
 * a file manager or a screenshot tool puts a list of paths or image bytes on
 * the clipboard. Only the composer takes them - a path pasted into the token
 * field is just text. Shared by Ctrl+V and the composer's Paste row, so the
 * menu cannot drift away from the shortcut. */
static bool paste_into(TextField *tf, char *buf, int cap) {
    if (!tf || !buf || !g_pl) return false;
    bool composer = (tf == &g_tf_composer);
    bool handled = false;

    if (composer) {
        char files[ATTACH_MAX][ATTACH_PATH_MAX];
        int n = platform_clipboard_get_files(g_pl, files, ATTACH_MAX);
        for (int i = 0; i < n; i++) {
            if (attach_add(files[i])) handled = true;
            else remove(files[i]);   /* our temp copy, not theirs */
        }
        if (n > 0) handled = true;
    }

    char pasted[2048];
    if (!handled && platform_clipboard_get(g_pl, pasted, sizeof pasted)) {
        /* A copied file arrives as a path or as a file:// URI. Paste that as an
         * attachment; anything else is text. */
        if (composer && attach_add(pasted)) return true;
        char clean[2048];
        int k = 0;
        for (const char *s = pasted; *s && k < (int)sizeof clean - 1; s++)
            if ((unsigned char)*s >= 0x20 || *s == '\t') clean[k++] = *s;
        clean[k] = '\0';
        insert_text(tf, buf, cap, clean);
        return true;
    }
    return handled;
}

static void handle_shortcuts(void) {
    Platform *p = g_pl;
    /* The settings sheet owns the keyboard while it is up. */
    if (g_settings_open) return;
    char *buf = NULL;
    TextField *tf = tf_for(g_focus, &buf);
    int cap = 0;
    switch (g_focus) {
        case F_TOKEN: cap = TOKEN_MAX; break;
        case F_EMAIL: case F_PASS: cap = 256; break;
        case F_MFA: cap = 32; break;
        case F_COMPOSER: cap = CONTENT_MAX; break;
        default: break;
    }

    if (tf && p->ctrl) {
        char clip[4096];
        if (platform_key_pressed(p, 'a')) tf_select_all(tf);
        if (platform_key_pressed(p, 'c')) {
            if (tf_copy(tf, buf, clip, sizeof clip))
                platform_clipboard_set(p, clip, strlen(clip));
        }
        if (platform_key_pressed(p, 'x')) {
            if (tf_copy(tf, buf, clip, sizeof clip)) {
                platform_clipboard_set(p, clip, strlen(clip));
                tf_key(tf, buf, cap, TF_KEY_BACKSPACE, false);
            }
        }
        if (platform_key_pressed(p, 'v')) paste_into(tf, buf, cap);
    }

    if (!tf) return;
    if (platform_key_pressed(p, PK_LEFT))
        tf_key(tf, buf, cap, p->ctrl ? TF_KEY_WORD_LEFT : TF_KEY_LEFT, p->shift);
    if (platform_key_pressed(p, PK_RIGHT))
        tf_key(tf, buf, cap, p->ctrl ? TF_KEY_WORD_RIGHT : TF_KEY_RIGHT, p->shift);
    if (platform_key_pressed(p, PK_HOME)) tf_key(tf, buf, cap, TF_KEY_HOME, p->shift);
    if (platform_key_pressed(p, PK_END)) tf_key(tf, buf, cap, TF_KEY_END, p->shift);
    if (platform_key_pressed(p, PK_BACKSPACE))
        tf_key(tf, buf, cap,
               p->ctrl ? TF_KEY_WORD_BACKSPACE : TF_KEY_BACKSPACE, false);
    if (platform_key_pressed(p, PK_DELETE)) tf_key(tf, buf, cap, TF_KEY_DELETE, false);

    if (p->text_len > 0) insert_text(tf, buf, cap, p->text);
}

static bool inside_box(Clay_BoundingBox b, const Platform *p) {
    return p->mouse_x >= b.x && p->mouse_x <= b.x + b.width &&
           p->mouse_y >= b.y && p->mouse_y <= b.y + b.height;
}

/* Toggle our reaction on one chip: add when it was not ours, take it back when
 * it was. Applied to the model first, so the chip answers the click even before
 * the request comes back. */
static void reaction_toggle(const ReactSlot *rs) {
    if (!rs || !rs->message[0]) return;
    bool add = !rs->me;
    if (add) {
        char token[80];
        if (rs->emoji_id[0])
            snprintf(token, sizeof token, "%s:%s", rs->emoji, rs->emoji_id);
        else
            snprintf(token, sizeof token, "%s", rs->emoji);
        discord_add_reaction(rs->channel, rs->message, token);
    } else {
        discord_remove_reaction(rs->channel, rs->message, rs->emoji);
    }
    state_reaction_mine(rs->channel, rs->message, rs->emoji, rs->emoji_id, add);
}

/* Open the context menu for one row of the message list. */
static bool ctx_open_for(const MsgSlot *slot) {
    char channel[32] = "";
    state_selected_channel_id(channel, sizeof channel);
    if (!channel[0] || !slot->id_str[0]) return false;
    char text[CONTENT_MAX] = "";
    bool mine = false;
    if (!state_message_menu_info(channel, slot->id_str, text, sizeof text, NULL, 0,
                                 &mine))
        return false;   /* the row is stale: the message is already gone */
    str_cpy(g_ctx_msg, sizeof g_ctx_msg, slot->id_str);
    str_cpy(g_ctx_channel, sizeof g_ctx_channel, channel);
    str_cpy(g_ctx_author, sizeof g_ctx_author, slot->author);
    memcpy(g_ctx_text, text, sizeof g_ctx_text);
    g_ctx_mine = mine;
    g_ctx_reactions = false;
    g_ctx_image = false;
    g_ctx_open = true;
    g_pc_open = false;
    return true;
}

/* Right button: the message context menu. Deliberately separate from
 * handle_click() - a right click must not also set a reply target or move the
 * caret. */
static void handle_right_click(void) {
    Platform *p = g_pl;
    if (!p->right_pressed) return;
    if (!g_app.logged_in || g_settings_open || g_pc_open) return;
    /* The lightbox is the top layer (zIndex 45): a menu opened over it could
     * only paint underneath it, which is what made a right click inside the
     * preview look like a menu stuck to the wrong picture. It has no menu. */
    if (g_preview[0] || g_preview_url[0]) return;

    /* The message box has its own menu, and it is tested before anything else:
     * the composer sits at the bottom of the window, over the transcript. */
    if (g_box_composer.found && inside_box(g_box_composer.box, p)) {
        g_comp_menu_open = true;
        g_comp_menu_x = p->mouse_x;
        g_comp_menu_y = p->mouse_y;
        g_focus = F_COMPOSER;
        g_ctx_open = false;
        return;
    }

    /* A picture carries its own three rows and it sits inside a message row,
     * so it is tested first - the same order the left click uses. */
    for (int i = 0; i < g_img_count; i++) {
        Clay_ElementData d = Clay_GetElementData(g_img[i].id);
        if (!d.found) continue;
        if (g_img[i].clip == IMG_CLIP_SIDEBAR) continue;   /* not a message */
        if (!g_img[i].url[0] && !g_img[i].path[0]) continue;
        if (!inside_box(d.boundingBox, p)) continue;
        str_cpy(g_ctx_img_url, sizeof g_ctx_img_url, g_img[i].url);
        str_cpy(g_ctx_img_path, sizeof g_ctx_img_path, g_img[i].path);
        g_ctx_image = true;
        g_ctx_reactions = false;
        g_ctx_open = true;
        g_ctx_x = p->mouse_x;
        g_ctx_y = p->mouse_y;
        return;
    }

    for (int i = 0; i < g_msg_count; i++) {
        Clay_ElementData d = Clay_GetElementData(g_msg[i].id);
        if (!d.found) continue;
        if (!inside_box(d.boundingBox, p)) continue;
        if (!ctx_open_for(&g_msg[i])) continue;
        g_ctx_x = p->mouse_x;
        g_ctx_y = p->mouse_y;
        return;
    }
    /* A right click anywhere else just dismisses what is open. */
    g_ctx_open = false;
    g_ctx_image = false;
    g_ctx_reactions = false;
}

static void handle_click(void) {
    Platform *p = g_pl;
    if (!p->mouse_pressed) return;
    g_stat_clicks++;

    /* A full-size picture is modal: a press on the picture keeps it open, any
     * other press closes it and is swallowed. This is checked by hand instead
     * of with Clay_OnHover because the same press that opens the preview would
     * also be seen by the freshly-built overlay and close it in that frame. */
    if (g_preview[0] || g_preview_url[0]) {
        bool inside = false;
        if (g_preview_has_pic) {
            Clay_ElementData d = Clay_GetElementData(g_preview_pic);
            if (d.found && p->mouse_x >= d.boundingBox.x &&
                p->mouse_x <= d.boundingBox.x + d.boundingBox.width &&
                p->mouse_y >= d.boundingBox.y &&
                p->mouse_y <= d.boundingBox.y + d.boundingBox.height)
                inside = true;
        }
        if (!inside) preview_close();
        return;
    }

    /* With the settings sheet up, the only clickable things are its own rows
     * (handled by Clay's hover callbacks); a click must not also land on the
     * channel list behind it. A press on the backdrop closes the sheet, which is
     * what a modal is expected to do. */
    if (g_settings_open) {
        if (!pointer_on_settings_panel()) g_settings_open = false;
        return;
    }

    /* The context menu and the profile card float above everything. A press
     * inside one belongs to its own rows; a press outside dismisses it and then
     * does its normal job. */
    if (g_comp_menu_open) {
        Clay_ElementData m = Clay_GetElementData(CLAY_ID("ComposerMenu"));
        if (m.found && inside_box(m.boundingBox, p)) return;
        g_comp_menu_open = false;
    }
    if (g_ctx_open) {
        if (g_box_ctx.found && inside_box(g_box_ctx.box, p)) return;
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_reactions = false;
    }
    if (g_pc_open) {
        if (g_box_pc.found && inside_box(g_box_pc.box, p)) return;
        g_pc_open = false;
    }

    /* The emoji picker floats over the composer. A press inside it belongs to
     * Clay's hover callbacks; a press on the + button toggles it; anything
     * else dismisses it and then does its normal job (select a channel, put
     * the caret in the box, ...). */
    if (g_emoji_open) {
        Clay_ElementData picker = Clay_GetElementData(CLAY_ID("EmojiPicker"));
        if (picker.found && p->mouse_x >= picker.boundingBox.x &&
            p->mouse_x <= picker.boundingBox.x + picker.boundingBox.width &&
            p->mouse_y >= picker.boundingBox.y &&
            p->mouse_y <= picker.boundingBox.y + picker.boundingBox.height)
            return;
        Clay_ElementData plus = Clay_GetElementData(CLAY_ID("AttachButton"));
        if (plus.found && p->mouse_x >= plus.boundingBox.x &&
            p->mouse_x <= plus.boundingBox.x + plus.boundingBox.width &&
            p->mouse_y >= plus.boundingBox.y &&
            p->mouse_y <= plus.boundingBox.y + plus.boundingBox.height) {
            g_emoji_open = false;
            g_focus = F_COMPOSER;
            return;
        }
        g_emoji_open = false;
    }

    /* Reaction chips sit inside a message row, so they are tested first - and
     * by hand, because the transcript's scroll offset is applied when the frame
     * is painted and Clay's own hit test does not see it. */
    for (int i = g_react_slot_count - 1; i >= 0; i--) {
        if (!inside_box(g_react_slot[i].box, p)) continue;
        reaction_toggle(&g_react_slot[i]);
        g_react_handled = true;
        g_react_handled_frame = g_frame_no;
        return;
    }

    int field = field_at(p->mouse_x, p->mouse_y);
    if (field != F_NONE) {
        char *buf = NULL;
        TextField *tf = tf_for(field, &buf);
        const FieldBox *fb = NULL;
        switch (field) {
            case F_TOKEN: fb = &g_box_token; break;
            case F_EMAIL: fb = &g_box_email; break;
            case F_PASS: fb = &g_box_pass; break;
            case F_MFA: fb = &g_box_mfa; break;
            default: fb = &g_box_composer; break;
        }
        if (tf && buf && fb) {
            int px = (int)ui_f(15);
            float rel = p->mouse_x - (fb->box.x + ui_f(12)) + tf->scroll;
            tf_set_caret(tf, caret_from_x(tf, buf, px, rel), false);
            g_focus = field;
            g_focus_requested = true;
            return;
        }
    }

    /* Rail clicks: match the pointer against the tile boxes, in the order they
     * are drawn. The boxes come from the layout, so they already carry the
     * server list's scroll offset - a scrolled list needs no arithmetic here. */
    if (p->mouse_x < ui_f(72)) {
        for (int k = 0; k < g_rail_display_count; k++) {
            Clay_ElementData t = Clay_GetElementData(
                Clay_GetElementIdWithIndex(CLAY_STRING("RailTile"), (uint32_t)k));
            if (!t.found) continue;
            if (p->mouse_x < t.boundingBox.x ||
                p->mouse_x > t.boundingBox.x + t.boundingBox.width ||
                p->mouse_y < t.boundingBox.y ||
                p->mouse_y > t.boundingBox.y + t.boundingBox.height) continue;
            g_pick_guild = g_rail_display[k];
            g_focus = F_COMPOSER;
            return;
        }
    }
    /* Sidebar clicks: 48 px header, then 34 px rows with 8 px padding. The
     * list scrolls, so the click has to be translated into *content* space -
     * without this, clicking a row near the bottom of a scrolled list selects
     * whichever row happens to sit at that screen position. */
    if (p->mouse_x >= ui_f(72) && p->mouse_x < ui_f(72 + 240)) {
        /* The user panel is pinned over the bottom of the sidebar: a press on
         * your own avatar, name or the Settings button belongs to it, and the
         * row arithmetic below must not turn it into "that DM, three rows from
         * the bottom". The same goes for the space under the last row. */
        Clay_ElementData prof = Clay_GetElementData(CLAY_ID("Profile"));
        if (prof.found && inside_box(prof.boundingBox, p)) return;
        Clay_ElementData list = Clay_GetElementData(CLAY_ID("ChannelScroll"));
        if (list.found && !inside_box(list.boundingBox, p)) return;
        float rows_top = ui_f(48 + 8);
        float scrolled = scroll_value(CLAY_ID("ChannelScroll"));
        float content_y = p->mouse_y - rows_top - scrolled;
        if (p->mouse_y >= rows_top && content_y >= 0.0f) {
            int idx = (int)floorf(content_y / ui_f(36));
            if (idx >= 0 && (size_t)idx < state_selected_channel_count()) {
                g_pick_channel = idx;
                g_focus = F_COMPOSER;
                return;
            }
        }
    }

    /* The + button opens the emoji picker; the picker carries the file
     * chooser as its last row. */
    {
        Clay_ElementData btn = Clay_GetElementData(CLAY_ID("AttachButton"));
        if (btn.found && p->mouse_x >= btn.boundingBox.x &&
            p->mouse_x <= btn.boundingBox.x + btn.boundingBox.width &&
            p->mouse_y >= btn.boundingBox.y &&
            p->mouse_y <= btn.boundingBox.y + btn.boundingBox.height) {
            g_emoji_open = true;
            g_focus = F_COMPOSER;
            return;
        }
    }

    /* A chip's remove box. */
    for (int i = 0; i < g_attach_count; i++) {
        Clay_ElementData d =
            Clay_GetElementData(Clay_GetElementIdWithIndex(CLAY_STRING("AttachRemove"),
                                                           (uint32_t)i));
        if (!d.found) continue;
        if (p->mouse_x >= d.boundingBox.x &&
            p->mouse_x <= d.boundingBox.x + d.boundingBox.width &&
            p->mouse_y >= d.boundingBox.y &&
            p->mouse_y <= d.boundingBox.y + d.boundingBox.height) {
            attach_remove(i);
            g_focus = F_COMPOSER;
            return;
        }
    }

    /* Reply strip: its dismiss button is a fixed box of its own. */
    if (g_reply_to[0]) {
        Clay_ElementData cancel = Clay_GetElementData(CLAY_ID("ReplyCancel"));
        if (cancel.found && p->mouse_x >= cancel.boundingBox.x &&
            p->mouse_x <= cancel.boundingBox.x + cancel.boundingBox.width &&
            p->mouse_y >= cancel.boundingBox.y &&
            p->mouse_y <= cancel.boundingBox.y + cancel.boundingBox.height) {
            g_reply_to[0] = '\0';
            g_reply_author[0] = '\0';
            g_focus = F_COMPOSER;
            return;
        }
    }

    /* A picture in a message opens full-size. This is checked before the row
     * hit test because the picture sits inside the row and would otherwise
     * turn the click into a reply. */
    for (int i = 0; i < g_img_count; i++) {
        if (!g_img[i].link[0]) continue;
        Clay_ElementData d = Clay_GetElementData(g_img[i].id);
        if (!d.found) continue;
        if (p->mouse_x < d.boundingBox.x ||
            p->mouse_x > d.boundingBox.x + d.boundingBox.width ||
            p->mouse_y < d.boundingBox.y ||
            p->mouse_y > d.boundingBox.y + d.boundingBox.height)
            continue;
        preview_open_remote(g_img[i].link);
        g_focus = F_COMPOSER;
        return;
    }

    /* A click on an avatar opens that author's profile card. Checked before the
     * row itself, because the avatar sits inside the row box. */
    for (int i = 0; i < g_msg_count; i++) {
        Clay_ElementData d = Clay_GetElementData(g_msg[i].avatar_id);
        if (!d.found || !g_msg[i].author_id[0]) continue;
        if (!inside_box(d.boundingBox, p)) continue;
        str_cpy(g_pc_user_id, sizeof g_pc_user_id, g_msg[i].author_id);
        str_cpy(g_pc_name, sizeof g_pc_name, g_msg[i].author);
        str_cpy(g_pc_avatar, sizeof g_pc_avatar, g_msg[i].avatar);
        g_pc_open = true;
        g_pc_anim = 0.0f;
        g_pc_open_frame = g_frame_no;
        g_pc_x = d.boundingBox.x;
        g_pc_y = d.boundingBox.y + d.boundingBox.height + ui_f(6);
        g_ctx_open = false;
        g_ctx_image = false;
        g_focus = F_COMPOSER;
        return;
    }

    /* A click on a message row answers it. Clay's bounding boxes already have
     * the scroll offset applied, so this agrees with what is on screen. */
    for (int i = 0; i < g_msg_count; i++) {
        Clay_ElementData d = Clay_GetElementData(g_msg[i].id);
        if (!d.found || !g_msg[i].id_str[0]) continue;
        if (p->mouse_x < d.boundingBox.x ||
            p->mouse_x > d.boundingBox.x + d.boundingBox.width ||
            p->mouse_y < d.boundingBox.y ||
            p->mouse_y > d.boundingBox.y + d.boundingBox.height)
            continue;
        str_cpy(g_reply_to, sizeof g_reply_to, g_msg[i].id_str);
        str_cpy(g_reply_author, sizeof g_reply_author, g_msg[i].author);
        g_focus = F_COMPOSER;
        return;
    }
}

static void handle_keys(void) {
    Platform *p = g_pl;

    if (platform_key_pressed(p, PK_ESCAPE) &&
        (g_preview[0] || g_preview_url[0])) {
        preview_close();
        return;
    }
    if (g_ctx_open && platform_key_pressed(p, PK_ESCAPE)) {
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_reactions = false;
        return;
    }
    if (g_pc_open && platform_key_pressed(p, PK_ESCAPE)) {
        g_pc_open = false;
        return;
    }
    if (g_comp_menu_open && platform_key_pressed(p, PK_ESCAPE)) {
        g_comp_menu_open = false;
    }
    if (g_settings_open && platform_key_pressed(p, PK_ESCAPE)) {
        g_settings_open = false;
        return;
    }
    if (g_emoji_open && platform_key_pressed(p, PK_ESCAPE)) {
        g_emoji_open = false;
        return;
    }

    if (platform_key_pressed(p, PK_ENTER)) {
        if (g_app.logged_in) {
            if (g_composer[0]) g_send_requested = true;
        } else {
            g_submit_requested = true;
        }
    }

    if (!g_app.logged_in && platform_key_pressed(p, PK_TAB)) {
        if (g_app.needs_mfa) g_focus = F_MFA;
        else if (g_login_mode == 0) g_focus = F_TOKEN;
        else g_focus = (g_focus == F_EMAIL) ? F_PASS : F_EMAIL;
        g_focus_requested = true;
    }

    if (!g_app.logged_in) return;

    /* Navigation is on Alt+arrows while the composer has the caret, so plain
     * arrows keep moving the caret. */
    size_t guilds = state_guild_count();
    size_t channels = state_selected_channel_count();
    bool nav = p->alt || g_focus != F_COMPOSER;
    bool changed = false;

    if (nav && guilds > 0 && platform_key_pressed(p, PK_LEFT)) {
        size_t g = (size_t)state_selected_guild();
        g_pick_guild = (int)((g == 0) ? guilds - 1 : g - 1);
        changed = true;
    }
    if (nav && guilds > 0 && platform_key_pressed(p, PK_RIGHT)) {
        size_t g = (size_t)state_selected_guild();
        g_pick_guild = (int)((g + 1) % guilds);
        changed = true;
    }
    if (nav && channels > 0 && platform_key_pressed(p, PK_DOWN)) {
        size_t c = (size_t)state_selected_channel();
        g_pick_channel = (int)((c + 1) % channels);
        changed = true;
    }
    if (nav && channels > 0 && platform_key_pressed(p, PK_UP)) {
        size_t c = (size_t)state_selected_channel();
        g_pick_channel = (int)((c == 0) ? channels - 1 : c - 1);
        changed = true;
    }
    (void)changed;
}

/* True when a modal is up and this action belongs to it. Clay's hover
 * callbacks fire for whatever element is under the pointer, and a modal's
 * backdrop does not stop that: a press on the settings sheet used to select the
 * DM behind it, and a press on the profile card could start a channel. So every
 * action that is not the modal's own is dropped in apply_actions(). */
static bool modal_owns_action(int action) {
    if (g_settings_open)
        return action == ACT_SETTINGS || action == ACT_CLOSE_SETTINGS ||
               (action >= ACT_THEME_LIGHT && action <= ACT_THEME_SYSTEM) ||
               action == ACT_NAMES_DISPLAY || action == ACT_NAMES_USERNAME ||
               action == ACT_RENDERER_CPU || action == ACT_RENDERER_GPU;
    if (g_pc_open)
        return action >= ACT_PC_MENU && action <= ACT_PC_CLOSE;
    if (g_ctx_open)
        return (action > ACT_CTX_REPLY - 1 && action < ACT_CTX_EMOJI_BASE + ACT_CTX_COUNT) ||
               (action >= ACT_IMG_OPEN && action <= ACT_IMG_COPY);
    return true;
}

/* Is the pointer over the settings panel (rather than its backdrop)? */
static bool pointer_on_settings_panel(void) {
    Clay_ElementData d = Clay_GetElementData(CLAY_ID("SettingsPanel"));
    return d.found && g_pl && inside_box(d.boundingBox, g_pl);
}

static void apply_actions(void) {
    /* The Settings button sits over the channel list, and Clay fires a hover
     * callback for every element under the pointer: a press on it could end up
     * as "select the DM behind the button" instead of "open the sheet". The
     * button is on top, so a press inside its box is the button's, full stop. */
    if (!g_settings_open && g_app.logged_in && g_pl && g_pl->mouse_down) {
        Clay_ElementData sb = Clay_GetElementData(CLAY_ID("SettingsButton"));
        if (sb.found && inside_box(sb.boundingBox, g_pl) &&
            g_pending_action != ACT_SETTINGS) {
            /* Not "open the sheet" here: Clay delivers the button's own hover a
             * frame later, and forcing it would open *and* close it. This only
             * throws away whatever the row underneath claimed. */
            g_pending_action = ACT_NONE;
        }
    }

    /* A modal is a modal: a press that is not its own closes it (the settings
     * sheet and the profile card) instead of reaching the row behind it. */
    if (g_pending_action && !modal_owns_action(g_pending_action)) {
        if (g_settings_open && !pointer_on_settings_panel()) g_settings_open = false;
        g_pending_action = ACT_NONE;
    }
    /* ---- the picker's drawers and the saved GIFs ------------------------ */
    if (g_pending_action >= ACT_PICK_TAB_EMOJI && g_pending_action <= ACT_PICK_TAB_GIF) {
        g_pick_tab = g_pending_action - ACT_PICK_TAB_EMOJI;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action >= ACT_GIF_INSERT &&
        g_pending_action < ACT_GIF_INSERT + PREFS_GIF_MAX) {
        int i = g_pending_action - ACT_GIF_INSERT;
        g_pending_action = ACT_NONE;
        const char *url = prefs_gif(i);
        if (url[0]) {
            /* Discord renders a GIF by its URL, so that is what goes in the
             * box: the same text a paste of a Tenor link would put there. */
            insert_text(&g_tf_composer, g_composer, CONTENT_MAX, url);
            g_focus = F_COMPOSER;
            g_focus_requested = true;
            g_emoji_open = false;
        }
        return;
    }
    if (g_pending_action == ACT_IMG_FAVORITE) {
        g_pending_action = ACT_NONE;
        if (g_ctx_img_url[0] && prefs_gif_add(g_ctx_img_url))
            fprintf(stderr, "claycord: saved %s to the GIF drawer (%d kept)\n",
                    g_ctx_img_url, prefs_gif_count());
        g_ctx_open = false;
        g_ctx_image = false;
        return;
    }

    /* ---- the composer's menu ------------------------------------------- */
    if (g_pending_action >= ACT_CM_PASTE && g_pending_action <= ACT_CM_SELECT_ALL) {
        int a = g_pending_action;
        g_pending_action = ACT_NONE;
        if (!g_comp_menu_open) return;
        g_comp_menu_open = false;
        g_focus = F_COMPOSER;
        g_focus_requested = true;
        char clip[4096];
        switch (a) {
            case ACT_CM_PASTE:
                paste_into(&g_tf_composer, g_composer, CONTENT_MAX);
                break;
            case ACT_CM_COPY:
                if (tf_copy(&g_tf_composer, g_composer, clip, sizeof clip))
                    platform_clipboard_set(g_pl, clip, strlen(clip));
                break;
            case ACT_CM_CUT:
                if (tf_copy(&g_tf_composer, g_composer, clip, sizeof clip)) {
                    platform_clipboard_set(g_pl, clip, strlen(clip));
                    tf_key(&g_tf_composer, g_composer, CONTENT_MAX, TF_KEY_BACKSPACE, false);
                }
                break;
            case ACT_CM_SELECT_ALL:
                tf_select_all(&g_tf_composer);
                break;
            case ACT_CM_CLEAR:
                tf_select_all(&g_tf_composer);
                tf_key(&g_tf_composer, g_composer, CONTENT_MAX, TF_KEY_BACKSPACE, false);
                break;
            default: break;
        }
        return;
    }

    /* ---- reaction chips -------------------------------------------------
     * A press on a chip toggles our own reaction on that emoji: on when it was
     * not ours, off when it was. Both halves are applied here and sent. */
    if (g_pending_action >= ACT_REACTION_BASE &&
        g_pending_action < ACT_REACTION_BASE + ACT_REACTION_MAX) {
        int cell = g_pending_action - ACT_REACTION_BASE;
        if (g_react_handled && g_frame_no - g_react_handled_frame <= 2) {
            /* Already handled by the press path. */
        } else if (cell < g_react_slot_count) {
            reaction_toggle(&g_react_slot[cell]);
        }
        g_pending_action = ACT_NONE;
        return;
    }

    /* ---- the message context menu ------------------------------------- */
    if (g_pending_action >= ACT_CTX_EMOJI_BASE &&
        g_pending_action < ACT_CTX_EMOJI_BASE + ACT_CTX_COUNT) {
        int i = g_pending_action - ACT_CTX_EMOJI_BASE;
        if (g_ctx_open && i >= 0 && i < EMOJI_PICKER_COUNT) {
            const char *emoji = EMOJI_PICKER[i];
            discord_add_reaction(g_ctx_channel, g_ctx_msg, emoji);
            /* The chip is ours the moment the click happens; the gateway's
             * event only confirms it. */
            state_reaction_mine(g_ctx_channel, g_ctx_msg, emoji, "", true);
        }
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_reactions = false;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_CTX_REPLY) {
        if (g_ctx_open) {
            str_cpy(g_reply_to, sizeof g_reply_to, g_ctx_msg);
            str_cpy(g_reply_author, sizeof g_reply_author, g_ctx_author);
            g_focus = F_COMPOSER;
            g_focus_requested = true;
        }
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_reactions = false;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_CTX_REACT) {
        /* Same item both ways round: opens the reaction row, and "Back"
         * returns to the list. */
        if (g_ctx_open && !g_ctx_image) g_ctx_reactions = !g_ctx_reactions;
        g_pending_action = ACT_NONE;
        return;
    }
    /* ---- a picture's menu ---------------------------------------------- */
    if (g_pending_action == ACT_IMG_OPEN) {
        if (g_ctx_img_path[0]) preview_open_local(g_ctx_img_path);
        else if (g_ctx_img_url[0]) preview_open_remote(g_ctx_img_url);
        g_ctx_open = false;
        g_ctx_image = false;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_IMG_LINK) {
        const char *link = g_ctx_img_path[0] ? g_ctx_img_path : g_ctx_img_url;
        if (link[0]) platform_clipboard_set(g_pl, link, strlen(link));
        g_ctx_open = false;
        g_ctx_image = false;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_IMG_COPY) {
        /* The pixels the cache already decoded at full size go back out as a
         * PNG, so "Copy Image" pastes into any program that takes a picture. */
        ImageId id = g_ctx_img_path[0] ? image_load_file(g_ctx_img_path)
                                       : image_request(g_ctx_img_url);
        int w = 0, h = 0;
        const unsigned char *px =
            id > 0 ? image_frame_pixels(id, 0, &w, &h) : NULL;
        if (px && w > 0 && h > 0)
            platform_clipboard_set_image(g_pl, px, w, h);
        else
            str_cpy(g_app.error, sizeof g_app.error,
                    "That picture is not ready to copy yet");
        g_ctx_open = false;
        g_ctx_image = false;
        g_pending_action = ACT_NONE;
        return;
    }

    if (g_pending_action == ACT_CTX_COPY) {
        if (g_ctx_open && g_ctx_text[0])
            platform_clipboard_set(g_pl, g_ctx_text, strlen(g_ctx_text));
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_reactions = false;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_CTX_LINK) {
        /* What Discord itself copies: a jump link. A DM has no guild, and
         * "@me" is what the web client puts in that position. */
        if (g_ctx_open && g_ctx_msg[0]) {
            char guild[32] = "";
            if (!state_selected_is_dm()) {
                state_selected_guild_id(guild, sizeof guild);
                if (strcmp(guild, "__dm__") == 0) guild[0] = '\0';
            }
            char link[256];
            snprintf(link, sizeof link, "https://discord.com/channels/%s/%s/%s",
                     guild[0] ? guild : "@me", g_ctx_channel, g_ctx_msg);
            platform_clipboard_set(g_pl, link, strlen(link));
        }
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_reactions = false;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_CTX_DELETE) {
        if (g_ctx_open && g_ctx_mine)
            discord_delete_message(g_ctx_channel, g_ctx_msg);
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_reactions = false;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_CTX_CLOSE) {
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_reactions = false;
        g_pending_action = ACT_NONE;
        return;
    }

    /* ---- the profile card --------------------------------------------- */
    if (g_frame_no < g_pc_open_frame + 2 &&
        (g_pending_action == ACT_PC_COPY_ID ||
         g_pending_action == ACT_PC_BLOCK ||
         g_pending_action == ACT_PC_FRIEND ||
         g_pending_action == ACT_PC_CLOSE)) {
        /* The press that opened the card, arriving a frame late. */
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_PC_COPY_ID) {
        if (g_pc_user_id[0])
            platform_clipboard_set(g_pl, g_pc_user_id, strlen(g_pc_user_id));
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_PC_BLOCK) {
        if (g_pc_user_id[0]) discord_block_user(g_pc_user_id);
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_PC_FRIEND) {
        if (g_pc_user_id[0]) discord_friend_request(g_pc_user_id);
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_PC_CLOSE) {
        g_pc_open = false;
        g_pending_action = ACT_NONE;
        return;
    }

    if (g_pending_action >= ACT_EMOJI_INSERT &&
        g_pending_action < ACT_EMOJI_INSERT + EMOJI_CELL_TOTAL) {
        int i = g_pending_action - ACT_EMOJI_INSERT;
        const char *text = picker_insert_text(i);
        if (text && text[0]) {
            /* Insert at the caret, replacing a selection: the picker adds to
             * what is being written rather than starting over. */
            insert_text(&g_tf_composer, g_composer, CONTENT_MAX, text);
            g_focus = F_COMPOSER;
            g_focus_requested = true;
        }
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_EMOJI_ATTACH) {
        g_emoji_open = false;
        char picked[4][ATTACH_PATH_MAX];
        int n = platform_pick_files(g_pl, picked, 4);
        for (int i = 0; i < n; i++) attach_add(picked[i]);
        g_focus = F_COMPOSER;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action == ACT_EMOJI_CLOSE) {
        g_emoji_open = false;
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action >= ACT_PROFILE_FORGET &&
        g_pending_action < ACT_PROFILE_FORGET + PROFILE_MAX) {
        int i = g_pending_action - ACT_PROFILE_FORGET;
        if (i < g_profiles_count) {
            fprintf(stderr, "claycord: forgetting the saved login '%s'\n",
                    g_profiles[i].name);
            profile_forget(g_profiles[i].name);
            profiles_reload();
        }
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action >= ACT_ATTACH_PREVIEW &&
        g_pending_action < ACT_ATTACH_PREVIEW + ATTACH_MAX) {
        int i = g_pending_action - ACT_ATTACH_PREVIEW;
        if (i < g_attach_count && attach_is_image(i)) {
            preview_open_local(g_attach[i]);
        }
        g_pending_action = ACT_NONE;
        return;
    }
    if (g_pending_action >= ACT_PROFILE &&
        g_pending_action < ACT_PROFILE + PROFILE_MAX) {
        int i = g_pending_action - ACT_PROFILE;
        if (i < g_profiles_count && !g_app.connecting && !g_app.logged_in) {
            /* The stored token is the whole point: no retyping, no mode
             * switching, straight to the network thread. */
            g_last_login.mode = 0;
            g_last_login.email[0] = '\0';
            str_cpy(g_last_login.secret, sizeof g_last_login.secret,
                    g_profiles[i].token);
            fprintf(stderr, "claycord: signing in as %s from a saved profile\n",
                    g_profiles[i].name);
            if (!g_login_capture) discord_login_token(g_profiles[i].token);
        }
        g_pending_action = ACT_NONE;
        return;
    }

    switch (g_pending_action) {
        case ACT_LOGIN:
            g_submit_requested = true;
            break;
        case ACT_TOGGLE:
            if (!g_app.needs_mfa) g_login_mode = g_login_mode ? 0 : 1;
            break;
        case ACT_NAMES_DISPLAY:
            prefs_set_display_names(true);
            snprintf(g_settings_note, sizeof g_settings_note, "%s",
                     "Showing display names.");
            g_pending_action = ACT_NONE;
            break;
        case ACT_NAMES_USERNAME:
            prefs_set_display_names(false);
            snprintf(g_settings_note, sizeof g_settings_note, "%s",
                     "Showing usernames.");
            g_pending_action = ACT_NONE;
            break;
        case ACT_RENDERER_CPU:
        case ACT_RENDERER_GPU: {
            bool gpu = g_pending_action == ACT_RENDERER_GPU;
            prefs_set_renderer_gpu(gpu);
            /* The context is made with the window, so this is a next-launch
             * change; saying "restart" beats a switch that silently does
             * nothing until the next run. */
            bool live = (platform_renderer() == PLATFORM_RENDERER_GPU) == gpu;
            snprintf(g_renderer_note, sizeof g_renderer_note, "%s",
                     live ? "Saved." : "Saved - restart Claycord to switch.");
            g_pending_action = ACT_NONE;
            break;
        }
        case ACT_SETTINGS:
            g_emoji_open = false;
            g_ctx_open = false;
            g_ctx_image = false;
            g_pc_open = false;
            g_settings_open = !g_settings_open;
            break;
        case ACT_CLOSE_SETTINGS:
            g_settings_open = false;
            break;
        case ACT_THEME_LIGHT:
        case ACT_THEME_DARK:
        case ACT_THEME_SYSTEM: {
            const char *mode = g_pending_action == ACT_THEME_LIGHT ? "light"
                               : g_pending_action == ACT_THEME_DARK ? "dark"
                                                                    : "system";
            /* The reveal spreads from the control the user just pressed. */
            g_reveal_ox = g_pl->mouse_x;
            g_reveal_oy = g_pl->mouse_y;
            const char *resolved = theme_set(mode);
            if (resolved) {
                theme_save_preference();
                snprintf(g_settings_note, sizeof g_settings_note, "%s",
                         strcasecmp(mode, "system") == 0 ? "" : "Saved for next time.");
                /* The palette fades over ~220 ms; say so in the log so a
                 * screenshot test knows why the frame is mid-transition. */
                fprintf(stderr, "claycord: theme -> %s (%s)\n", mode, resolved);
            }
            break;
        }
        default:
            break;
    }
    g_pending_action = ACT_NONE;

    if (g_pick_guild >= 0) {
        int want = g_pick_guild;
        g_pick_guild = -1;
        state_select_guild(want);
        if ((int)state_selected_guild() == want) {
            /* Channel *names* come with GUILD_CREATE, which can be late or
             * missing; ask REST directly so the sidebar fills in on click. */
            char gid[32];
            state_selected_guild_id(gid, sizeof gid);
            if (gid[0] && strncmp(gid, "__", 2) != 0) {
                discord_fetch_channels(gid);
                /* The picker's custom emoji are per guild: ask for them when
                 * the guild is opened, not when the picker is. */
                discord_fetch_emojis(gid);
            }

            char cid[32];
            state_selected_channel_id(cid, sizeof cid);
            if (cid[0]) discord_fetch_messages(cid);
        }
    }
    if (g_pick_channel >= 0) {
        int want = g_pick_channel;
        g_pick_channel = -1;
        state_select_channel(want);
        /* Whatever channel was open before is now history nobody is reading:
         * keep a screenful, give the rest back. Opening it again re-fetches. */
        if ((int)state_selected_channel() == want) {
            char keep_id[32];
            state_selected_channel_id(keep_id, sizeof keep_id);
            state_trim_other_channels(keep_id, 60);
        }
        if ((int)state_selected_channel() == want && state_selected_message_count() == 0) {
            char cid[32];
            state_selected_channel_id(cid, sizeof cid);
            if (cid[0]) discord_fetch_messages(cid);
        }
    }
    {
        /* Files dropped on the window since the last frame. */
        char drop[ATTACH_PATH_MAX];
        bool dropped = false;
        while (platform_take_drop(g_pl, drop, sizeof drop)) {
            if (attach_add(drop)) dropped = true;
        }
        if (dropped) {
            g_focus = F_COMPOSER;
            g_emoji_open = false;
        }
    }
    if (g_send_requested) {
        g_send_requested = false;
        if (g_composer[0] || g_attach_count > 0) {
            char cid[32];
            state_selected_channel_id(cid, sizeof cid);
            if (!cid[0]) {
                /* Nothing is open: keep what was typed instead of eating it. */
                str_cpy(g_app.error, sizeof g_app.error, "Open a channel first");
            } else {
                if (g_attach_count > 0) {
                    const char *paths[ATTACH_MAX];
                    for (int i = 0; i < g_attach_count; i++) paths[i] = g_attach[i];
                    discord_send_attachments(cid, g_composer,
                                             g_reply_to[0] ? g_reply_to : NULL,
                                             paths, g_attach_count);
                } else {
                    /* The row appears now, greyed out, instead of after the
                     * round trip: on a slow connection the message used to
                     * vanish for a second. Attachments still wait for the
                     * server, because their preview is the real file. */
                    char pending_id[32] = "";
                    if (state_add_pending_message(cid, g_composer,
                                                  g_reply_author, pending_id,
                                                  sizeof pending_id))
                        discord_send_pending(cid, g_composer,
                                             g_reply_to[0] ? g_reply_to : NULL,
                                             pending_id);
                    else if (g_reply_to[0])
                        discord_send_reply(cid, g_composer, g_reply_to);
                    else
                        discord_send_message(cid, g_composer);
                }
                g_composer[0] = '\0';
                tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
                g_reply_to[0] = '\0';
                g_reply_author[0] = '\0';
                attach_clear();
                g_emoji_open = false;
            }
        }
    }
    if (g_submit_requested && !g_app.connecting && !g_app.logged_in) {
        g_submit_requested = false;
        /* Record what is about to be submitted, and let --self-test stop
         * there instead of dialling Discord. */
        g_last_login.mode = g_app.needs_mfa ? 2 : (g_login_mode == 0 ? 0 : 1);
        str_cpy(g_last_login.email, sizeof g_last_login.email,
                g_login_mode == 0 ? "" : g_email_input);
        str_cpy(g_last_login.secret, sizeof g_last_login.secret,
                g_login_mode == 0 ? g_token_input : g_password_input);
        if (g_login_capture) return;
        if (g_app.needs_mfa) {
            discord_login_credentials(g_email_input, g_password_input, g_mfa_input);
        } else if (g_login_mode == 0) {
            if (g_token_input[0]) discord_login_token(g_token_input);
        } else if (g_email_input[0] && g_password_input[0]) {
            discord_login_credentials(g_email_input, g_password_input, NULL);
        }
    }
}

/* ---- frame --------------------------------------------------------------- */

/* Custom emoji pictures are fetched through the same cache as avatars. The
 * emoji module only asks; it never owns a socket or a lock of its own. */
static bool emoji_image_provider(const char *url, EmojiPixels *out) {
    ImageId id = image_request(url);
    if (id <= 0) return false;
    int w = 0, h = 0;
    const unsigned char *px = image_pixels(id, &w, &h);
    if (!px || w <= 0 || h <= 0) return false;
    out->rgba = px;
    out->w = w;
    out->h = h;
    return true;
}

bool ui_init(Platform *p) {
    g_pl = p;
    image_init();
    emoji_set_image_provider(emoji_image_provider);
    /* Order matters: the palette from --theme / CLAYCORD_THEME wins, otherwise
     * the one last picked in the settings sheet is restored. Either way the
     * first frame is already the right colour - no fade on startup. */
    theme_set(NULL);
    if (!theme_is_explicit())
        theme_load_preference();
    theme_advance(1.0f);

    profiles_reload();
    g_scroll_count = 0;
    prefs_load();
    prefs_gifs_load();

    scroll_track(CLAY_ID("Messages"));
    scroll_track(CLAY_ID("ChannelScroll"));
    scroll_track(CLAY_ID("GuildScroll"));
    md_arena_init(&g_md_arena, g_md_mem, sizeof g_md_mem);
    g_scale = g_scale_override > 0.0f ? g_scale_override
                                      : scale_for_height(p->height);

    if (!font_init()) return false;

    uint32_t need = Clay_MinMemorySize();
    g_clay_mem = malloc(need);
    if (!g_clay_mem) return false;
    Clay_Arena arena = Clay_CreateArenaWithCapacityAndMemory(need, g_clay_mem);
    Clay_Initialize(arena, (Clay_Dimensions){(float)p->width, (float)p->height},
                    (Clay_ErrorHandler){clay_error});
    Clay_SetMeasureTextFunction(render_measure_text, NULL);

    /* Testing aid: prefill the token so a long value can be screenshotted. */
    const char *prefill = getenv("CLAYCORD_PREFILL_TOKEN");
    if (prefill && prefill[0]) {
        str_cpy(g_token_input, sizeof g_token_input, prefill);
        tf_sync(&g_tf_token, g_token_input, TOKEN_MAX);
    }
    /* Screenshot/testing hook: open the appearance sheet without a click. */
    const char *switch_theme = getenv("CLAYCORD_UI_THEME_SWITCH");
    if (switch_theme && switch_theme[0]) {
        str_cpy(g_test_theme, sizeof g_test_theme, switch_theme);
        fprintf(stderr, "claycord: theme switch scheduled -> %s\n", g_test_theme);
    }

    const char *wheel = getenv("CLAYCORD_UI_WHEEL");
    if (wheel && wheel[0]) g_test_wheel = (float)atof(wheel);
    /* How many frames the injected wheel keeps turning; the paging test keeps
     * scrolling up long enough for a page to arrive, land, and be asked for
     * again. */
    const char *wheel_n = getenv("CLAYCORD_UI_WHEEL_FRAMES");
    if (wheel_n && wheel_n[0]) {
        g_test_wheel_limit = atoi(wheel_n);
        if (g_test_wheel_limit <= 0) g_test_wheel_limit = 1;
    }

    const char *sheet = getenv("CLAYCORD_UI_SETTINGS");
    if (sheet && sheet[0] && sheet[0] != '0') g_settings_open = true;

    const char *picker = getenv("CLAYCORD_UI_RENDERER");
    if (picker && picker[0] && picker[0] != '0') {
        str_cpy(g_test_renderer, sizeof g_test_renderer, picker);
        g_settings_open = true;
    }

    /* Screenshot/testing hook: open the emoji picker without a click. */
    const char *emoji_env = getenv("CLAYCORD_UI_EMOJI");
    if (emoji_env && emoji_env[0] && emoji_env[0] != '0') g_emoji_open = true;

    const char *ctx_env = getenv("CLAYCORD_UI_CTX");
    if (ctx_env && ctx_env[0] && ctx_env[0] != '0')
        g_test_menu = ctx_env[0] == '2' ? 3 : ctx_env[0] == '3' ? 5 : 1;
    const char *card_env = getenv("CLAYCORD_UI_CARD");
    if (card_env && card_env[0] && card_env[0] != '0') g_test_menu = 2;
    /* Press the first reaction chip that is on screen: the toggle, end to end. */
    const char *react_env = getenv("CLAYCORD_UI_REACT");
    if (react_env && react_env[0] && react_env[0] != '0') g_test_menu = 6;

    /* Screenshot/testing hooks: attach files (colon separated) and open the
     * picture preview, so the composer's chips and the overlay can be captured
     * without a mouse. */
    const char *attach_env = getenv("CLAYCORD_UI_ATTACH");
    if (attach_env && attach_env[0]) {
        char list[1024];
        str_cpy(list, sizeof list, attach_env);
        char *save = NULL;
        for (char *one = strtok_r(list, ":", &save); one; one = strtok_r(NULL, ":", &save))
            attach_add(one);
        fprintf(stderr, "claycord: %d file(s) attached from CLAYCORD_UI_ATTACH\n",
                g_attach_count);
    }
    /* Screenshot/testing hook: put text in the composer and send it, on the
     * first frame after login. Exercises the same path Enter takes. */
    const char *send_env = getenv("CLAYCORD_UI_SEND");
    if (send_env && send_env[0]) {
        str_cpy(g_test_send, sizeof g_test_send, send_env);
        const char *dm_env = getenv("CLAYCORD_UI_SEND_DM");
        g_test_send_dm = dm_env && dm_env[0] && dm_env[0] != '0';
        fprintf(stderr, "claycord: will send '%s' after login%s\n", g_test_send,
                g_test_send_dm ? " (in a direct message)" : "");
    }
    /* Screenshot hook: CLAYCORD_UI_PENDING=text puts a pending (not yet sent)
     * message in the open channel, so the greyed-out row can be captured. */
    const char *pending_env = getenv("CLAYCORD_UI_PENDING");
    if (pending_env && pending_env[0] && pending_env[0] != '0') g_test_pending = 1;

    /* Screenshot hook: CLAYCORD_UI_COMPOSER=text fills the input, which is how
     * a right-to-left sentence is captured without a keyboard. */
    const char *composer_env = getenv("CLAYCORD_UI_COMPOSER");
    if (composer_env && composer_env[0]) {
        str_cpy(g_composer, sizeof g_composer, composer_env);
        tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
        g_focus = F_COMPOSER;
    }

    const char *preview_env = getenv("CLAYCORD_UI_PREVIEW");
    if (preview_env && preview_env[0] && preview_env[0] != '0') {
        if (preview_env[0] == '1') {
            if (g_attach_count > 0)
                preview_open_local(g_attach[0]);
        } else {
            preview_open_local(preview_env);
        }
    }

    g_focus = F_TOKEN;
    return true;
}

void ui_shutdown(void) {
    for (int i = 0; i < g_attach_count; i++)
        if (attach_is_temp(g_attach[i])) remove(g_attach[i]);
    g_attach_count = 0;
    image_shutdown();
    free(g_clay_mem);
    g_clay_mem = NULL;
    free(g_reveal_from);
    g_reveal_from = NULL;
    g_reveal_cap = 0;
    g_reveal_active = false;
    free(g_strpool);
    g_strpool = NULL;
    g_strpool_cap = g_strpool_used = 0;
}

/* One history step per frame, after the layout: boxes for the rows are fresh,
 * which is what makes the anchor correction exact. */
static void history_step(void) {
    char cid[32];
    state_selected_channel_id(cid, sizeof cid);

    if (strcmp(cid, g_hist_channel) != 0) {
        /* Different conversation: forget the page that was in flight for the
         * old one. */
        str_cpy(g_hist_channel, sizeof g_hist_channel, cid);
        g_older_pending = false;
        g_anchor_wait = false;
    }
    if (!cid[0] || !g_app.logged_in || !discord_running()) {
        g_older_pending = false;
        g_anchor_wait = false;
        return;
    }

    size_t count = state_selected_message_count();

    /* One page at a time: while one is in flight nothing else happens, so a
     * fast scroll cannot ask for the same page twice. */
    if (g_older_pending) {
        if (count > g_older_count) {
            g_older_pending = false;
            g_anchor_wait = true;      /* pin the view next frame */
            g_older_since = g_time;
        } else if (g_time - g_older_since > 4.0) {
            fprintf(stderr, "claycord: history: no page for %s after 4s, stopping\n",
                    cid);
            g_older_pending = false;
        }
        return;
    }

    /* The page has landed: the rows above the anchor grew by some height, so
     * move the scroll offset by the same amount and the anchor stays where the
     * reader left it. */
    if (g_anchor_wait) {
        /* Everything that arrived is above what is on screen, so the view has
         * to move down by exactly the height the list grew. Rows are only built
         * for what is visible, so measuring the content is the reliable way. */
        float delta = 0.0f;
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(CLAY_ID("Messages"));
        if (d.found) delta = d.contentDimensions.height - g_older_content_h;
        if (delta > 0.0f) scroll_shift(CLAY_ID("Messages"), -delta);
        fprintf(stderr, "claycord: history: kept the view (shifted %.0f px, "
                        "%zu -> %zu messages)\n", -delta, g_older_count, count);
        g_older_count = count;
        g_anchor_wait = false;
        return;                        /* let the shift settle for a frame */
    }

    /* Long sessions used to keep every message they had ever seen. Once the
     * list is at the bottom the rows above are off-screen, so the model can
     * drop the oldest of them; scrolling back re-fetches the page (the cursor
     * is the oldest message still held). */
    {
        Clay_ScrollContainerData d = Clay_GetScrollContainerData(CLAY_ID("Messages"));
        Clay_ElementData box = Clay_GetElementData(CLAY_ID("Messages"));
        bool at_bottom = false;
        if (d.found && box.found) {
            float span = d.contentDimensions.height - box.boundingBox.height;
            at_bottom = span <= 0.0f ||
                        scroll_value(CLAY_ID("Messages")) <= -span + ui_f(24);
        }
        if (at_bottom) state_trim_messages(cid, 400);
        /* And across the whole app: a session that has opened fifty channels
         * should not hold fifty histories. Dropping from the channels that are
         * not being read keeps the model at a few thousand rows whatever the
         * session does. */
        if (state_total_message_count() > 3000) state_trim_total_messages(3000);
    }

    /* Ask for more *before* the reader reaches the top: waiting until the
     * list hits the endpoint meant a page of history always arrived after the
     * scroll had already stopped, which is what made going back feel like
     * bumping into the end. A page is fetched when the top is within a screen
     * of the viewport, so it is usually already there. */
    if (state_history_end(cid)) return;
    if (!scroll_ready(CLAY_ID("Messages"))) return;   /* not laid out yet */
    float look_ahead = (float)g_pl->height * 0.9f;
    if (look_ahead < ui_f(320)) look_ahead = ui_f(320);
    if (scroll_value(CLAY_ID("Messages")) < -look_ahead) return;  /* mid-page */

    char oldest[32];
    if (!state_selected_oldest_message_id(oldest, sizeof oldest)) return;

    Clay_ScrollContainerData d = Clay_GetScrollContainerData(CLAY_ID("Messages"));
    g_older_content_h = d.found ? d.contentDimensions.height : 0.0f;

    g_older_pending = true;
    g_older_since = g_time;
    g_older_count = count;
    fprintf(stderr, "claycord: history: loading older messages before %s in %s\n",
            oldest, cid);
    discord_fetch_older(cid, oldest);
}

/* When the open server changes, make sure its tile is in the rail's window -
 * Alt+Left/Right walks the whole list, and a highlight you cannot see is not a
 * highlight. Only on a change, so a deliberate scroll is never undone. */
static int g_rail_revealed = -1;
static void rail_reveal_selected(void) {
    int sel = state_selected_guild();
    if (sel == g_rail_revealed) return;
    Clay_ElementData view = Clay_GetElementData(CLAY_ID("GuildScroll"));
    if (!view.found) return;
    for (int k = 0; k < g_rail_display_count; k++) {
        if (g_rail_display[k] != sel) continue;
        Clay_ElementData t = Clay_GetElementData(
            Clay_GetElementIdWithIndex(CLAY_STRING("RailTile"), (uint32_t)k));
        if (!t.found) return;
        float view_top = view.boundingBox.y;
        float view_bottom = view_top + view.boundingBox.height;
        float top = t.boundingBox.y;
        float bottom = top + t.boundingBox.height;
        if (top < view_top) scroll_shift(CLAY_ID("GuildScroll"), view_top - top);
        else if (bottom > view_bottom)
            scroll_shift(CLAY_ID("GuildScroll"), view_bottom - bottom);
        g_rail_revealed = sel;
        return;
    }
}

static void cache_boxes(void) {
    Clay_ElementData d;
    d = Clay_GetElementData(CLAY_ID("token_field"));
    g_box_token = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("email_field"));
    g_box_email = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("pass_field"));
    g_box_pass = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("mfa_field"));
    g_box_mfa = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("composer_field"));
    g_box_composer = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("CtxMenu"));
    g_box_ctx = (FieldBox){d.boundingBox, d.found};
    d = Clay_GetElementData(CLAY_ID("ProfileCard"));
    g_box_pc = (FieldBox){d.boundingBox, d.found};
}

static void draw_fields(void) {
    Surface s = platform_surface(g_pl);
    int px = (int)ui_f(15);
    Color fg = color(T_TEXT_NORMAL);
    Color sel = color(T_ACCENT_SOFT);

    FieldSpec specs[4] = {
        {"Token", &g_tf_token, g_token_input, TOKEN_MAX, F_TOKEN, false, CLAY_ID("token_field")},
        {"Email", &g_tf_email, g_email_input, 256, F_EMAIL, false, CLAY_ID("email_field")},
        {"Password", &g_tf_pass, g_password_input, 256, F_PASS, true, CLAY_ID("pass_field")},
        {"2FA code", &g_tf_mfa, g_mfa_input, 32, F_MFA, false, CLAY_ID("mfa_field")},
    };
    const FieldBox *boxes[4] = {&g_box_token, &g_box_email, &g_box_pass, &g_box_mfa};
    float dim = scrim_dim();
    Color fg_d = dim_color(fg, dim);
    Color sel_d = dim_color(sel, dim);
    Color bright_d = dim_color(color(T_TEXT_BRIGHT), dim);
    for (int i = 0; i < 4; i++) {
        if (!boxes[i]->found) continue;
        if (panel_covers(&boxes[i]->box)) continue;
        draw_field(&specs[i], boxes[i], fg_d, sel_d, bright_d, px);
    }
    (void)s;

    if (g_box_composer.found && !panel_covers(&g_box_composer.box)) {
        /* The composer draws its own hint when empty. */
        FieldSpec spec = {"Message", &g_tf_composer, g_composer, CONTENT_MAX,
                          F_COMPOSER, false, CLAY_ID("composer_field")};
        /* The placeholder is what makes the box a box: show it whenever there
         * is nothing typed, focused or not (the caret is drawn on top of it,
         * the way every chat client does it). */
        if (!g_composer[0]) {
            Surface surf = platform_surface(g_pl);
            float pad = ui_f(12);
            gfx_scissor_push((int)(g_box_composer.box.x + pad),
                             (int)g_box_composer.box.y,
                             (int)(g_box_composer.box.width - pad * 2),
                             (int)g_box_composer.box.height);
            float baseline = g_box_composer.box.y +
                             (g_box_composer.box.height + font_ascent(px) -
                              font_descent(px)) * 0.5f;
            char hint[USERNAME_MAX + 16];
            /* @Name or @handle, whichever the settings sheet asks for, so the
             * composer and the header above it never disagree. */
            char cname[USERNAME_MAX] = "";
            char chandle[USERNAME_MAX] = "";
            state_selected_channel_name(cname, sizeof cname);
            state_selected_channel_username(chandle, sizeof chandle);
            int ctype = state_selected_channel_type();
            bool dm_chat = (ctype == 1 || ctype == 3);
            const char *shown = dm_chat ? prefs_person_name(cname, chandle) : cname;
            if (shown[0])
                snprintf(hint, sizeof hint, "Message %s%s", dm_chat ? "@" : "#",
                         shown);
            else
                snprintf(hint, sizeof hint, "Message");
            font_draw(&surf, g_box_composer.box.x + pad, baseline, px,
                      dim_color(color(T_TEXT_MUTED), dim), hint, -1);
            gfx_scissor_pop();
        }
        /* Text, selection and the blinking caret. On an empty box this only
         * draws the caret, over the placeholder. */
        draw_field(&spec, &g_box_composer, fg_d, sel_d, bright_d, px);
    }
}

/* Blit the avatars and icons into the boxes Clay laid out for them. Runs after
 * render_clay(), so an image covers its placeholder; the scroll containers'
 * boxes are re-used as scissor rectangles so a message avatar cannot paint over
 * the channel header. */
/* True while a window-covering overlay is up: the settings sheet and the
 * picture preview both own the whole window, so nothing behind them belongs on
 * screen. */
/* How much of a dimming scrim sits over the window right now, 0..1. Anything
 * painted after Clay (pictures, message text, the fields) is *behind* that
 * scrim, so it has to be darkened by the same amount - per pixel, inside its
 * own shape. Dimming a picture by painting a black box over its bounding
 * rectangle is what made every round avatar look broken while a modal was up. */
static float scrim_dim(void) {
    return scrim_open() ? (float)PREVIEW_SCRIM_ALPHA / 255.0f : 0.0f;
}

static Color dim_color(Color c, float dim) {
    if (dim <= 0.0f) return c;
    float keep = 1.0f - (dim > 1.0f ? 1.0f : dim);
    c.r = (unsigned char)((float)c.r * keep);
    c.g = (unsigned char)((float)c.g * keep);
    c.b = (unsigned char)((float)c.b * keep);
    return c;
}

static bool scrim_open(void) {
    /* The profile card counts too: it is a modal with a dimmed backdrop now,
     * and a message body painted over that backdrop at full brightness reads
     * as if the text floated in front of the card. */
    return g_settings_open || g_pc_open || g_preview[0] != '\0' ||
           g_preview_url[0] != '\0';
}

/* The context menu and the profile card are Clay elements, so they are drawn
 * before the picture and Markdown passes that paint into the same frame
 * afterwards. Without this, the message body under an open menu is painted on
 * top of it and the menu reads as a jumble of two texts. */
/* Every floating panel that is up, as a rectangle: the context menu, the
 * profile card, the settings panel, the emoji picker and the composer's menu.
 * These are all painted by Clay while the picture and Markdown passes run
 * afterwards, so anything they cover has to be left out of those passes - text
 * bleeding through the emoji drawer was the same bug as avatars vanishing
 * behind a modal, seen from the other side. */
static int open_panels(Clay_BoundingBox *out, int max) {
    int n = 0;
    static Clay_ElementData d;
    if (g_settings_open) {
        d = Clay_GetElementData(CLAY_ID("SettingsPanel"));
        if (d.found && n < max) out[n++] = d.boundingBox;
    }
    if (g_pc_open && g_box_pc.found && n < max) out[n++] = g_box_pc.box;
    if (g_ctx_open && g_box_ctx.found && n < max) out[n++] = g_box_ctx.box;
    if (g_emoji_open) {
        d = Clay_GetElementData(CLAY_ID("EmojiPicker"));
        if (d.found && n < max) out[n++] = d.boundingBox;
    }
    if (g_comp_menu_open) {
        d = Clay_GetElementData(CLAY_ID("ComposerMenu"));
        if (d.found && n < max) out[n++] = d.boundingBox;
    }
    return n;
}

static bool boxes_overlap(const Clay_BoundingBox *a, const Clay_BoundingBox *b) {
    return a->x < b->x + b->width && a->x + a->width > b->x &&
           a->y < b->y + b->height && a->y + a->height > b->y;
}

/* True when the box is inside the opaque part of an open panel. */
static bool panel_covers(const Clay_BoundingBox *box) {
    if (!box) return false;
    Clay_BoundingBox panels[5];
    int n = open_panels(panels, 5);
    for (int i = 0; i < n; i++)
        if (boxes_overlap(box, &panels[i])) return true;
    return false;
}

/* ---- scaled pictures -----------------------------------------------------
 * A still picture is laid out at the same size every frame, and resampling it
 * (bilinear, four source pixels per output pixel) sixty times a second was the
 * most expensive thing in the CPU renderer: a full-window lightbox cost 25 ms a
 * frame, so the window could not hold 60 fps and burned a core doing it. The
 * scaled copy is kept, keyed by the picture, its frame and its size, and the
 * per-frame cost becomes a straight copy. Animated GIFs miss the cache by
 * design - their frame is part of the key. */
#define SCALED_MAX 64
#define SCALED_BUDGET (32u * 1024u * 1024u)

typedef struct {
    ImageId image;
    int frame;
    int w, h;
    const unsigned char *src;   /* the picture the copy came from */
    int src_w, src_h;
    unsigned char src_first[4], src_last[4];   /* guard against a reused slot */
    unsigned char *px;
    unsigned long used;
} ScaledPic;

static ScaledPic g_scaled[SCALED_MAX];
static unsigned long g_scaled_clock;
static size_t g_scaled_bytes;

static void scaled_clear(void) {
    for (int i = 0; i < SCALED_MAX; i++) {
        free(g_scaled[i].px);
        memset(&g_scaled[i], 0, sizeof g_scaled[i]);
    }
    g_scaled_bytes = 0;
}

/* One slot for this (picture, frame, size), scaling it on the first ask. */
static const unsigned char *scaled_get(ImageId image, int frame, int cw, int ch,
                                       const unsigned char *src, int sw, int sh,
                                       float radius) {
    if (!src || cw <= 0 || ch <= 0 || sw <= 0 || sh <= 0) return NULL;
    size_t need = (size_t)cw * (size_t)ch * 4u;
    unsigned long now = ++g_scaled_clock;
    const unsigned char src_first[4] = {src[0], src[1], src[2], src[3]};
    const unsigned char *tail = src + ((size_t)sw * (size_t)sh - 1u) * 4u;
    const unsigned char src_last[4] = {tail[0], tail[1], tail[2], tail[3]};

    int victim = -1;
    for (int i = 0; i < SCALED_MAX; i++) {
        ScaledPic *s = &g_scaled[i];
        if (s->px && s->image == image && s->frame == frame && s->w == cw &&
            s->h == ch && s->src == src && s->src_w == sw && s->src_h == sh &&
            memcmp(s->src_first, src_first, 4) == 0 &&
            memcmp(s->src_last, src_last, 4) == 0) {
            s->used = now;
            return s->px;
        }
        if (!s->px) {
            if (victim < 0) victim = i;
        } else if (victim >= 0 && s->used < g_scaled[victim].used) {
            victim = i;
        } else if (victim < 0) {
            victim = i;
        }
    }
    /* Full: drop the least recently used copy that was not used this frame. */
    if (victim < 0) return NULL;
    if (g_scaled[victim].px && g_scaled[victim].used == now) return NULL;

    while (g_scaled_bytes + need > SCALED_BUDGET) {
        int oldest = -1;
        for (int i = 0; i < SCALED_MAX; i++) {
            if (!g_scaled[i].px || g_scaled[i].used == now) continue;
            if (oldest < 0 || g_scaled[i].used < g_scaled[oldest].used) oldest = i;
        }
        if (oldest < 0) break;
        g_scaled_bytes -= (size_t)g_scaled[oldest].w * (size_t)g_scaled[oldest].h * 4u;
        free(g_scaled[oldest].px);
        memset(&g_scaled[oldest], 0, sizeof g_scaled[oldest]);
        if (oldest == victim) victim = -1;
    }
    if (victim < 0) {
        for (int i = 0; i < SCALED_MAX; i++)
            if (!g_scaled[i].px) { victim = i; break; }
        if (victim < 0) return NULL;
    }

    unsigned char *buf = malloc(need);
    if (!buf) return NULL;
    ScaledPic *s = &g_scaled[victim];
    if (s->px) g_scaled_bytes -= (size_t)s->w * (size_t)s->h * 4u;
    Surface tmp = {.px = buf, .w = cw, .h = ch, .pitch = cw * 4};
    memset(buf, 0, need);
    int depth = gfx_scissor_suspend();
    gfx_image(&tmp, 0.0f, 0.0f, (float)cw, (float)ch, src, sw, sh, radius);
    gfx_scissor_restore(depth);

    s->image = image;
    s->frame = frame;
    s->w = cw;
    s->h = ch;
    s->src = src;
    s->src_w = sw;
    s->src_h = sh;
    memcpy(s->src_first, src_first, 4);
    memcpy(s->src_last, src_last, 4);
    s->px = buf;
    s->used = now;
    g_scaled_bytes += need;
    return s->px;
}

static void draw_images(void) {
    if (g_img_count == 0) return;
    Surface surf = platform_surface(g_pl);

    Clay_ElementData sidebar = Clay_GetElementData(CLAY_ID("ChannelScroll"));
    Clay_ElementData messages = Clay_GetElementData(CLAY_ID("Messages"));

    for (int i = 0; i < g_img_count; i++) {
        if (!g_img[i].url[0] && !g_img[i].path[0]) continue;
        Clay_ElementData d = Clay_GetElementData(g_img[i].id);
        if (!d.found) continue;
        /* Every modal here dims the window rather than replacing it: the
         * settings sheet, the profile card and the lightbox all let the panes
         * behind them show through. So the pictures keep being painted, and
         * each one that is *behind* the scrim gets the scrim put back over its
         * own box. Only the modal's opaque panel hides what is under it. */
        if (!g_img[i].top && panel_covers(&d.boundingBox)) continue;
        float dim = g_img[i].top ? 0.0f : scrim_dim();

        ImageId id = g_img[i].path[0]
                         ? image_load_file(g_img[i].path)
                         : (g_img[i].inline_max_w > 0
                                ? image_request_scaled(g_img[i].url,
                                                       g_img[i].inline_max_w)
                                : image_request(g_img[i].url));

        /* Animated GIFs pick their frame from the wall clock, so every copy of
         * the same picture is in step. Still images ask for frame 0. */
        int frame = id > 0 ? image_frame_at(id, platform_time() * 1000.0) : 0;
        int w = 0, h = 0;
        const unsigned char *px =
            id > 0 ? image_frame_pixels(id, frame, &w, &h) : NULL;
        if (!px) continue;

        bool clipped = false;
        if (g_img[i].clip == IMG_CLIP_SIDEBAR && sidebar.found) {
            gfx_scissor_push((int)floorf(sidebar.boundingBox.x),
                             (int)floorf(sidebar.boundingBox.y),
                             (int)ceilf(sidebar.boundingBox.width),
                             (int)ceilf(sidebar.boundingBox.height));
            clipped = true;
        } else if (g_img[i].clip == IMG_CLIP_MESSAGES && messages.found) {
            gfx_scissor_push((int)floorf(messages.boundingBox.x),
                             (int)floorf(messages.boundingBox.y),
                             (int)ceilf(messages.boundingBox.width),
                             (int)ceilf(messages.boundingBox.height));
            clipped = true;
        }

        /* Message pictures letterbox inside their slot (the slot follows the
         * attachment's aspect ratio when Discord reported it). */
        float dx = d.boundingBox.x, dy = d.boundingBox.y;
        float dw = d.boundingBox.width, dh = d.boundingBox.height;
        if (g_img[i].fit && w > 0 && h > 0) {
            float sc = dw / (float)w;
            if (dh / (float)h < sc) sc = dh / (float)h;
            float fw = (float)w * sc, fh = (float)h * sc;
            dx += (dw - fw) * 0.5f;
            dy += (dh - fh) * 0.5f;
            dw = fw;
            dh = fh;
        }
        float radius = g_img[i].radius < 0.0f
                           ? d.boundingBox.width * 0.5f
                           : g_img[i].radius;

        /* Keep the loop ticking only for animated GIFs that are actually in
         * the message viewport. */
        if (frame > 0 || (id > 0 && image_frame_count(id) > 1)) {
            bool on_screen = true;
            if (messages.found && g_img[i].clip == IMG_CLIP_MESSAGES) {
                on_screen =
                    d.boundingBox.x + d.boundingBox.width > messages.boundingBox.x &&
                    d.boundingBox.x < messages.boundingBox.x + messages.boundingBox.width &&
                    d.boundingBox.y + d.boundingBox.height > messages.boundingBox.y &&
                    d.boundingBox.y < messages.boundingBox.y + messages.boundingBox.height;
            }
            if (on_screen) g_anim_visible = true;
        }

        /* Pictures are painted after Clay, so one that belongs *behind* an open
         * scrim is darkened as it is drawn - inside its own circle or rounded
         * corners, not over its square box. */
        int cw = (int)(dw + 0.5f), chh = (int)(dh + 0.5f);
        /* Half a pixel of layout never shows, and taking it as a whole-pixel box
         * is what lets the blit be a copy instead of a resample. */
        const unsigned char *cached = dim == 0.0f && cw > 0 && chh > 0
            ? scaled_get(id, frame, cw, chh, px, w, h, radius)
            : NULL;
        if (cached) {
            /* The copy already carries the rounding, so it is blitted square. */
            gfx_image_dim(&surf, floorf(dx + 0.5f), floorf(dy + 0.5f),
                          (float)cw, (float)chh, cached, cw, chh, 0.0f, 0.0f);
        } else {
            gfx_image_dim(&surf, dx, dy, dw, dh, px, w, h, radius, dim);
        }
        if (clipped) gfx_scissor_pop();
    }
}

/* Paint the Markdown bodies reserved by md_block() into the boxes Clay laid
 * out for them. Runs after render_clay(), clipped to the message viewport for
 * the same reason avatars are. */
static void draw_markdown(void) {
    if (g_md_count == 0) return;
    Surface surf = platform_surface(g_pl);
    Clay_ElementData messages = Clay_GetElementData(CLAY_ID("Messages"));
    bool clipped = false;
    if (messages.found) {
        gfx_scissor_push((int)floorf(messages.boundingBox.x),
                         (int)floorf(messages.boundingBox.y),
                         (int)ceilf(messages.boundingBox.width),
                         (int)ceilf(messages.boundingBox.height));
        clipped = true;
    }
    float dim = scrim_dim();
    MdColors colors = md_theme_colors();
    MdColors grey = md_theme_colors();
    grey.text = color(T_TEXT_MUTED);
    grey.code_text = color(T_TEXT_MUTED);
    grey.spoiler = color(T_TEXT_MUTED);
    /* Behind a scrim the text is dimmed, not skipped: an empty pane behind a
     * modal reads as a broken window. An opaque panel still hides it. */
    if (dim > 0.0f) {
        md_dim_colors(&colors, dim);
        md_dim_colors(&grey, dim);
    }
    for (int i = 0; i < g_md_count; i++) {
        Clay_ElementData d = Clay_GetElementData(g_md[i].id);
        if (!d.found) continue;
        if (panel_covers(&d.boundingBox)) continue;
        md_draw(g_md[i].text, &surf, d.boundingBox.x, d.boundingBox.y,
                g_md[i].muted ? &grey : &colors);
    }
    if (clipped) gfx_scissor_pop();
}

/* Paint the big emoji reserved by big_emoji_row(). Same rule as the pictures:
 * after Clay, clipped to the conversation, and skipped under a menu. */
static void draw_big_emoji(void) {
    if (g_big_emoji_count == 0) return;
    Surface surf = platform_surface(g_pl);
    Clay_ElementData messages = Clay_GetElementData(CLAY_ID("Messages"));
    bool clipped = false;
    if (messages.found) {
        gfx_scissor_push((int)floorf(messages.boundingBox.x),
                         (int)floorf(messages.boundingBox.y),
                         (int)ceilf(messages.boundingBox.width),
                         (int)ceilf(messages.boundingBox.height));
        clipped = true;
    }
    float dim = scrim_dim();
    for (int i = 0; i < g_big_emoji_count; i++) {
        Clay_ElementData d = Clay_GetElementData(g_big_emoji[i].id);
        if (!d.found) continue;
        if (panel_covers(&d.boundingBox)) continue;
        EmojiPixels ep;
        if (!emoji_pixels(g_big_emoji[i].cp, g_big_emoji[i].px, &ep)) continue;
        float bx = d.boundingBox.x, by = d.boundingBox.y;
        float bw = d.boundingBox.width, bh = d.boundingBox.height;
        float side = bw < bh ? bw : bh;
        gfx_image_dim(&surf, bx + (bw - side) * 0.5f, by + (bh - side) * 0.5f,
                      side, side, ep.rgba, ep.w, ep.h, 0.0f, dim);
    }
    if (clipped) gfx_scissor_pop();
}

/* Copy the frame currently on screen (the palette being left) and start the
 * circle from the setting that was clicked. */
static bool reveal_begin(Platform *p) {
    Surface s = platform_surface(p);
    if (!s.px || s.w <= 0 || s.h <= 0 || s.pitch <= 0) return false;
    size_t need = (size_t)s.w * 4u * (size_t)s.h;
    if (need != g_reveal_cap) {
        unsigned char *nb = realloc(g_reveal_from, need);
        if (!nb) return false;
        g_reveal_from = nb;
        g_reveal_cap = need;
    }
    for (int y = 0; y < s.h; y++)
        memcpy(g_reveal_from + (size_t)y * (size_t)s.w * 4u,
               s.px + (size_t)y * (size_t)s.pitch, (size_t)s.w * 4u);
    g_reveal_w = s.w;
    g_reveal_h = s.h;
    if (!(g_reveal_ox >= 0.0f && g_reveal_oy >= 0.0f &&
          g_reveal_ox < (float)s.w && g_reveal_oy < (float)s.h)) {
        g_reveal_ox = (float)s.w * 0.5f;
        g_reveal_oy = (float)s.h * 0.42f;
    }
    g_reveal_t = 0.0f;
    g_reveal_active = true;
    theme_complete_transition();
    return true;
}

/* Composite the old frame back outside a growing circle. The edge is feathered
 * over a few dozen pixels so it reads as light spreading, not a hard wipe. */
static void reveal_composite(Surface *s, float dt) {
    if (!g_reveal_active || !g_reveal_from) return;
    if (!s || s->w != g_reveal_w || s->h != g_reveal_h) {
        g_reveal_active = false;  /* resized mid-animation: show the new frame */
        return;
    }
    g_reveal_t += dt / REVEAL_SECONDS;
    if (g_reveal_t > 1.0f) g_reveal_t = 1.0f;
    float e = 1.0f - powf(1.0f - g_reveal_t, 3.0f);

    float maxd = 0.0f;
    const float cx[4] = {0.0f, (float)s->w, 0.0f, (float)s->w};
    const float cy[4] = {0.0f, 0.0f, (float)s->h, (float)s->h};
    for (int i = 0; i < 4; i++) {
        float dx = cx[i] - g_reveal_ox, dy = cy[i] - g_reveal_oy;
        float d = dx * dx + dy * dy;
        if (d > maxd) maxd = d;
    }
    maxd = sqrtf(maxd);
    /* Grow past the farthest corner by one feather width, so the final frame
     * is entirely the new palette instead of leaving an old sliver in a corner. */
    float feather = maxd * 0.03f + 2.0f;
    float radius = e * (maxd + feather);
    float inner = radius - feather;
    float outer = radius + feather;
    float span = outer - inner;

    for (int y = 0; y < s->h; y++) {
        const unsigned char *old_row =
            g_reveal_from + (size_t)y * (size_t)s->w * 4u;
        unsigned char *new_row = s->px + (size_t)y * (size_t)s->pitch;
        float dy = (float)y - g_reveal_oy;
        for (int x = 0; x < s->w; x++) {
            float dx = (float)x - g_reveal_ox;
            float d = sqrtf(dx * dx + dy * dy);
            if (d <= inner) continue;            /* new palette shows here */
            unsigned char *np = new_row + (size_t)x * 4u;
            const unsigned char *op = old_row + (size_t)x * 4u;
            if (d >= outer) {                     /* old palette still here */
                memcpy(np, op, 4u);
                continue;
            }
            /* Feathered edge: 0 at the inner edge (new), 1 at the outer (old). */
            float k = (d - inner) / span;
            k = k * k * (3.0f - 2.0f * k);
            float keep = 1.0f - k;
            for (int c = 0; c < 4; c++)
                np[c] = (unsigned char)((float)np[c] * keep +
                                        (float)op[c] * (1.0f - keep) + 0.5f);
        }
    }
    if (g_reveal_t >= 1.0f) g_reveal_active = false;
}

/* Does this frame have anything to show?
 *
 * Drawing is not free: the layout runs, every glyph is composited and the frame
 * goes across to the GPU. A chat window that is sitting still does none of
 * that, so the loop asks first. Anything that can change the picture is
 * covered: input, a palette fade, a scroll that is still easing, a picture that
 * just arrived, any change to the model, and - as a floor - a redraw twice a
 * second so the text caret blinks and nothing can stay stale for long. */
bool ui_need_frame(Platform *p) {
    static unsigned long last_state, last_images;
    static float last_x = -1.0f, last_y = -1.0f;
    static int last_down;
    static unsigned long frames_since_draw;

    static int last_drop = -1;
    static int resize_hold;
    bool first = (last_state == 0 && last_images == 0 && frames_since_draw == 0);
    int drop = platform_drop_active(p) ? 1 : 0;
    /* A window that is being dragged larger needs more than one frame: the
     * server moves the old pixels into the new area (bit gravity) and a second
     * frame paints over the seam before the resize stream pauses. */
    if (p->resized) resize_hold = 3;
    bool resizing = resize_hold > 0;
    if (resizing) resize_hold--;
    bool input = resizing || drop != last_drop || p->mouse_pressed ||
                 p->mouse_released || p->right_pressed || p->mouse_down != last_down ||
                 p->mouse_x != last_x || p->mouse_y != last_y || p->wheel != 0.0f ||
                 p->text_len > 0 || p->resized || p->quit;
    for (int k = 0; k < PK_MAX && !input; k++)
        if (p->key_pressed[k]) input = true;

    last_x = p->mouse_x;
    last_y = p->mouse_y;
    last_down = p->mouse_down;
    last_drop = drop;

    bool animating = theme_transition_active() || g_reveal_active ||
                     g_spinner_visible || g_pop_busy;
    for (int i = 0; i < g_scroll_count; i++)
        if (g_scroll[i].value != g_scroll[i].target) animating = true;

    unsigned long st = state_version();
    unsigned long im = image_generation();
    bool changed = st != last_state || im != last_images;
    last_state = st;
    last_images = im;

    frames_since_draw++;
    if (first || input || animating || changed || g_anim_visible ||
        frames_since_draw >= 30) {
        frames_since_draw = 0;
        return true;
    }
    return false;
}

/* ---- image prefetch ------------------------------------------------------
 * Nearly every picture the client shows is the head of a CDN URL that the
 * transcript builds for a row. The cache is asked for one when the row is laid
 * out - but rows only exist while they are on screen, so a picture was
 * requested the first time it scrolled into view and arrived a frame or two
 * later, as a grey box. That is the "lazy image loading" that made a channel
 * feel slow to read.
 *
 * So the pictures of the open channel are requested the moment the channel
 * opens (and whenever the model changes), not when their row happens to be
 * built: the worker pool downloads them while the reader is still at the
 * bottom, and by the time the row is built the pixels are in the cache. The
 * request is a hash lookup after the first call, so re-running this is cheap.
 */
static unsigned long g_prefetch_version = (unsigned long)-1;

static void prefetch_message(const Message *m, void *userdata) {
    (void)userdata;
    if (m->author_avatar[0] && m->author_id[0]) {
        char url[320];
        snprintf(url, sizeof url, "%s/avatars/%s/%s.png?size=64",
                 DISCORD_CDN_BASE, m->author_id, m->author_avatar);
        image_request(url);
    }
    for (int i = 0; i < m->attachment_count; i++) {
        const Attachment *a = &m->attachments[i];
        if (!attachment_is_image(a) || !a->url[0]) continue;
        image_request_scaled(a->url, INLINE_IMAGE_MAX_W);
    }
    for (int i = 0; i < m->embed_count; i++)
        if (m->embeds[i].image_url[0])
            image_request_scaled(m->embeds[i].image_url, INLINE_IMAGE_MAX_W);
}

static void prefetch_channel_images(void) {
    unsigned long v = state_version();
    if (v == g_prefetch_version) return;
    g_prefetch_version = v;
    if (!g_app.logged_in) return;
    state_for_each_message(prefetch_message, NULL);
}

void ui_frame(Platform *p, float dt) {
    g_pl = p;
    g_time += dt;
    g_frame_no++;

    /* The profile card fades and slides in over 160 ms. Advanced here rather
     * than in the builder so the card animates at a steady rate whatever the
     * frame rate, and reaches 1 instead of jittering at the end. */
    if (g_pc_open && g_pc_anim < 1.0f) {
        g_pc_anim += dt * 6.25f;   /* 1 / 0.16 */
        if (g_pc_anim > 1.0f) g_pc_anim = 1.0f;
    }
    g_scale = g_scale_override > 0.0f ? g_scale_override
                                      : scale_for_height(p->height);

    /* A drag hovering the window: the frame and the "drop to attach" label.
     * The platform owns that state (XdndEnter/Position set it, Drop and Leave
     * clear it) and the UI only mirrors it - nothing used to write this flag,
     * so the hint it guards never appeared and a drag gave no sign that the
     * window would take the file. Logged out there is nowhere to put it. */
    g_drop_hint = g_app.logged_in && platform_drop_active(p);

    /* The context menu names a message in one channel; switching channel (or
     * guild) makes it point at nothing, so it goes away. */
    if (g_ctx_open && !g_ctx_image) {
        char cid[32] = "";
        state_selected_channel_id(cid, sizeof cid);
        if (strcmp(cid, g_ctx_channel) != 0) {
            g_ctx_open = false;
            g_ctx_image = false;
            g_ctx_reactions = false;
        }
    }

    prefetch_channel_images();

    if (p->mouse_pressed) g_mouse_down_prev = true;
    if (!p->mouse_down) g_mouse_down_prev = false;
    if (p->text_len) { g_saw_text = true; g_stat_chars += (unsigned)p->text_len; }
    for (int k = 0; k < PK_MAX; k++)
        if (p->key_pressed[k]) g_stat_keys++;

    if (g_test_pending && g_app.logged_in && ++g_test_pending_frame == 3) {
        char cid[32] = "", pid[32] = "";
        state_selected_channel_id(cid, sizeof cid);
        if (cid[0])
            state_add_pending_message(cid, "this one is on its way...", NULL,
                                      pid, sizeof pid);
    }

    /* The menus need a laid-out row, so the synthetic press waits for the
     * third frame; the sub-menus (the reaction row, the card's three dots) are
     * pressed a few frames later, once the first menu has a box. */
    if (g_test_menu && g_app.logged_in && g_msg_count > 0) {
        int frame = ++g_test_menu_frame;
        const MsgSlot *slot = &g_msg[g_msg_count - 1];
        Clay_ElementData row = Clay_GetElementData(slot->id);
        Clay_ElementData av = Clay_GetElementData(slot->avatar_id);
        if (frame == 3 && g_test_menu == 5) {
            /* Right click on the first picture that is on screen - the chip of
             * an attached file, with CLAYCORD_UI_ATTACH. */
            for (int i = 0; i < g_img_count; i++) {
                Clay_ElementData d = Clay_GetElementData(g_img[i].id);
                if (!d.found || !g_img[i].path[0]) continue;
                p->mouse_x = d.boundingBox.x + d.boundingBox.width * 0.5f;
                p->mouse_y = d.boundingBox.y + d.boundingBox.height * 0.5f;
                p->right_pressed = true;
                break;
            }
        } else if (frame == 3) {
            if ((g_test_menu == 1 || g_test_menu == 3) && row.found) {
                p->mouse_x = row.boundingBox.x + row.boundingBox.width * 0.5f;
                p->mouse_y = row.boundingBox.y + row.boundingBox.height * 0.5f;
                p->right_pressed = true;
            } else if (g_test_menu >= 2 && av.found) {
                p->mouse_x = av.boundingBox.x + av.boundingBox.width * 0.5f;
                p->mouse_y = av.boundingBox.y + av.boundingBox.height * 0.5f;
                p->mouse_pressed = true;
            }
        } else if (g_test_menu == 6) {
            /* Keep looking until a chip is on screen: the messages (and their
             * reactions) only arrive once the gateway has answered. */
            if (g_test_react_stage == 0 && g_react_slot_count > 0) {
                Clay_ElementData messages = Clay_GetElementData(CLAY_ID("Messages"));
                float floor_y = messages.found
                                    ? messages.boundingBox.y + messages.boundingBox.height
                                    : (float)p->height;
                int best = -1;
                float best_y = -1.0f;
                for (int i = 0; i < g_react_slot_count; i++) {
                    Clay_ElementData d = Clay_GetElementData(
                        Clay_GetElementIdWithIndex(CLAY_STRING("Reaction"), (uint32_t)i));
                    if (!d.found || d.boundingBox.y < 0.0f) continue;
                    if (d.boundingBox.y + d.boundingBox.height > floor_y) continue;
                    if (d.boundingBox.y > best_y) {
                        best_y = d.boundingBox.y;
                        best = i;
                    }
                }
                if (best >= 0) {
                    Clay_ElementData d = Clay_GetElementData(
                        Clay_GetElementIdWithIndex(CLAY_STRING("Reaction"), (uint32_t)best));
                    p->mouse_x = d.boundingBox.x + d.boundingBox.width * 0.5f;
                    p->mouse_y = d.boundingBox.y + d.boundingBox.height * 0.5f;
                    p->mouse_pressed = true;
                    p->mouse_down = true;
                    g_test_react_stage = 1;
                }
            } else if (g_test_react_stage == 1) {
                p->mouse_pressed = false;
                p->mouse_down = false;
                g_test_react_stage = 2;
            }
        } else if (frame >= 8 && frame <= 9 && g_test_menu == 3) {
            Clay_ElementData item = Clay_GetElementData(Clay_GetElementIdWithIndex(
                CLAY_STRING("CtxItem"), (uint32_t)ACT_CTX_REACT));
            if (item.found) {
                p->mouse_x = item.boundingBox.x + item.boundingBox.width * 0.5f;
                p->mouse_y = item.boundingBox.y + item.boundingBox.height * 0.5f;
                p->mouse_down = frame == 8;
                p->mouse_pressed = frame == 8;
            }
        }
    }

    /* The renderer row is pressed through the same path a click takes: the
     * action, the preference write and the note in the sheet. */
    if (g_test_renderer[0] && ++g_test_renderer_frame == 4) {
        g_pending_action = strcasecmp(g_test_renderer, "gpu") == 0
                               ? ACT_RENDERER_GPU : ACT_RENDERER_CPU;
        g_test_renderer[0] = '\0';
    }

    if (g_test_theme[0] && ++g_test_theme_frame == 3) {
        g_reveal_ox = (float)p->width * 0.5f;
        g_reveal_oy = (float)p->height * 0.5f;
        const char *resolved = theme_set(g_test_theme);
        fprintf(stderr, "claycord: theme -> %s (%s)\n", g_test_theme,
                resolved ? resolved : "?");
    }

    /* A palette switch is revealed as a growing circle. The surface still holds
     * the previous frame here (nothing has cleared it yet), which is exactly
     * the old palette we need to keep outside the circle. */
    if (theme_transition_active()) {
        g_reveal_active = false;
        reveal_begin(p);
    }
    theme_advance(dt);

    Clay_SetLayoutDimensions((Clay_Dimensions){(float)p->width, (float)p->height});

    /* The wheel only reaches the container under the pointer, so the test hook
     * parks the pointer over the middle of the window first. */
    if (g_test_wheel != 0.0f && g_test_wheel_frames < g_test_wheel_limit) {
        /* CLAYCORD_UI_WHEEL_AT="x,y" puts the wheel over a particular spot -
         * the emoji grid, say - instead of the middle of the transcript. */
        const char *at = getenv("CLAYCORD_UI_WHEEL_AT");
        if (at && at[0]) {
            float wx = 0, wy = 0;
            if (sscanf(at, "%f,%f", &wx, &wy) == 2) {
                p->mouse_x = wx;
                p->mouse_y = wy;
            } else {
                p->mouse_x = (float)p->width * 0.6f;
                p->mouse_y = (float)p->height * 0.5f;
            }
        } else {
            p->mouse_x = (float)p->width * 0.6f;
            p->mouse_y = (float)p->height * 0.5f;
        }
        p->wheel = g_test_wheel;
        g_test_wheel_frames++;
        fprintf(stderr, "ui: test wheel %.1f on frame %d\n", g_test_wheel,
                g_test_wheel_frames);
    }

    Clay_SetPointerState((Clay_Vector2){p->mouse_x, p->mouse_y}, p->mouse_down);
    scroll_step(p, dt);

    if (g_test_wheel != 0.0f && !g_test_wheel_done) {
        bool settled = true;
        for (int i = 0; i < g_scroll_count; i++) {
            Clay_ScrollContainerData d = Clay_GetScrollContainerData(g_scroll[i].id);
            if (!d.found || !d.scrollPosition) continue;
            fprintf(stderr, "ui: scroll %s value=%.1f target=%.1f\n",
                    i ? "sidebar" : "messages", g_scroll[i].value, g_scroll[i].target);
            if (g_scroll[i].value != g_scroll[i].target) settled = false;
        }
        if (settled && g_test_wheel_frames >= 6) {
            g_test_wheel_done = true;
            fprintf(stderr, "ui: scroll settled at %.1f\n", g_scroll[0].value);
        }
    }

    handle_right_click();
    handle_click();
    handle_shortcuts();
    handle_keys();

    /* Entering a channel - by click, by keyboard, or by logging in - puts the
     * caret in the message box. Without this the first keystroke after signing
     * in went into the token field, which is not even on screen. */
    if (g_app.logged_in && !g_settings_open && g_focus != F_COMPOSER) {
        g_focus = F_COMPOSER;
        g_focus_requested = true;
    }

    strpool_reset();
    md_arena_reset(&g_md_arena);
    g_img_count = 0;
    g_big_emoji_count = 0;
    g_md_count = 0;
    g_msg_count = 0;
    g_anim_visible = false;
    g_spinner_visible = false;
    g_pop_busy = false;
    /* Advance the arrival animations for this frame's state, before anything
     * draws with them. */
    pop_step(POP_SHEET, g_settings_open, dt);
    pop_step(POP_PICKER, g_emoji_open, dt);
    pop_step(POP_MENU, g_ctx_open || g_comp_menu_open, dt);
    pop_step(POP_PREVIEW, g_preview[0] != '\0' || g_preview_url[0] != '\0', dt);
    /* Message rows lose 72 px of rail, 240 px of sidebar and 84 px of avatar,
     * padding and gap; knowing the width up front lets Markdown wrap before
     * Clay asks how tall the row is. */
    g_msg_text_width = (float)p->width - ui_f(396.0f);
    if (g_msg_text_width < ui_f(120.0f)) g_msg_text_width = ui_f(120.0f);
    Clay_BeginLayout();
    if (g_app.logged_in) build_main();
    else build_login();
    Clay_RenderCommandArray cmds = Clay_EndLayout(dt);

    Surface surf = platform_surface(p);
    gfx_scissor_reset();
    gfx_clear(&surf, color(T_BG_APP));
    render_clay(cmds, &surf);

    cache_boxes();
    /* Where each reaction chip landed, for the press test in handle_click. */
    for (int i = 0; i < g_react_slot_count; i++) {
        Clay_ElementData d = Clay_GetElementData(Clay_GetElementIdWithIndex(
            CLAY_STRING("Reaction"), (uint32_t)i));
        if (d.found) g_react_slot[i].box = d.boundingBox;
        else memset(&g_react_slot[i].box, 0, sizeof g_react_slot[i].box);
    }
    draw_images();
    draw_big_emoji();
    draw_markdown();
    draw_fields();
    reveal_composite(&surf, dt);
    /* Auto-scroll the message list to the bottom when a channel opens, before
     * asking for history: a fresh list sitting at 0 for one frame is not the
     * reader scrolling to the top. */
    if (state_take_auto_scroll()) scroll_to_bottom(CLAY_ID("Messages"));

    /* After the layout (the rows have boxes) and after the snap: a page that
     * just arrived can be pinned to where the reader was. */
    if (g_app.logged_in) {
        rail_reveal_selected();
        history_step();
    }

    apply_actions();

    /* Logging in lands on the DMs, like the real client: the first thing a
     * user wants is the conversation, not a server's channel list. */
    static bool was_logged_in;
    if (g_app.logged_in && !was_logged_in) {
        was_logged_in = true;
        /* Screenshot hook: CLAYCORD_UI_GUILD=n opens that server instead of
         * the DMs. */
        const char *pick = getenv("CLAYCORD_UI_GUILD");
        if (pick && pick[0]) {
            state_select_server(atoi(pick));
            g_auto_selected = true;   /* asked for, not guessed */
        } else if (state_select_dm()) {
            g_auto_selected = true;
        }
        /* Remember this account so the next start is one click. */
        if (g_app.token[0] && g_app.user_name[0] &&
            profile_save(g_app.user_name, g_app.token)) {
            profiles_reload();
        }
    } else if (!g_app.logged_in) {
        was_logged_in = false;
        g_auto_selected = false;
    }

    /* A send the server rejected: put the text back rather than lose it. */
    if (g_app.logged_in) {
        char back[CONTENT_MAX];
        if (state_take_failed_send(back, sizeof back) && back[0] && !g_composer[0]) {
            str_cpy(g_composer, sizeof g_composer, back);
            tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
            tf_set_caret(&g_tf_composer, (int)strlen(g_composer), false);
            g_focus = F_COMPOSER;
            fprintf(stderr, "claycord: put the unsent text back in the box\n");
        }
    }

    /* CLAYCORD_UI_SEND: type it and press Enter, once a channel is open. */
    if (g_test_send[0] && !g_test_sent && g_app.logged_in) {
        /* In a DM run keep asking for the DM list: it arrives after READY. */
        if (g_test_send_dm) state_select_dm();
        char cid[32];
        state_selected_channel_id(cid, sizeof cid);
        if (cid[0] && (!g_test_send_dm || state_selected_is_dm())) {
            g_test_sent = true;
            str_cpy(g_composer, sizeof g_composer, g_test_send);
            tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
            g_send_requested = true;
            fprintf(stderr, "claycord: sending '%s' to %s\n", g_test_send, cid);
        }
    }

    /* Lazy history: the moment a channel is on screen with nothing in it, ask
     * the network thread for its messages - and ask again if the answer never
     * comes. Signing in used to land on a DM whose transcript stayed empty
     * because the one request went out before READY, and nothing retried it. */
    if (g_app.logged_in) {
        char cid[32];
        state_selected_channel_id(cid, sizeof cid);
        if (!cid[0] && !g_auto_selected) {
            /* The DM list arrived after READY, so signing in selected nothing:
             * take the first conversation once, and only once. */
            if (state_select_dm()) {
                g_auto_selected = true;
                state_selected_channel_id(cid, sizeof cid);
            }
        }
        if (cid[0]) {
            bool new_channel = strcmp(cid, g_fetched_channel) != 0;
            if (new_channel) {
                str_cpy(g_fetched_channel, sizeof g_fetched_channel, cid);
                g_fetch_tries = 0;
                g_fetch_frame = g_frame_no;
            }
            if (state_selected_message_count() == 0) {
                bool first = new_channel;
                bool retry = !new_channel && g_fetch_tries > 0 &&
                             g_fetch_tries < 6 && g_frame_no > g_fetch_frame + 60;
                if (first || retry) {
                    g_fetch_tries++;
                    g_fetch_frame = g_frame_no;
                    discord_fetch_messages(cid);
                }
            } else {
                g_fetch_tries = 0;
            }
        }
    }

    (void)g_channel_index;
}

bool ui_selftest(void) {
    /* Keep the saved-login tests out of the real ~/.config/claycord. */
    char cfg[] = "/tmp/claycord-ui-XXXXXX";
    bool have_cfg = mkdtemp(cfg) != NULL;
    if (have_cfg) setenv("CLAYCORD_CONFIG_DIR", cfg, 1);

    Platform p;
    if (!platform_open(&p, 1000, 700, "claycord selftest")) {
        fprintf(stderr, "ui: cannot open a headless surface\n");
        return false;
    }
    bool ok = true;

    state_seed_demo();
    g_app.logged_in = true;
    str_cpy(g_app.user_name, sizeof g_app.user_name, "you");
    if (!ui_init(&p)) {
        platform_shutdown(&p);
        fprintf(stderr, "ui: init failed\n");
        return false;
    }

    const float dt = 1.0f / 60.0f;
    g_focus = F_NONE;

    /* Two frames: the first lays out, the second gives every box a position. */
    ui_frame(&p, dt);
    ui_frame(&p, dt);

    /* The demo channel carries a Markdown body and an embed; both go through
     * the per-frame text arena, and the style markers must be gone from the
     * visible string. */
    {
        /* The login flow lands on the DMs; open the demo server's channel so
         * the rich message and the embed are actually built. */
        state_select_guild(1);
        state_select_channel(0);
        state_request_auto_scroll();
        ui_frame(&p, dt);
        ui_frame(&p, dt);

        bool quote = false, spoiler = false, embed = false;
        for (int i = 0; i < g_md_count; i++) {
            const MdText *t = g_md[i].text;
            if (strstr(t->text, "quoted text")) quote = true;
            if (strstr(t->text, "spoilers")) spoiler = true;
            if (strstr(t->text, "embeds now render")) embed = true;
            if (strstr(t->text, "**") || strstr(t->text, "](")) {
                fprintf(stderr, "ui: Markdown markers leaked into '%s'\n",
                        t->text);
                ok = false;
            }
        }
        if (g_md_count < 2 || !quote || !spoiler || !embed) {
            fprintf(stderr, "ui: rich text was not laid out (bodies=%d quote=%d "
                            "spoiler=%d embed=%d)\n", g_md_count, quote, spoiler,
                    embed);
            ok = false;
        }
    }

    /* Media embeds: a GIF link is a picture, not a card, and its URL is hidden
     * when the body is only that link. */
    {
        Embed gif = {0};
        str_cpy(gif.type, sizeof gif.type, "gifv");
        str_cpy(gif.title, sizeof gif.title, "Tenor");
        str_cpy(gif.description, sizeof gif.description, "card text");
        str_cpy(gif.image_url, sizeof gif.image_url, "https://x/y.gif");
        if (!embed_is_media(&gif)) {
            fprintf(stderr, "ui: a gifv embed was not treated as media\n");
            ok = false;
        }
        Embed card = {0};
        str_cpy(card.type, sizeof card.type, "rich");
        str_cpy(card.title, sizeof card.title, "An article");
        str_cpy(card.image_url, sizeof card.image_url, "https://x/y.png");
        if (embed_is_media(&card)) {
            fprintf(stderr, "ui: a rich embed was treated as a bare picture\n");
            ok = false;
        }
        if (!text_is_only_urls("https://tenor.com/view/x \n"
                               " <https://giphy.com/y>")) {
            fprintf(stderr, "ui: a GIF-only body was not recognised as links\n");
            ok = false;
        }
        if (text_is_only_urls("look at https://tenor.com/view/x")) {
            fprintf(stderr, "ui: prose with a link was treated as a GIF-only body\n");
            ok = false;
        }
    }

    /* 0. The login screen. The Login button used to be wired to the same
     * action as the "use a token instead" link, so pressing it flipped the
     * form instead of signing in and email/password could never be used. */
    {
        g_app.logged_in = false;
        g_login_mode = 0;
        g_login_capture = true;
        str_cpy(g_token_input, sizeof g_token_input, "tok-selftest");
        memset(&g_last_login, 0, sizeof g_last_login);
        ui_frame(&p, dt);
        ui_frame(&p, dt);

        Clay_ElementData btn = Clay_GetElementData(CLAY_ID("LoginButton"));
        if (!btn.found) {
            fprintf(stderr, "ui: the login button was never laid out\n");
            ok = false;
        } else {
            p.mouse_x = btn.boundingBox.x + btn.boundingBox.width * 0.5f;
            p.mouse_y = btn.boundingBox.y + btn.boundingBox.height * 0.5f;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            if (g_login_mode != 0) {
                fprintf(stderr, "ui: the login button switched the form instead of "
                                "logging in\n");
                ok = false;
            }
            if (g_last_login.mode != 0 || strcmp(g_last_login.secret, "tok-selftest") != 0) {
                fprintf(stderr, "ui: the login button did not submit the token\n");
                ok = false;
            }
        }

        /* The link above it is the thing that switches forms. */
        Clay_ElementData link = Clay_GetElementData(CLAY_ID("LoginModeLink"));
        if (link.found) {
            p.mouse_x = link.boundingBox.x + link.boundingBox.width * 0.5f;
            p.mouse_y = link.boundingBox.y + link.boundingBox.height * 0.5f;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            if (g_login_mode != 1) {
                fprintf(stderr, "ui: the mode link did not switch to email/password\n");
                ok = false;
            }
        } else {
            fprintf(stderr, "ui: the mode link was never laid out\n");
            ok = false;
        }

        /* Email + password has to reach the credential path, not the token one. */
        str_cpy(g_email_input, sizeof g_email_input, "me@example.com");
        str_cpy(g_password_input, sizeof g_password_input, "hunter2");
        memset(&g_last_login, 0, sizeof g_last_login);
        ui_frame(&p, dt);
        g_pending_action = ACT_LOGIN;
        ui_frame(&p, dt);
        if (g_last_login.mode != 1 || strcmp(g_last_login.email, "me@example.com") != 0 ||
            strcmp(g_last_login.secret, "hunter2") != 0) {
            fprintf(stderr, "ui: email/password was not submitted as credentials\n");
            ok = false;
        }

        /* A saved login: one click, no retyping. */
        if (have_cfg && profile_save("tester", "tok-saved")) {
            profiles_reload();
            g_login_mode = 0;
            memset(&g_last_login, 0, sizeof g_last_login);
            ui_frame(&p, dt);
            ui_frame(&p, dt);
            Clay_ElementData saved = Clay_GetElementData(CLAY_ID("SavedProfiles"));
            if (!saved.found) {
                fprintf(stderr, "ui: a saved login was not listed on the login screen\n");
                ok = false;
            } else {
                /* The first row sits just under the "Saved profiles" caption. */
                p.mouse_x = saved.boundingBox.x + ui_f(40);
                p.mouse_y = saved.boundingBox.y + ui_f(8) + ui_f(16) + ui_f(16);
                p.mouse_pressed = true;
                p.mouse_down = true;
                ui_frame(&p, dt);
                p.mouse_pressed = false;
                p.mouse_down = false;
                ui_frame(&p, dt);
                if (strcmp(g_last_login.secret, "tok-saved") != 0) {
                    fprintf(stderr, "ui: clicking a saved login did not sign in with it\n");
                    ok = false;
                }
            }
        } else {
            fprintf(stderr, "ui: the saved-login step could not set up a profile\n");
            ok = false;
        }

        /* Back to the signed-in screens the rest of the test expects, and the
         * landing page after a login is the DMs. */
        g_login_capture = false;
        g_app.token[0] = '\0';       /* do not save this fake token */
        g_app.logged_in = true;
        ui_frame(&p, dt);
        ui_frame(&p, dt);
        /* The demo has the DM pseudo-guild first; start somewhere else so the
         * check means something. */
        if (state_guild_count() > 1) {
            state_select_guild(1);
            ui_frame(&p, dt);
            g_app.logged_in = false;
            ui_frame(&p, dt);
            g_app.logged_in = true;
            ui_frame(&p, dt);
            if (state_selected_guild() != 0) {
                fprintf(stderr, "ui: a fresh login landed on guild %d, not the DMs\n",
                        state_selected_guild());
                ok = false;
            }
        }
        g_login_mode = 0;
        g_email_input[0] = '\0';
        g_password_input[0] = '\0';
        g_token_input[0] = '\0';
    }

    /* 1. Clicking the composer must move the caret there. */
    if (g_box_composer.found) {
        p.mouse_x = g_box_composer.box.x + g_box_composer.box.width * 0.5f;
        p.mouse_y = g_box_composer.box.y + g_box_composer.box.height * 0.5f;
        p.mouse_pressed = true;
        p.mouse_down = true;
        ui_frame(&p, dt);
        p.mouse_pressed = false;
        p.mouse_down = false;
        if (g_focus != F_COMPOSER) {
            fprintf(stderr, "ui: a click in the composer did not focus it\n");
            ok = false;
        }
    } else {
        fprintf(stderr, "ui: the composer was never laid out\n");
        ok = false;
    }

    /* 2. Typed text has to reach the buffer. */
    str_cpy(p.text, sizeof p.text, "hi");
    p.text_len = 2;
    ui_frame(&p, dt);
    p.text_len = 0;
    p.text[0] = '\0';
    if (strcmp(g_composer, "hi") != 0) {
        fprintf(stderr, "ui: typed text did not arrive ('%s')\n", g_composer);
        ok = false;
    }

    /* 3. ... and Backspace has to remove it. */
    p.key_pressed[PK_BACKSPACE] = true;
    ui_frame(&p, dt);
    p.key_pressed[PK_BACKSPACE] = false;
    if (strcmp(g_composer, "h") != 0) {
        fprintf(stderr, "ui: Backspace did not delete ('%s')\n", g_composer);
        ok = false;
    }

    /* 4. The settings button opens the sheet, Escape closes it. */
    Clay_ElementData btn = Clay_GetElementData(CLAY_ID("SettingsButton"));
    if (btn.found) {
        p.mouse_x = btn.boundingBox.x + btn.boundingBox.width * 0.5f;
        p.mouse_y = btn.boundingBox.y + btn.boundingBox.height * 0.5f;
        p.mouse_pressed = true;
        p.mouse_down = true;
        ui_frame(&p, dt);
        p.mouse_pressed = false;
        p.mouse_down = false;
        ui_frame(&p, dt);
        if (g_settings_open) {
            /* While the sheet is up, a press on the channel list behind it must
             * not select anything - that is the "clicking settings opens a DM"
             * bug - and a press outside the panel closes the sheet instead. */
            char before[32] = "", after[32] = "";
            state_selected_channel_id(before, sizeof before);
            Clay_ElementData row0 = Clay_GetElementData(
                Clay_GetElementIdWithIndex(CLAY_STRING("Channel"), 0));
            if (row0.found) {
                p.mouse_x = row0.boundingBox.x + row0.boundingBox.width * 0.5f;
                p.mouse_y = row0.boundingBox.y + row0.boundingBox.height * 0.5f;
                p.mouse_pressed = true;
                p.mouse_down = true;
                ui_frame(&p, dt);
                p.mouse_pressed = false;
                p.mouse_down = false;
                ui_frame(&p, dt);
                state_selected_channel_id(after, sizeof after);
                if (strcmp(before, after) != 0) {
                    fprintf(stderr, "ui: a click behind the settings sheet changed "
                                    "the channel ('%s' -> '%s')\n", before, after);
                    ok = false;
                }
                if (g_settings_open) {
                    fprintf(stderr, "ui: a click on the backdrop did not close "
                                    "the sheet\n");
                    ok = false;
                }
                /* Re-open for the Escape test below. */
                p.mouse_x = btn.boundingBox.x + btn.boundingBox.width * 0.5f;
                p.mouse_y = btn.boundingBox.y + btn.boundingBox.height * 0.5f;
                p.mouse_pressed = true;
                p.mouse_down = true;
                ui_frame(&p, dt);
                p.mouse_pressed = false;
                p.mouse_down = false;
                ui_frame(&p, dt);
            }
        }
        if (!g_settings_open) {
            fprintf(stderr, "ui: the settings button did nothing\n");
            ok = false;
        }
        p.key_pressed[PK_ESCAPE] = true;
        ui_frame(&p, dt);
        p.key_pressed[PK_ESCAPE] = false;
        if (g_settings_open) {
            fprintf(stderr, "ui: Escape did not close the settings sheet\n");
            ok = false;
        }
    } else {
        fprintf(stderr, "ui: the settings button was never laid out\n");
        ok = false;
    }

    /* 5. Clicking a server in the rail has to select it (and therefore load
     * its channel names). */
    if (state_guild_count() > 1) {
        int want = (state_selected_guild() == 0) ? 1 : 0;
        /* Click the middle of the tile that shows that guild: the rail
         * scrolls, so a fixed y is not a fixed server. */
        float cx = -1.0f, cy = -1.0f;
        for (int k = 0; k < g_rail_display_count; k++) {
            if (g_rail_display[k] != want) continue;
            Clay_ElementData t = Clay_GetElementData(
                Clay_GetElementIdWithIndex(CLAY_STRING("RailTile"), (uint32_t)k));
            if (!t.found) break;
            cx = t.boundingBox.x + t.boundingBox.width * 0.5f;
            cy = t.boundingBox.y + t.boundingBox.height * 0.5f;
            break;
        }
        if (cx < 0.0f) {
            fprintf(stderr, "ui: the rail never laid out the tile for guild %d\n", want);
            ok = false;
        } else {
            p.mouse_x = cx;
            p.mouse_y = cy;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            if (state_selected_guild() != want) {
                fprintf(stderr, "ui: clicking the rail selected guild %d, wanted %d\n",
                        state_selected_guild(), want);
                ok = false;
            }
        }
    }

    /* 6. A click on a message row has to become a reply target, and the
     * attachment list has to accept a real file, ignore a duplicate and drop
     * it again. */
    /* Back to the demo channel: the rail test above may have left the
     * selection on a server with no messages. */
    state_select_guild(1);
    state_select_channel(0);
    ui_frame(&p, dt);
    ui_frame(&p, dt);

    if (g_msg_count > 0) {
        Clay_ElementData row = Clay_GetElementData(g_msg[g_msg_count - 1].id);
        if (!row.found) {
            fprintf(stderr, "ui: the last message row has no box\n");
            ok = false;
        } else {
            p.mouse_x = row.boundingBox.x + row.boundingBox.width * 0.5f;
            p.mouse_y = row.boundingBox.y + row.boundingBox.height * 0.5f;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            if (!g_reply_to[0]) {
                fprintf(stderr, "ui: clicking a message did not set a reply\n");
                ok = false;
            }
            if (g_reply_to[0]) {
                Clay_ElementData cancel = Clay_GetElementData(CLAY_ID("ReplyCancel"));
                if (cancel.found) {
                    p.mouse_x = cancel.boundingBox.x + 2.0f;
                    p.mouse_y = cancel.boundingBox.y + 2.0f;
                    p.mouse_pressed = true;
                    p.mouse_down = true;
                    ui_frame(&p, dt);
                    p.mouse_pressed = false;
                    p.mouse_down = false;
                    ui_frame(&p, dt);
                    if (g_reply_to[0]) {
                        fprintf(stderr, "ui: the reply strip would not close\n");
                        ok = false;
                    }
                }
            }
        }
    } else {
        fprintf(stderr, "ui: no message rows were laid out\n");
        ok = false;
    }

    {
        const char *tmp = "/tmp/claycord-selftest-attach.txt";
        FILE *f = fopen(tmp, "w");
        if (f) {
            fputs("attachment", f);
            fclose(f);
        }
        if (!attach_add(tmp) || g_attach_count != 1) {
            fprintf(stderr, "ui: a real file was not attached\n");
            ok = false;
        }
        attach_add(tmp); /* duplicate: must not count twice */
        if (g_attach_count != 1) {
            fprintf(stderr, "ui: the same file attached twice (%d)\n", g_attach_count);
            ok = false;
        }
        char uri[600];
        snprintf(uri, sizeof uri, "file://%s", tmp);
        attach_add(uri); /* the same file as a URI */
        if (g_attach_count != 1) {
            fprintf(stderr, "ui: a file:// URI was not recognised as the same file\n");
            ok = false;
        }
        if (attach_add("/tmp/claycord-selftest-missing.txt")) {
            fprintf(stderr, "ui: a missing file was attached\n");
            ok = false;
        }
        ui_frame(&p, dt);
        if (!Clay_GetElementData(CLAY_ID("AttachStrip")).found) {
            fprintf(stderr, "ui: the attachment strip was not drawn\n");
            ok = false;
        }
        attach_remove(0);
        if (g_attach_count != 0) {
            fprintf(stderr, "ui: removing the attachment left %d\n", g_attach_count);
            ok = false;
        }
        remove(tmp);

        /* A picture in the list shows a thumbnail, and clicking it opens the
         * full-size preview. */
        const char *png = "/tmp/claycord-selftest-pic.png";
        bool have_png = image_write_test_png(png);
        if (have_png) {
            if (!attach_add(png) || !attach_is_image(0)) {
                fprintf(stderr, "ui: a PNG attachment was not recognised as a picture\n");
                ok = false;
            } else {
                g_preview[0] = '\0';
                g_preview_url[0] = '\0';
                ui_frame(&p, dt);
                ui_frame(&p, dt);
                Clay_ElementData thumb = Clay_GetElementData(
                    Clay_GetElementIdWithIndex(CLAY_STRING("AttachChip"), 0));
                if (!thumb.found) {
                    fprintf(stderr, "ui: the picture chip was not laid out\n");
                    ok = false;
                } else {
                    /* Left edge of the chip: its thumbnail, not the remove box. */
                    p.mouse_x = thumb.boundingBox.x + ui_f(10);
                    p.mouse_y = thumb.boundingBox.y + thumb.boundingBox.height * 0.5f;
                    p.mouse_pressed = true;
                    p.mouse_down = true;
                    ui_frame(&p, dt);
                    p.mouse_pressed = false;
                    p.mouse_down = false;
                    ui_frame(&p, dt);
                    if (strcmp(g_preview, png) != 0) {
                        fprintf(stderr, "ui: clicking the thumbnail did not open a preview\n");
                        ok = false;
                    }
                    /* The action is applied after the layout, so the overlay
                     * itself appears on the following frame. */
                    ui_frame(&p, dt);
                    if (!Clay_GetElementData(CLAY_ID("PreviewOverlay")).found) {
                        fprintf(stderr, "ui: the preview overlay was not drawn\n");
                        ok = false;
                    }

                    /* A press on the picture keeps the viewer open; a press
                     * outside it closes it and is swallowed. */
                    Clay_ElementData shown = Clay_GetElementData(g_preview_pic);
                    if (!g_preview_has_pic || !shown.found) {
                        fprintf(stderr, "ui: the preview picture was not laid out\n");
                        ok = false;
                    } else {
                        p.mouse_x = shown.boundingBox.x +
                                    shown.boundingBox.width * 0.5f;
                        p.mouse_y = shown.boundingBox.y +
                                    shown.boundingBox.height * 0.5f;
                        p.mouse_pressed = true;
                        p.mouse_down = true;
                        ui_frame(&p, dt);
                        p.mouse_pressed = false;
                        p.mouse_down = false;
                        ui_frame(&p, dt);
                        if (!g_preview[0]) {
                            fprintf(stderr, "ui: clicking the picture closed the preview\n");
                            ok = false;
                        }
                    }
                    p.mouse_x = 2.0f;
                    p.mouse_y = 2.0f;
                    p.mouse_pressed = true;
                    p.mouse_down = true;
                    ui_frame(&p, dt);
                    p.mouse_pressed = false;
                    p.mouse_down = false;
                    ui_frame(&p, dt);
                    if (g_preview[0]) {
                        fprintf(stderr, "ui: clicking outside did not close the preview\n");
                        ok = false;
                    }

                    /* Re-open it and check Escape still closes the viewer. */
                    p.mouse_x = thumb.boundingBox.x + ui_f(10);
                    p.mouse_y = thumb.boundingBox.y + thumb.boundingBox.height * 0.5f;
                    p.mouse_pressed = true;
                    p.mouse_down = true;
                    ui_frame(&p, dt);
                    p.mouse_pressed = false;
                    p.mouse_down = false;
                    ui_frame(&p, dt);
                    p.key_pressed[PK_ESCAPE] = true;
                    ui_frame(&p, dt);
                    p.key_pressed[PK_ESCAPE] = false;
                    ui_frame(&p, dt);
                    if (g_preview[0]) {
                        fprintf(stderr, "ui: Escape did not close the preview\n");
                        ok = false;
                    }
                }
            }
            attach_clear();
        } else {
            fprintf(stderr, "ui: could not write a test picture\n");
            ok = false;
        }
    }

    /* 6a. The + button opens the emoji picker; a click on a cell inserts that
     * emoji into the composer at the caret. Escape and an outside click close
     * the panel without touching the message. */
    {
        g_composer[0] = '\0';
        tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
        ui_frame(&p, dt);
        Clay_ElementData plus = Clay_GetElementData(CLAY_ID("AttachButton"));
        if (!plus.found) {
            fprintf(stderr, "ui: the + button was never laid out\n");
            ok = false;
        } else {
            p.mouse_x = plus.boundingBox.x + plus.boundingBox.width * 0.5f;
            p.mouse_y = plus.boundingBox.y + plus.boundingBox.height * 0.5f;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            ui_frame(&p, dt);
            if (!g_emoji_open || !Clay_GetElementData(CLAY_ID("EmojiPicker")).found) {
                fprintf(stderr, "ui: the + button did not open the emoji picker\n");
                ok = false;
            }

            Clay_ElementData cell = Clay_GetElementData(
                Clay_GetElementIdWithIndex(CLAY_STRING("EmojiCell"), 0));
            if (!cell.found) {
                fprintf(stderr, "ui: the emoji grid was not laid out\n");
                ok = false;
            } else {
                p.mouse_x = cell.boundingBox.x + cell.boundingBox.width * 0.5f;
                p.mouse_y = cell.boundingBox.y + cell.boundingBox.height * 0.5f;
                p.mouse_pressed = true;
                p.mouse_down = true;
                ui_frame(&p, dt);
                p.mouse_pressed = false;
                p.mouse_down = false;
                ui_frame(&p, dt);
                if (strcmp(g_composer, picker_insert_text(0)) != 0) {
                    fprintf(stderr, "ui: clicking an emoji did not insert it ('%s')\n",
                            g_composer);
                    ok = false;
                }
            }

            /* Escape closes the panel and leaves the emoji in the box. */
            p.key_pressed[PK_ESCAPE] = true;
            ui_frame(&p, dt);
            p.key_pressed[PK_ESCAPE] = false;
            ui_frame(&p, dt);
            if (g_emoji_open) {
                fprintf(stderr, "ui: Escape did not close the emoji picker\n");
                ok = false;
            }
            if (strcmp(g_composer, picker_insert_text(0)) != 0) {
                fprintf(stderr, "ui: closing the picker changed the composer\n");
                ok = false;
            }

            /* The outside-click path: re-open, then press on an empty corner. */
            p.mouse_x = plus.boundingBox.x + plus.boundingBox.width * 0.5f;
            p.mouse_y = plus.boundingBox.y + plus.boundingBox.height * 0.5f;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            p.mouse_x = 2.0f;
            p.mouse_y = 2.0f;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            if (g_emoji_open) {
                fprintf(stderr, "ui: clicking outside did not close the emoji picker\n");
                ok = false;
            }
        }
        g_composer[0] = '\0';
        tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
    }

    /* 6a-1. Right click a message: the context menu opens on that message,
     * Reply from it fills the reply strip, Escape closes it again. Then the
     * avatar opens a profile card whose three dots show the account actions. */
    {
        ui_frame(&p, dt);   /* make sure a message row is laid out */
        if (g_msg_count == 0) {
            fprintf(stderr, "ui: no message row to right-click\n");
            ok = false;
        } else {
            const MsgSlot *slot = &g_msg[g_msg_count - 1];
            char msg_id[32];
            str_cpy(msg_id, sizeof msg_id, slot->id_str);
            Clay_ElementData row = Clay_GetElementData(slot->id);
            if (!row.found) {
                fprintf(stderr, "ui: the message row has no box\n");
                ok = false;
            } else {
                p.mouse_x = row.boundingBox.x + row.boundingBox.width * 0.5f;
                p.mouse_y = row.boundingBox.y + row.boundingBox.height * 0.5f;
                p.right_pressed = true;
                ui_frame(&p, dt);
                p.right_pressed = false;
                ui_frame(&p, dt);
                ui_frame(&p, dt);
                if (!Clay_GetElementData(CLAY_ID("CtxMenu")).found) {
                    fprintf(stderr, "ui: right click drew no context menu\n");
                    ok = false;
                }
                Clay_ElementData reply = Clay_GetElementData(
                    Clay_GetElementIdWithIndex(CLAY_STRING("CtxItem"), ACT_CTX_REPLY));
                if (!reply.found) {
                    fprintf(stderr, "ui: the context menu has no Reply row\n");
                    ok = false;
                } else {
                    g_reply_to[0] = '\0';
                    p.mouse_x = reply.boundingBox.x + 4.0f;
                    p.mouse_y = reply.boundingBox.y + reply.boundingBox.height * 0.5f;
                    ui_frame(&p, dt);   /* hover, so the press lands on the row */
                    p.mouse_pressed = true;
                    p.mouse_down = true;
                    ui_frame(&p, dt);
                    p.mouse_pressed = false;
                    /* Clay hands PRESSED_THIS_FRAME to the callback one frame
                     * after the button went down, so the button is held for a
                     * second frame - like a real one. */
                    ui_frame(&p, dt);
                    p.mouse_down = false;
                    ui_frame(&p, dt);
                    if (strcmp(g_reply_to, msg_id) != 0) {
                        fprintf(stderr, "ui: Reply from the menu did not target the message\n");
                        ok = false;
                    }
                    if (g_ctx_open) {
                        fprintf(stderr, "ui: the context menu stayed open after Reply\n");
                        ok = false;
                    }
                }
                /* Escape closes it too. */
                p.mouse_x = row.boundingBox.x + row.boundingBox.width * 0.5f;
                p.mouse_y = row.boundingBox.y + row.boundingBox.height * 0.5f;
                p.right_pressed = true;
                ui_frame(&p, dt);
                p.right_pressed = false;
                ui_frame(&p, dt);
                p.key_pressed[PK_ESCAPE] = true;
                ui_frame(&p, dt);
                p.key_pressed[PK_ESCAPE] = false;
                ui_frame(&p, dt);
                if (g_ctx_open) {
                    fprintf(stderr, "ui: Escape did not close the context menu\n");
                    ok = false;
                }
                g_reply_to[0] = '\0';
                g_reply_author[0] = '\0';

                /* The profile card, from the avatar of the same row. */
                Clay_ElementData av = Clay_GetElementData(slot->avatar_id);
                if (!av.found) {
                    fprintf(stderr, "ui: the avatar has no box\n");
                    ok = false;
                } else {
                    p.mouse_x = av.boundingBox.x + av.boundingBox.width * 0.5f;
                    p.mouse_y = av.boundingBox.y + av.boundingBox.height * 0.5f;
                    p.mouse_pressed = true;
                    p.mouse_down = true;
                    ui_frame(&p, dt);
                    p.mouse_pressed = false;
                    p.mouse_down = false;
                    ui_frame(&p, dt);
                    ui_frame(&p, dt);
                    if (!Clay_GetElementData(CLAY_ID("ProfileCard")).found) {
                        fprintf(stderr, "ui: clicking an avatar drew no profile card\n");
                        ok = false;
                    }
                    /* The modal carries its rows itself - no three dots, no
                     * second menu to open. */
                    if (!Clay_GetElementData(Clay_GetElementIdWithIndex(
                            CLAY_STRING("CtxItem"), ACT_PC_COPY_ID)).found) {
                        fprintf(stderr, "ui: the profile card has no Copy ID row\n");
                        ok = false;
                    }
                    if (!Clay_GetElementData(Clay_GetElementIdWithIndex(
                            CLAY_STRING("CtxItem"), ACT_PC_CLOSE)).found) {
                        fprintf(stderr, "ui: the profile card has no Close row\n");
                        ok = false;
                    }
                    /* A stranger gets the request row; your own card offers
                     * neither a request nor a block, and a friend has no
                     * request left to send. Driven through the same builder by
                     * swapping who the card is about. */
                    if (!Clay_GetElementData(Clay_GetElementIdWithIndex(
                            CLAY_STRING("CtxItem"), ACT_PC_FRIEND)).found) {
                        fprintf(stderr, "ui: a stranger's card has no friend row\n");
                        ok = false;
                    }
                    {
                        char saved_id[32];
                        char saved_name[USERNAME_MAX];
                        memcpy(saved_id, g_pc_user_id, sizeof saved_id);
                        memcpy(saved_name, g_pc_name, sizeof saved_name);

                        char saved_self[32];
                        memcpy(saved_self, g_app.user_id, sizeof saved_self);
                        if (!g_app.user_id[0])
                            str_cpy(g_app.user_id, sizeof g_app.user_id, "9999");
                        str_cpy(g_pc_user_id, sizeof g_pc_user_id, g_app.user_id);
                        ui_frame(&p, dt);
                        if (Clay_GetElementData(Clay_GetElementIdWithIndex(
                                CLAY_STRING("CtxItem"), ACT_PC_FRIEND)).found ||
                            Clay_GetElementData(Clay_GetElementIdWithIndex(
                                CLAY_STRING("CtxItem"), ACT_PC_BLOCK)).found) {
                            fprintf(stderr, "ui: your own card offers friend/block\n");
                            ok = false;
                        }

                        str_cpy(g_pc_user_id, sizeof g_pc_user_id, "4242");
                        state_set_relationship("4242", 1);
                        ui_frame(&p, dt);
                        if (Clay_GetElementData(Clay_GetElementIdWithIndex(
                                CLAY_STRING("CtxItem"), ACT_PC_FRIEND)).found) {
                            fprintf(stderr, "ui: a friend's card still offers a request\n");
                            ok = false;
                        }
                        state_set_relationship("4242", 4);
                        memcpy(g_app.user_id, saved_self, sizeof g_app.user_id);
                        memcpy(g_pc_user_id, saved_id, sizeof g_pc_user_id);
                        memcpy(g_pc_name, saved_name, sizeof g_pc_name);
                    }
                    p.key_pressed[PK_ESCAPE] = true;
                    ui_frame(&p, dt);
                    p.key_pressed[PK_ESCAPE] = false;
                    ui_frame(&p, dt);
                    if (g_pc_open) {
                        fprintf(stderr, "ui: Escape did not close the profile card\n");
                        ok = false;
                    }
                }
            }
        }
    }

    /* 6a-2. Ctrl+V with files on the clipboard attaches them, and a file
     * dropped on the window does too. Both go through the same list the
     * attachment chips draw from. */
    {
        const char *a = "/tmp/claycord-selftest-paste.txt";
        const char *b = "/tmp/claycord-selftest-drop.txt";
        FILE *fa = fopen(a, "w");
        if (fa) { fputs("pasted", fa); fclose(fa); }
        FILE *fb = fopen(b, "w");
        if (fb) { fputs("dropped", fb); fclose(fb); }

        attach_clear();
        setenv("CLAYCORD_UI_PASTE", a, 1);
        g_focus = F_COMPOSER;
        p.ctrl = true;
        p.key_pressed['v'] = true;
        ui_frame(&p, dt);
        p.key_pressed['v'] = false;
        p.ctrl = false;
        unsetenv("CLAYCORD_UI_PASTE");
        if (g_attach_count != 1 || strcmp(g_attach[0], a) != 0) {
            fprintf(stderr, "ui: Ctrl+V did not attach the clipboard file\n");
            ok = false;
        }
        attach_clear();

        setenv("CLAYCORD_UI_DROP", b, 1);
        ui_frame(&p, dt);
        /* The same frame the drag is in also has to carry the hint: with the
         * flag never written, a drag over the window used to look like nothing
         * was going to happen. */
        if (!Clay_GetElementData(CLAY_ID("DropHint")).found) {
            fprintf(stderr, "ui: a drag over the window drew no drop hint\n");
            ok = false;
        }
        unsetenv("CLAYCORD_UI_DROP");
        ui_frame(&p, dt);
        if (Clay_GetElementData(CLAY_ID("DropHint")).found) {
            fprintf(stderr, "ui: the drop hint stayed after the drag\n");
            ok = false;
        }
        if (g_attach_count != 1 || strcmp(g_attach[0], b) != 0) {
            fprintf(stderr, "ui: a dropped file was not attached\n");
            ok = false;
        }
        attach_clear();
        remove(a);
        remove(b);
    }

    /* 6a-3. Ctrl+V with a *link* on the clipboard types it into the composer.
     * A link is not a file path, so the attachment attempt has to pass it on
     * rather than swallow it - this is the "cannot paste a link" report. */
    {
        const char *link = "https://example.com/watch?v=abc123";
        attach_clear();
        g_composer[0] = '\0';
        tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
        tf_set_caret(&g_tf_composer, 0, false);
        setenv("CLAYCORD_CLIPBOARD_TEXT", link, 1);
        g_focus = F_COMPOSER;
        p.ctrl = true;
        p.key_pressed['v'] = true;
        ui_frame(&p, dt);
        p.key_pressed['v'] = false;
        p.ctrl = false;
        ui_frame(&p, dt);
        unsetenv("CLAYCORD_CLIPBOARD_TEXT");
        if (strstr(g_composer, "example.com/watch") == NULL) {
            fprintf(stderr, "ui: Ctrl+V did not paste the link into the composer "
                            "(box is \"%s\")\n", g_composer);
            ok = false;
        }
        if (g_attach_count != 0) {
            fprintf(stderr, "ui: the link paste turned into an attachment\n");
            ok = false;
        }
        g_composer[0] = '\0';
        tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
        attach_clear();
    }

    /* 6a-3b. The composer's own menu. Right click in the message box opens it,
     * and its Paste row does what Ctrl+V does - there are two ways in, one
     * path through paste_into(). */
    {
        const char *text = "pasted from the menu";
        attach_clear();
        g_composer[0] = '\0';
        tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
        tf_set_caret(&g_tf_composer, 0, false);
        setenv("CLAYCORD_CLIPBOARD_TEXT", text, 1);

        ui_frame(&p, dt);   /* lay the composer out */
        if (!g_box_composer.found) {
            fprintf(stderr, "ui: the composer has no box to right click\n");
            ok = false;
        } else {
            p.mouse_x = g_box_composer.box.x + 20.0f;
            p.mouse_y = g_box_composer.box.y + g_box_composer.box.height * 0.5f;
            p.right_pressed = true;
            ui_frame(&p, dt);
            p.right_pressed = false;
            if (!g_comp_menu_open) {
                fprintf(stderr, "ui: right click in the composer did not open its menu\n");
                ok = false;
            }
            ui_frame(&p, dt);   /* lay the menu out */
            Clay_ElementData row = Clay_GetElementData(
                Clay_GetElementIdWithIndex(CLAY_STRING("CtxItem"), ACT_CM_PASTE));
            if (!row.found) {
                fprintf(stderr, "ui: the composer menu has no Paste row\n");
                ok = false;
            } else {
                p.mouse_x = row.boundingBox.x + row.boundingBox.width * 0.5f;
                p.mouse_y = row.boundingBox.y + row.boundingBox.height * 0.5f;
                p.mouse_pressed = true;
                p.mouse_down = true;
                ui_frame(&p, dt);
                p.mouse_pressed = false;
                p.mouse_down = false;
                ui_frame(&p, dt);
            }
            if (strcmp(g_composer, text) != 0) {
                fprintf(stderr, "ui: the Paste row did not paste (box is \"%s\")\n",
                        g_composer);
                ok = false;
            }
            if (g_comp_menu_open) {
                fprintf(stderr, "ui: the composer menu stayed open after pasting\n");
                ok = false;
            }
        }
        unsetenv("CLAYCORD_CLIPBOARD_TEXT");
        g_composer[0] = '\0';
        tf_sync(&g_tf_composer, g_composer, CONTENT_MAX);
        attach_clear();
    }

    /* 6a-4. A send puts a greyed-out row in the list before the server has
     * answered, and the row is a real message in the model (so the menu, the
     * scroll and the unread marker all treat it as one). */
    {
        char cid[32] = "";
        state_selected_channel_id(cid, sizeof cid);
        char pid[32] = "";
        if (!cid[0]) {
            fprintf(stderr, "ui: no channel to put a pending message in\n");
            ok = false;
        } else if (!state_add_pending_message(cid, "hello from the self-test",
                                              NULL, pid, sizeof pid) ||
                   !pid[0]) {
            fprintf(stderr, "ui: the pending message was not added\n");
            ok = false;
        } else {
            ui_frame(&p, dt);
            char text[CONTENT_MAX] = "", author[USERNAME_MAX] = "";
            bool self = false;
            if (!state_message_menu_info(cid, pid, text, sizeof text, author,
                                         sizeof author, &self) ||
                strcmp(text, "hello from the self-test") != 0 || !self) {
                fprintf(stderr, "ui: the pending row is not in the model\n");
                ok = false;
            }
            if (!Clay_GetElementData(Clay_GetElementIdWithIndex(
                    CLAY_STRING("MsgRow"), (uint32_t)(g_msg_count - 1))).found) {
                fprintf(stderr, "ui: the pending row was not drawn\n");
                ok = false;
            }
            state_remove_message(cid, pid);
            ui_frame(&p, dt);
            if (state_message_menu_info(cid, pid, text, sizeof text, NULL, 0, NULL)) {
                fprintf(stderr, "ui: the pending row outlived its send\n");
                ok = false;
            }
        }
    }

    /* 6b. The newest message must not be clipped at the bottom: with the list
     * scrolled to the end there has to be air between the last row and the
     * composer. This is the "last message cut in half" report. */
    {
        /* Enough messages that the list really scrolls, otherwise the check
         * below would pass on a channel that fits. */
        Message many;
        for (int i = 0; i < 40; i++) {
            memset(&many, 0, sizeof many);
            snprintf(many.id, sizeof many.id, "fill%02d", i);
            str_cpy(many.author_id, sizeof many.author_id, "ada");
            str_cpy(many.author_name, sizeof many.author_name, "ada");
            snprintf(many.timestamp, sizeof many.timestamp,
                     "2026-12-07T10:%02d:00.000000+00:00", i % 60);
            snprintf(many.content, sizeof many.content,
                     "Filler message %d, long enough to take a row of its own.", i);
            state_add_message("c1", &many);
        }
        state_select_guild(1);
        state_select_channel(0);
        for (int i = 0; i < 3; i++) ui_frame(&p, dt);
        scroll_to_bottom(CLAY_ID("Messages"));
        for (int i = 0; i < 3; i++) ui_frame(&p, dt);
        if (g_msg_count > 0 && g_box_composer.found) {
            Clay_ElementData last = Clay_GetElementData(g_msg[g_msg_count - 1].id);
            if (!last.found) {
                fprintf(stderr, "ui: the last message row has no box\n");
                ok = false;
            } else {
                float row_bottom = last.boundingBox.y + last.boundingBox.height;
                float gap = g_box_composer.box.y - row_bottom;
                if (gap < ui_f(10)) {
                    fprintf(stderr, "ui: the last message is clipped by the composer "
                                    "(gap %.1f px)\n", gap);
                    ok = false;
                }
            }
        }
    }

    /* 6g. Emoji as content: a message that is nothing but emoji is drawn as
     * pictures (bigger ones when there are few), a message with any text in it
     * is not, and a custom emoji of the server shows up in the picker as a
     * token that goes into the message. */
    {
        uint32_t emo[8];
        int two = emoji_only("\xF0\x9F\x98\x80\xF0\x9F\x98\x80", emo, 8);
        if (two != 2) {
            fprintf(stderr, "ui: an emoji-only message was not recognised (%d)\n", two);
            ok = false;
        }
        if (emoji_only("hi \xF0\x9F\x98\x80", emo, 8) != -1) {
            fprintf(stderr, "ui: a message with text in it became jumbo\n");
            ok = false;
        }
        if (emoji_size_for(1) <= emoji_size_for(40)) {
            fprintf(stderr, "ui: many emoji did not get smaller\n");
            ok = false;
        }

        /* The demo carries an emoji-only row. With a colour font it must come
         * out as pictures; without one the row has to fall back to text rather
         * than drawing nothing. */
        ui_frame(&p, dt);
        ui_frame(&p, dt);
        if (emoji_available() && g_big_emoji_count <= 0) {
            fprintf(stderr, "ui: no emoji were drawn as pictures\n");
            ok = false;
        }
        if (!emoji_available() && g_big_emoji_count > 0) {
            fprintf(stderr, "ui: jumbo emoji without a colour font\n");
            ok = false;
        }

        /* Grouping: the demo has two lines from one person inside one minute,
         * and the second one must be the compact row - no avatar, no name. */
        {
            int compact = 0;
            for (int i = 0; i < g_msg_count; i++)
                if (g_msg[i].compact) compact++;
            if (compact < 1) {
                fprintf(stderr, "ui: two lines in one minute were not grouped\n");
                ok = false;
            }
            /* ... and a row from somebody else must not have been swallowed. */
            if (compact >= g_msg_count) {
                fprintf(stderr, "ui: every row was grouped together\n");
                ok = false;
            }
        }

        /* The GIF drawer: a saved URL comes back after a reload, and only
         * http(s) is worth keeping. */
        {
            char cfg_gif[] = "/tmp/claycord-gifs-XXXXXX";
            char gif_dir[64] = "";
            if (mkdtemp(cfg_gif)) {
                snprintf(gif_dir, sizeof gif_dir, "%s", cfg_gif);
                const char *old_dir = getenv("CLAYCORD_CONFIG_DIR");
                char keep[512];
                str_cpy(keep, sizeof keep, old_dir ? old_dir : "");
                setenv("CLAYCORD_CONFIG_DIR", gif_dir, 1);
                if (!prefs_gif_add("https://example.com/cat.gif") ||
                    prefs_gif_add("not a url") ||
                    !prefs_gif_contains("https://example.com/cat.gif")) {
                    fprintf(stderr, "ui: a GIF favourite was not kept\n");
                    ok = false;
                }
                prefs_gifs_load();
                if (prefs_gif_count() != 1 ||
                    strcmp(prefs_gif(0), "https://example.com/cat.gif") != 0) {
                    fprintf(stderr, "ui: the GIF favourites did not survive a reload\n");
                    ok = false;
                }
                if (keep[0]) setenv("CLAYCORD_CONFIG_DIR", keep, 1);
                else unsetenv("CLAYCORD_CONFIG_DIR");
            }
        }

        /* A custom emoji delivered by the network thread becomes a picker cell
         * whose text is the token Discord understands. */
        GuildEmoji e;
        memset(&e, 0, sizeof e);
        str_cpy(e.id, sizeof e.id, "123456789012345678");
        str_cpy(e.name, sizeof e.name, "kekw");
        state_set_guild_emojis("g1", &e, 1);
        picker_custom_sync();
        if (g_pick_custom_count != 1 ||
            strcmp(picker_insert_text(0), "<:kekw:123456789012345678>") != 0) {
            fprintf(stderr, "ui: a custom emoji did not reach the picker ('%s')\n",
                    picker_insert_text(0));
            ok = false;
        }
        state_set_guild_emojis("g1", NULL, 0);
        picker_custom_sync();
        if (g_pick_custom_count != 0) {
            fprintf(stderr, "ui: the custom emoji list did not clear\n");
            ok = false;
        }
    }

    /* 6h. Names: display name or handle, switchable, and remembered. */
    {
        bool was = prefs_display_names();
        prefs_set_display_names(true);
        if (strcmp(prefs_person_name("Amal", "amal_97"), "Amal") != 0) {
            fprintf(stderr, "ui: display names are not used by default\n");
            ok = false;
        }
        prefs_set_display_names(false);
        if (strcmp(prefs_person_name("Amal", "amal_97"), "amal_97") != 0) {
            fprintf(stderr, "ui: the username switch did nothing\n");
            ok = false;
        }
        /* No handle (a group DM, a channel that never sent one): fall back. */
        if (strcmp(prefs_person_name("Amal", ""), "Amal") != 0) {
            fprintf(stderr, "ui: a missing username did not fall back\n");
            ok = false;
        }
        /* And the file on disk is what the next start reads. */
        prefs_load();
        if (prefs_display_names()) {
            fprintf(stderr, "ui: the names preference did not survive a reload\n");
            ok = false;
        }
        prefs_set_display_names(was);
    }

    /* 6h2. The renderer: the CPU path is the default, the choice survives a
     * restart, and the settings sheet that offers it fits the window. The last
     * one is not decoration - a sheet taller than the window is clamped by
     * Clay, which shrinks the rows and lets a wrapped line overlap the row
     * below it. */
    {
        bool was = prefs_renderer_gpu();
        if (was) {
            fprintf(stderr, "ui: the GPU renderer is on by default\n");
            ok = false;
        }
        prefs_set_renderer_gpu(true);
        prefs_load();
        if (!prefs_renderer_gpu()) {
            fprintf(stderr, "ui: the renderer choice did not survive a reload\n");
            ok = false;
        }
        prefs_set_renderer_gpu(false);
        prefs_load();
        if (prefs_renderer_gpu()) {
            fprintf(stderr, "ui: the renderer choice would not go back to the CPU\n");
            ok = false;
        }

        bool sheet_was = g_settings_open;
        g_settings_open = true;
        ui_frame(&p, dt);
        ui_frame(&p, dt);
        Clay_ElementData panel = Clay_GetElementData(CLAY_ID("SettingsPanel"));
        if (!panel.found) {
            fprintf(stderr, "ui: the settings sheet has no panel\n");
            ok = false;
        } else if (panel.boundingBox.y < 0.0f ||
                   panel.boundingBox.y + panel.boundingBox.height >
                       (float)p.height + 0.5f) {
            fprintf(stderr, "ui: the settings sheet is taller than the window "
                            "(%0.f > %d px)\n",
                    panel.boundingBox.height, p.height);
            ok = false;
        }
        g_settings_open = sheet_was;
        ui_frame(&p, dt);
        (void)was;
    }

    /* 6i. The model keeps a ceiling: quiet channels lose their history before
     * the open one does, and the rows that are left are the newest. */
    {
        Message m;
        memset(&m, 0, sizeof m);
        m.is_self = true;
        for (int i = 0; i < 40; i++) {
            snprintf(m.id, sizeof m.id, "trim%d", i);
            snprintf(m.timestamp, sizeof m.timestamp,
                     "2026-12-07T10:%02d:00.000000+00:00", i % 60);
            snprintf(m.content, sizeof m.content, "row %d", i);
            state_add_message("c2", &m);
            state_add_message("c3", &m);
        }
        size_t before = state_total_message_count();
        if (before < 80) {
            fprintf(stderr, "ui: the trim test could not add its rows (%zu)\n", before);
            ok = false;
        }
        char keep_id[32] = "";
        state_selected_channel_id(keep_id, sizeof keep_id);
        state_trim_other_channels(keep_id, 5);
        if (state_total_message_count() > before - 70) {
            fprintf(stderr, "ui: the quiet channels were not trimmed (%zu)\n",
                    state_total_message_count());
            ok = false;
        }
        /* The open channel keeps what it had. */
        size_t sel_rows = 0;
        {
            /* state_selected_message_count() is capped by what is rendered, so
             * count through the callback instead. */
            sel_rows = state_selected_message_count();
        }
        if (sel_rows == 0) {
            fprintf(stderr, "ui: trimming emptied the open channel\n");
            ok = false;
        }
        /* The global ceiling drops from the biggest non-selected channel. */
        size_t dropped = state_trim_total_messages(4);
        if (dropped == 0 && state_total_message_count() > 4) {
            fprintf(stderr, "ui: the message ceiling did not bring the model down\n");
            ok = false;
        }
    }

    /* 7. An idle window must stop redrawing, and any input must wake it up
     * again. Without this the loop is back to compositing the same frame
     * sixty times a second. */
    {
        ui_frame(&p, dt);
        (void)ui_need_frame(&p);   /* the first look may see the change above */
        if (ui_need_frame(&p)) {
            fprintf(stderr, "ui: an idle frame still asks to be redrawn\n");
            ok = false;
        }
        p.mouse_x += 3.0f;
        if (!ui_need_frame(&p)) {
            fprintf(stderr, "ui: moving the mouse did not wake the frame loop\n");
            ok = false;
        }
        (void)ui_need_frame(&p);
        ui_frame(&p, dt);
        (void)ui_need_frame(&p);
        p.key_pressed[PK_BACKSPACE] = true;
        if (!ui_need_frame(&p)) {
            fprintf(stderr, "ui: a key press did not wake the frame loop\n");
            ok = false;
        }
        p.key_pressed[PK_BACKSPACE] = false;
        (void)ui_need_frame(&p);
        ui_frame(&p, dt);
    }

    /* 8. A palette switch has to start a reveal and finish on the palette. */
    if (theme_set("light")) {
        if (!theme_transition_active()) {
            fprintf(stderr, "ui: switching to light did not start a reveal\n");
            ok = false;
        }
        for (int i = 0; i < 30; i++) ui_frame(&p, dt);
        if (theme_transition_active()) {
            fprintf(stderr, "ui: the palette reveal never finished\n");
            ok = false;
        }
        theme_set("dark");
        for (int i = 0; i < 30; i++) ui_frame(&p, dt);
    }

    /* 9. An empty channel that was just opened says "Loading messages..." over
     * a moving spinner instead of claiming there is nothing, and the spinner
     * keeps the frame loop awake while it is on screen. */
    {
        state_select_dm();
        for (int i = 0; i < 3; i++) ui_frame(&p, dt);
        if (state_selected_message_count() == 0) {
            if (!g_load_active) {
                fprintf(stderr, "ui: an empty channel was not marked as loading\n");
                ok = false;
            }
            if (!Clay_GetElementData(CLAY_ID("LoadingRow")).found) {
                fprintf(stderr, "ui: the loading row was never built\n");
                ok = false;
            }
            if (!g_spinner_visible) {
                fprintf(stderr, "ui: the spinner did not mark itself visible\n");
                ok = false;
            }
            (void)ui_need_frame(&p);
            if (!ui_need_frame(&p)) {
                fprintf(stderr, "ui: a spinner did not keep the frame loop awake\n");
                ok = false;
            }
        }
        /* Back to the channel with messages, for everything below. */
        state_select_guild(1);
        state_select_channel(0);
        for (int i = 0; i < 3; i++) ui_frame(&p, dt);
    }

    /* 10. Reacting updates the model at click time, and the gateway's echo for
     * our own reaction must not count it a second time. */
    {
        char cid[32] = "", mid[32] = "";
        state_selected_channel_id(cid, sizeof cid);
        state_oldest_message_id(cid, mid, sizeof mid);
        const char *emoji = "\xF0\x9F\x91\x8D";   /* thumbs up */
        int n = -1;
        bool me = false;
        state_reaction_mine(cid, mid, emoji, "", true);
        if (!state_reaction_info(cid, mid, emoji, "", &n, &me) || n != 1 || !me) {
            fprintf(stderr, "ui: our reaction did not show up at once (count %d)\n", n);
            ok = false;
        }
        /* The echo of our own PUT. */
        state_update_reaction(cid, mid, emoji, "", 1, true);
        state_reaction_info(cid, mid, emoji, "", &n, &me);
        if (n != 1) {
            fprintf(stderr, "ui: the gateway echo counted our reaction twice (%d)\n", n);
            ok = false;
        }
        /* Somebody else reacts to the same message. */
        state_update_reaction(cid, mid, emoji, "", 1, false);
        state_reaction_info(cid, mid, emoji, "", &n, NULL);
        if (n != 2) {
            fprintf(stderr, "ui: another user's reaction did not count (%d)\n", n);
            ok = false;
        }
        /* And taking ours back, with its echo. */
        state_reaction_mine(cid, mid, emoji, "", false);
        state_update_reaction(cid, mid, emoji, "", -1, true);
        state_reaction_info(cid, mid, emoji, "", &n, &me);
        if (n != 1 || me) {
            fprintf(stderr, "ui: taking our reaction back left %d/%d\n", n, (int)me);
            ok = false;
        }
    }

    /* 11. Pressing a chip toggles it: the same click that sends the request
     * moves the chip under the pointer. The chip has to be on screen for that,
     * so the reaction goes on the newest row - the one the view is pinned to. */
    {
        char cid[32] = "";
        state_selected_channel_id(cid, sizeof cid);
        char mid[32] = "";
        if (g_msg_count > 0) str_cpy(mid, sizeof mid, g_msg[g_msg_count - 1].id_str);
        const char *emoji = "\xF0\x9F\x98\x80";   /* grinning */
        int n = 0;
        bool me = false;
        ui_frame(&p, dt);
        ui_frame(&p, dt);
        if (mid[0]) {
            state_reaction_mine(cid, mid, emoji, "", true);
            for (int i = 0; i < 3; i++) ui_frame(&p, dt);
            int which = -1;
            for (int i = 0; i < g_react_slot_count; i++)
                if (strcmp(g_react_slot[i].message, mid) == 0 &&
                    strcmp(g_react_slot[i].emoji, emoji) == 0)
                    which = i;
            if (which < 0) {
                fprintf(stderr, "ui: the reaction chip was never laid out\n");
                ok = false;
            } else {
                Clay_ElementData chip = Clay_GetElementData(
                    Clay_GetElementIdWithIndex(CLAY_STRING("Reaction"),
                                               (uint32_t)which));
                if (!chip.found ||
                    !inside_box(chip.boundingBox, &p)) {
                    if (chip.found) {
                        p.mouse_x = chip.boundingBox.x + chip.boundingBox.width * 0.5f;
                        p.mouse_y = chip.boundingBox.y + chip.boundingBox.height * 0.5f;
                    }
                }
                if (chip.found) {
                    p.mouse_x = chip.boundingBox.x + chip.boundingBox.width * 0.5f;
                    p.mouse_y = chip.boundingBox.y + chip.boundingBox.height * 0.5f;
                    p.mouse_pressed = true;
                    p.mouse_down = true;
                    ui_frame(&p, dt);
                    p.mouse_pressed = false;
                    p.mouse_down = false;
                    ui_frame(&p, dt);
                    ui_frame(&p, dt);
                    if (state_reaction_info(cid, mid, emoji, "", &n, &me) || n != 0) {
                        fprintf(stderr, "ui: pressing our chip did not take the "
                                        "reaction back (%d)\n", n);
                        ok = false;
                    }
                }
            }
        }
    }

    /* 12. The picture menu has four rows; the panel has to be tall enough for
     * all of them, or the last one lands under the window edge (which is what
     * "Save to GIF Favourites" used to do). */
    {
        g_ctx_open = true;
        g_ctx_image = true;
        g_ctx_reactions = false;
        str_cpy(g_ctx_img_url, sizeof g_ctx_img_url, "http://example.invalid/a.png");
        g_ctx_x = (float)p.width * 0.5f;
        g_ctx_y = (float)p.height * 0.5f;
        ui_frame(&p, dt);
        ui_frame(&p, dt);
        Clay_ElementData menu = Clay_GetElementData(CLAY_ID("CtxMenu"));
        Clay_ElementData last = Clay_GetElementData(Clay_GetElementIdWithIndex(
            CLAY_STRING("CtxItem"), (uint32_t)ACT_IMG_FAVORITE));
        if (!menu.found || !last.found) {
            fprintf(stderr, "ui: the picture menu did not build\n");
            ok = false;
        } else {
            float bottom = last.boundingBox.y + last.boundingBox.height;
            if (bottom > menu.boundingBox.y + menu.boundingBox.height + 0.5f) {
                fprintf(stderr, "ui: the last row of the picture menu falls "
                                "outside the panel (%.0f > %.0f)\n",
                        bottom, menu.boundingBox.y + menu.boundingBox.height);
                ok = false;
            }
            if (bottom > (float)p.height) {
                fprintf(stderr, "ui: the picture menu runs off the window\n");
                ok = false;
            }
        }
        g_ctx_open = false;
        g_ctx_image = false;
        g_ctx_img_url[0] = '\0';
        for (int i = 0; i < 12; i++) ui_frame(&p, dt);
    }

    /* 13. A modal arrives: it is part-way in on the first frame, fully in a
     * few frames later, and it asks for frames while it travels. */
    {
        g_settings_open = false;
        ui_frame(&p, dt);
        g_settings_open = true;
        ui_frame(&p, dt);
        float t1 = pop_t(POP_SHEET);
        if (!(t1 > 0.0f && t1 < 1.0f)) {
            fprintf(stderr, "ui: the settings sheet did not animate in (%.2f)\n", t1);
            ok = false;
        }
        if (!g_pop_busy) {
            fprintf(stderr, "ui: a sheet in flight did not ask for frames\n");
            ok = false;
        }
        for (int i = 0; i < 30; i++) ui_frame(&p, dt);
        if (pop_t(POP_SHEET) != 1.0f) {
            fprintf(stderr, "ui: the settings sheet never finished arriving\n");
            ok = false;
        }
        g_settings_open = false;
        for (int i = 0; i < 30; i++) ui_frame(&p, dt);
    }

    /* 14. The user panel is pinned over the bottom of the sidebar. A press on
     * your own avatar, your name or the Settings button must not fall through
     * and select the DM that the row arithmetic finds at that height. */
    {
        state_select_dm();
        for (int i = 0; i < 3; i++) ui_frame(&p, dt);
        /* One DM is not the case that broke: with a long list, the row under
         * the panel's height is a real row, and *that* is what got opened. So
         * the list is filled until it runs under the panel. */
        char dm_gid[32] = "";
        {
            /* The "@" rail entry is the DM guild: speaks for itself. */
            for (int g = 0; g < 64; g++) {
                state_select_guild(g);
                if (state_selected_is_dm()) {
                    char id[32] = "";
                    state_selected_guild_id(id, sizeof id);
                    str_cpy(dm_gid, sizeof dm_gid, id);
                    break;
                }
            }
        }
        if (dm_gid[0]) {
            for (int i = 0; i < 24; i++) {
                char cid[64], name[32];
                snprintf(cid, sizeof cid, "%s", fs("%s%02d", dm_gid, i));
                snprintf(name, sizeof name, "%s", fs("person %d", i));
                state_add_channel(dm_gid, cid, name, 1, NULL);
            }
            state_select_dm();
            for (int i = 0; i < 3; i++) ui_frame(&p, dt);
        }
        char before[32] = "", after[32] = "";
        state_selected_channel_id(before, sizeof before);
        Clay_ElementData prof = Clay_GetElementData(CLAY_ID("Profile"));
        if (!prof.found) {
            fprintf(stderr, "ui: the user panel has no box to press\n");
            ok = false;
        } else if (before[0]) {
            /* The avatar half of the panel, well clear of the Settings button. */
            p.mouse_x = prof.boundingBox.x + ui_f(10);
            p.mouse_y = prof.boundingBox.y + prof.boundingBox.height * 0.5f;
            p.mouse_pressed = true;
            p.mouse_down = true;
            ui_frame(&p, dt);
            p.mouse_pressed = false;
            p.mouse_down = false;
            ui_frame(&p, dt);
            state_selected_channel_id(after, sizeof after);
            if (strcmp(before, after) != 0) {
                fprintf(stderr, "ui: pressing the user panel opened a DM "
                                "('%s' -> '%s')\n", before, after);
                ok = false;
            }
            if (g_settings_open) {
                fprintf(stderr, "ui: pressing the user panel opened settings\n");
                ok = false;
            }
        }
    }

    ui_shutdown();
    platform_shutdown(&p);
    state_clear();
    g_app.logged_in = false;
    g_focus = F_TOKEN;
    g_login_capture = false;
    if (have_cfg) {
        unsetenv("CLAYCORD_CONFIG_DIR");
        /* The store, and anything else the test wrote, lives here. */
        char cmd[160];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", cfg);
        if (system(cmd) != 0) { /* nothing useful to do */ }
    }

    if (ok)
        printf("ui self-test: ok (login, profiles, click, type, backspace, rail, "
               "settings, reply, attach, preview, drop hint, link paste, "
               "pending send, context menu, profile card, emoji, names, trim, "
               "idle, reveal, loading, reactions, chip toggle, menu height, "
               "modal arrival, user panel)\n");
    return ok;
}

void ui_input_stats(UiInputStats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (g_pl) {
        out->mouseX = g_pl->mouse_x;
        out->mouseY = g_pl->mouse_y;
        out->mouseDown = g_pl->mouse_down;
        out->windowFocused = g_pl->focused;
    }
    out->hovers = g_stat_hovers;
    out->clicks = g_stat_clicks;
    out->chars = g_stat_chars;
    out->keys = g_stat_keys;
    out->textEventsWork = g_saw_text;
    out->focusedField = g_focus;
}
