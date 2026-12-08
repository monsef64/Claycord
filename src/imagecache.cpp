/*
 * imagecache.c - background image download + decode for avatars, icons,
 * message attachments, embed pictures and animated GIFs.
 *
 * One worker thread, one mutex, a fixed table of slots. The UI thread only ever
 * touches the table through image_request()/image_pixels(), both of which take
 * the mutex for the length of a lookup, so a decoded bitmap can never be freed
 * underneath a draw call.
 */
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_NO_STDIO
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "imagecache.hpp"
#include "stb_image_write.h"  /* declarations only; the body lives in stb_impl.c */

#include "config.hpp"
#include "http.hpp"
#include "util.hpp"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define IMAGE_MAX      192
#define IMAGE_QUEUE    256
#define IMAGE_WORKERS  4
#define IMAGE_MAX_FRAMES 96

/* The decoder's ceiling. A message picture is drawn at a few hundred pixels,
 * so 1024 is plenty and keeps the cache small; the preview gets 2560, which is
 * full size for everything short of a 4K screenshot. */
#define INLINE_MAXDIM 1024
#define FULL_MAXDIM   2560

/* How much decoded picture the cache is allowed to hold. The slot count alone
 * was never the limit: 192 slots of a full-size preview is 26 MB each, so a
 * dozen opened pictures could quietly take a gigabyte. The budget is what the
 * cache actually keeps; the least recently used pictures go first when it is
 * full, and a "keep" argument protects the one being added. */
#define IMAGE_BUDGET_BYTES (96u * 1024u * 1024u)

enum { IMG_FREE = 0, IMG_QUEUED, IMG_LOADING, IMG_READY, IMG_FAILED };

typedef struct {
    char url[IMAGE_URL_MAX];
    unsigned char *px;      /* frame 0, followed by the other frames */
    int w, h;               /* size of one frame */
    int frames;
    int *delays;            /* milliseconds per frame, owned */
    int state;
    unsigned long last_used;
} ImageEntry;

static ImageEntry g_slots[IMAGE_MAX];
static size_t g_image_bytes;   /* decoded pixels currently held */

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
/* Bumped when a picture becomes drawable (see image_generation()). */
static unsigned long g_generation;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static pthread_t       g_threads[IMAGE_WORKERS];
static int             g_thread_count;
static bool            g_thread_live;
static bool            g_stop;
static int             g_workers_alive;

static char g_queue[IMAGE_QUEUE][IMAGE_URL_MAX];
static int  g_q_head, g_q_tail;

static unsigned long g_clock;

/* ---- image decode -------------------------------------------------------- */

static size_t entry_bytes(const ImageEntry *e);
static void free_slot(ImageEntry *e);
static void evict_to_budget(int keep, unsigned long now);

/* Take decoded frames and park them in a free (or recycled) slot. `px` is the
 * frame stack (frame n starts at n*w*h*4); `delays` is owned by the cache from
 * here on. */
static ImageId adopt_frames(unsigned char *px, int w, int h, int frames,
                            int *delays) {
    ImageId id = -1;
    pthread_mutex_lock(&g_mu);
    for (int i = 1; i < IMAGE_MAX; i++) {
        if (g_slots[i].state == IMG_FREE) { id = i; break; }
    }
    if (id < 0) {
        /* Full: drop the slot that has been unused the longest. */
        unsigned long best = ~0ul;
        for (int i = 1; i < IMAGE_MAX; i++) {
            if (g_slots[i].state != IMG_READY) continue;
            if (g_slots[i].last_used < best) { best = g_slots[i].last_used; id = i; }
        }
        if (id > 0) free_slot(&g_slots[id]);
    }
    if (id > 0) {
        g_slots[id].px = px;
        g_slots[id].w = w;
        g_slots[id].h = h;
        g_slots[id].frames = frames > 0 ? frames : 1;
        g_slots[id].delays = delays;
        g_slots[id].state = IMG_READY;
        g_slots[id].last_used = ++g_clock;
        g_slots[id].url[0] = '\0'; /* not reachable by URL any more */
        g_image_bytes += entry_bytes(&g_slots[id]);
        g_generation++;
        evict_to_budget(id, g_clock);
    }
    pthread_mutex_unlock(&g_mu);
    return id;
}

static ImageId adopt(unsigned char *px, int w, int h) {
    return adopt_frames(px, w, h, 1, NULL);
}

/* Bilinear resize of one RGBA frame, used to keep a 4K phone photo from
 * eating tens of megabytes in the cache. Alpha is interpolated like colour;
 * the pictures Discord serves are opaque or pre-multiplied UI art. */
static void resize_rgba(const unsigned char *src, int sw, int sh,
                        unsigned char *dst, int dw, int dh) {
    for (int y = 0; y < dh; y++) {
        float sy = ((float)y + 0.5f) * (float)sh / (float)dh - 0.5f;
        int y0 = (int)floorf(sy);
        float fy = sy - (float)y0;
        if (y0 < 0) { y0 = 0; fy = 0.0f; }
        int y1 = y0 + 1 < sh ? y0 + 1 : y0;
        for (int x = 0; x < dw; x++) {
            float sx = ((float)x + 0.5f) * (float)sw / (float)dw - 0.5f;
            int x0 = (int)floorf(sx);
            float fx = sx - (float)x0;
            if (x0 < 0) { x0 = 0; fx = 0.0f; }
            int x1 = x0 + 1 < sw ? x0 + 1 : x0;
            const unsigned char *p00 = src + ((size_t)y0 * sw + x0) * 4;
            const unsigned char *p10 = src + ((size_t)y0 * sw + x1) * 4;
            const unsigned char *p01 = src + ((size_t)y1 * sw + x0) * 4;
            const unsigned char *p11 = src + ((size_t)y1 * sw + x1) * 4;
            unsigned char *d = dst + ((size_t)y * dw + x) * 4;
            for (int c = 0; c < 4; c++) {
                float top = p00[c] + (p10[c] - p00[c]) * fx;
                float bot = p01[c] + (p11[c] - p01[c]) * fx;
                d[c] = (unsigned char)(top + (bot - top) * fy + 0.5f);
            }
        }
    }
}

/* Downscale a decoded frame stack until it fits `maxdim` on the long side and
 * a total pixel budget. Returns the new buffer (the old one is freed), or NULL
 * when the allocation fails. */
static unsigned char *limit_frames(unsigned char *px, int *w, int *h,
                                   int frames, int maxdim) {
    int side = maxdim;
    /* 96 frames at 1024x1024 would be 384 MB; keep a whole animation under
     * 16 M pixels (64 MB). */
    while (side > 32 &&
           (double)side * side * (double)frames > 16.0 * 1024.0 * 1024.0)
        side = side * 3 / 4;
    if (*w <= side && *h <= side && *w > 0 && *h > 0) return px;

    float sc = (float)side / (float)(*w > *h ? *w : *h);
    int dw = (int)((float)*w * sc);
    int dh = (int)((float)*h * sc);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    unsigned char *out = static_cast<unsigned char*>(malloc((size_t)dw * dh * 4u * (size_t)frames));
    if (!out) {
        stbi_image_free(px);
        return NULL;
    }
    for (int f = 0; f < frames; f++)
        resize_rgba(px + (size_t)f * *w * *h * 4, *w, *h,
                    out + (size_t)f * dw * dh * 4, dw, dh);
    stbi_image_free(px);
    *w = dw;
    *h = dh;
    return out;
}

/* Decode PNG/JPEG/GIF bytes. Large pictures are resized down instead of being
 * refused: a modern phone photo is 4000 px wide, and a thumbnail is all the
 * message list can show anyway. GIFs keep their animation: stb hands back all
 * frames stacked vertically plus one delay per frame. */
static ImageId decode_image(const unsigned char *data, int len, int maxdim) {
    if (!data || len <= 0) return 0;

    /* Refuse decompression bombs before stb allocates the bitmap. */
    int iw = 0, ih = 0, ic = 0;
    if (stbi_info_from_memory(data, len, &iw, &ih, &ic)) {
        if (iw <= 0 || ih <= 0 || iw > 16384 || ih > 16384) return 0;
    }

    if (len >= 6 && (memcmp(data, "GIF87a", 6) == 0 ||
                     memcmp(data, "GIF89a", 6) == 0)) {
        int *delays = NULL;
        int w = 0, h = 0, z = 0, n = 0;
        unsigned char *px = stbi_load_gif_from_memory(data, len, &delays, &w,
                                                      &h, &z, &n, 4);
        if (px) {
            if (w <= 0 || h <= 0 || z <= 0 || z > IMAGE_MAX_FRAMES) {
                stbi_image_free(px);
                free(delays);
                return 0;
            }
            px = limit_frames(px, &w, &h, z, maxdim);
            if (!px) {
                free(delays);
                return 0;
            }
            int *copy = (int *)malloc((size_t)z * sizeof(int));
            if (!copy) {
                stbi_image_free(px);
                free(delays);
                return 0;
            }
            for (int i = 0; i < z; i++) {
                int d = delays ? delays[i] : 100;
                if (d < 20) d = 100;      /* 0 is common; browsers choose */
                if (d > 2000) d = 2000;
                copy[i] = d;
            }
            free(delays);
            ImageId id = adopt_frames(px, w, h, z, copy);
            if (id <= 0) {
                stbi_image_free(px);
                free(copy);
            }
            return id;
        }
        free(delays);
        /* A malformed GIF can still have a usable first frame; fall through. */
    }

    int w = 0, h = 0, n = 0;
    unsigned char *px = stbi_load_from_memory(data, len, &w, &h, &n, 4);
    if (!px) return 0;
    if (w <= 0 || h <= 0) {
        stbi_image_free(px);
        return 0;
    }
    px = limit_frames(px, &w, &h, 1, maxdim);
    if (!px) return 0;
    ImageId id = adopt(px, w, h);
    if (id <= 0) stbi_image_free(px);
    return id;
}

ImageId image_load_png(const unsigned char *data, int len) {
    /* Message pictures are shown at up to a few hundred pixels; 1024 keeps a
     * retina-scale attachment sharp without letting a 4K photo through. */
    return decode_image(data, len, 1024);
}

/* Local files attached to a message: read, decode, remember. The cache is by
 * path so the composer can ask every frame without decoding every frame; a
 * failed decode is remembered as 0 too, for the same reason. */
typedef struct {
    char path[512];
    ImageId id;   /* 0 = tried and failed */
} FileEntry;

/* path -> id, so the composer can ask for a thumbnail every frame without
 * decoding every frame. A ring: the oldest entry is replaced, instead of the
 * whole table being emptied (which threw away the mapping for pictures that
 * were still on screen and re-decoded them). */
#define FILE_CACHE 32
static FileEntry g_files[FILE_CACHE];
static int g_file_count;
static int g_file_next;

static FileEntry *file_entry_for(const char *key) {
    for (int i = 0; i < g_file_count; i++)
        if (strcmp(g_files[i].path, key) == 0) return &g_files[i];
    FileEntry *e;
    if (g_file_count < FILE_CACHE) {
        e = &g_files[g_file_count++];
    } else {
        e = &g_files[g_file_next];
        g_file_next = (g_file_next + 1) % FILE_CACHE;
    }
    str_cpy(e->path, sizeof e->path, key);
    e->id = 0;
    return e;
}

static ImageId load_file_at(const char *path, int maxdim) {
    if (!path || !path[0]) return 0;

    char key[640];
    if (maxdim > INLINE_MAXDIM) snprintf(key, sizeof key, "%s#full", path);
    else str_cpy(key, sizeof key, path);

    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_file_count; i++) {
        if (strcmp(g_files[i].path, key) == 0) {
            ImageId id = g_files[i].id;
            pthread_mutex_unlock(&g_mu);
            return id;
        }
    }
    pthread_mutex_unlock(&g_mu);

    FILE *f = fopen(path, "rb");
    ImageId id = 0;
    if (f) {
        /* Attachments are capped at 8 MB by the composer; anything past this
         * is not a chat picture. */
        static unsigned char buf[8 * 1024 * 1024];
        size_t len = fread(buf, 1, sizeof buf, f);
        fclose(f);
        /* Screenshots, pasted pictures and GIFs all come through the same
         * decoder; a JPEG previews just like a PNG now. */
        id = decode_image(buf, (int)len, maxdim);
    }

    pthread_mutex_lock(&g_mu);
    FileEntry *e = file_entry_for(key);
    e->id = id;
    pthread_mutex_unlock(&g_mu);
    return id;
}

ImageId image_load_file(const char *path) {
    return load_file_at(path, INLINE_MAXDIM);
}

/* The preview's copy: no downscale, so "full size" means full size. */
ImageId image_load_file_full(const char *path) {
    return load_file_at(path, FULL_MAXDIM);
}

/* ---- accounting ---------------------------------------------------------- */

static size_t entry_bytes(const ImageEntry *e) {
    if (!e->px || e->w <= 0 || e->h <= 0) return 0;
    return (size_t)e->w * (size_t)e->h * 4u * (size_t)(e->frames > 0 ? e->frames : 1);
}

/* Free one slot's pixels (the caller holds the lock). */
static void free_slot(ImageEntry *e) {
    if (e->px) {
        size_t b = entry_bytes(e);
        g_image_bytes = g_image_bytes > b ? g_image_bytes - b : 0;
        free(e->px);
        e->px = NULL;
    }
    free(e->delays);
    e->delays = NULL;
    e->w = e->h = 0;
    e->frames = 1;
}

/* Drop least-recently-used pictures until the cache fits its budget again.
 * `keep` is the slot that must survive (the one just decoded). Pictures with
 * no URL are intermediate slots; they go first, they are never drawable. */
static void evict_to_budget(int keep, unsigned long now) {
    while (g_image_bytes > IMAGE_BUDGET_BYTES) {
        int best = -1;
        unsigned long oldest = ~0ul;
        for (int i = 1; i < IMAGE_MAX; i++) {
            if (i == keep || g_slots[i].state != IMG_READY) continue;
            if (!g_slots[i].px) continue;
            /* The picture on screen right now (used this frame) is the last
             * thing to go; everything else is fair game. */
            if (g_slots[i].last_used == now) continue;
            if (g_slots[i].last_used < oldest) {
                oldest = g_slots[i].last_used;
                best = i;
            }
        }
        if (best <= 0) break;   /* nothing left that may go */
        free_slot(&g_slots[best]);
        g_slots[best].state = IMG_FREE;
        g_slots[best].url[0] = '\0';
    }
}

/* ---- worker -------------------------------------------------------------- */

static bool queue_pop(char *out) {
    bool got = false;
    pthread_mutex_lock(&g_mu);
    while (g_q_head == g_q_tail && !g_stop) pthread_cond_wait(&g_cv, &g_mu);
    if (g_q_head != g_q_tail) {
        str_cpy(out, IMAGE_URL_MAX, g_queue[g_q_head]);
        g_q_head = (g_q_head + 1) % IMAGE_QUEUE;
        got = true;
    }
    pthread_mutex_unlock(&g_mu);
    return got;
}

/* The cache is keyed by a string. A scaled copy (see image_request_scaled())
 * is keyed "<url>#w<max>": the worker strips that suffix before the request and
 * shrinks what it decoded, so the slot only ever holds the small picture. */
/* A cache key may carry a suffix: "<url>#w<N>" for an inline copy that only
 * needs N pixels of width, "<url>#full" for the preview, which wants all the
 * resolution the decoder will give. The suffix must never reach the network -
 * it used to, which is why a message picture was requested as
 * ".../pic.png#w720" and answered 404. Returns the width limit (0 = full),
 * writes the real URL into `out` and reports a "#full" request in *full. */
static int key_split(const char *key, char *out, size_t out_sz, bool *full) {
    *full = false;
    size_t n = strlen(key);
    const char *hash = NULL;
    if (n > 2) {
        for (size_t i = n - 2; i > 0; i--)
            if (key[i] == '#' && (key[i + 1] == 'w' || key[i + 1] == 'f')) {
                hash = key + i;
                break;
            }
    }
    if (!hash) {
        str_cpy(out, out_sz, key);
        return 0;
    }
    if (hash[1] == 'w') {
        int w = atoi(hash + 2);
        if (w > 0) {
            size_t len = (size_t)(hash - key);
            if (len >= out_sz) len = out_sz - 1;
            memcpy(out, key, len);
            out[len] = '\0';
            return w;
        }
    } else if (strcmp(hash, "#full") == 0) {
        size_t len = (size_t)(hash - key);
        if (len >= out_sz) len = out_sz - 1;
        memcpy(out, key, len);
        out[len] = '\0';
        *full = true;
        return 0;
    }
    str_cpy(out, out_sz, key);
    return 0;
}



/* Box filter: average each source block into one destination pixel. */
static unsigned char *downscale_rgba(const unsigned char *src, int w, int h,
                                     int max_w, int *out_w, int *out_h) {
    if (!src || w <= max_w || max_w <= 0) return NULL;
    int nw = max_w;
    int nh = (int)((long)h * nw / w);
    if (nh < 1) nh = 1;
    unsigned char *dst = static_cast<unsigned char*>(malloc((size_t)nw * (size_t)nh * 4u));
    if (!dst) return NULL;
    for (int y = 0; y < nh; y++) {
        int y0 = (int)((long)y * h / nh), y1 = (int)((long)(y + 1) * h / nh);
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < nw; x++) {
            int x0 = (int)((long)x * w / nw), x1 = (int)((long)(x + 1) * w / nw);
            if (x1 <= x0) x1 = x0 + 1;
            unsigned long r = 0, g = 0, b = 0, a = 0, n = 0;
            for (int sy = y0; sy < y1 && sy < h; sy++) {
                const unsigned char *row = src + (size_t)sy * (size_t)w * 4u;
                for (int sx = x0; sx < x1 && sx < w; sx++) {
                    const unsigned char *p = row + (size_t)sx * 4u;
                    r += p[0]; g += p[1]; b += p[2]; a += p[3]; n++;
                }
            }
            unsigned char *d = dst + ((size_t)y * (size_t)nw + (size_t)x) * 4u;
            if (n) {
                d[0] = (unsigned char)(r / n);
                d[1] = (unsigned char)(g / n);
                d[2] = (unsigned char)(b / n);
                d[3] = (unsigned char)(a / n);
            } else {
                d[0] = d[1] = d[2] = d[3] = 0;
            }
        }
    }
    *out_w = nw;
    *out_h = nh;
    return dst;
}

static void *worker(void *arg) {
    (void)arg;
    char url[IMAGE_URL_MAX];
    while (queue_pop(url)) {
        char fetch_url[IMAGE_URL_MAX];
        bool full = false;
        int max_w = key_split(url, fetch_url, sizeof fetch_url, &full);
        const char *hdrs[] = {"Accept: image/png,image/*",
                              "User-Agent: " DISCORD_USER_AGENT};
        HttpResponse r;
        unsigned char *png = NULL;
        int png_len = 0;

        if (http_request("GET", fetch_url, NULL, hdrs, 2, &r) && r.ok &&
            r.code == 200 && r.body && r.body_len > 8) {
            png = (unsigned char *)r.body;
            png_len = (int)r.body_len;
        }

        ImageId id = png ? decode_image(png, png_len,
                                        full ? FULL_MAXDIM : INLINE_MAXDIM)
                         : 0;
        http_response_free(&r);

        pthread_mutex_lock(&g_mu);
        for (int i = 1; i < IMAGE_MAX; i++) {
            if (g_slots[i].url[0] && strcmp(g_slots[i].url, url) == 0 &&
                g_slots[i].state == IMG_LOADING) {
                if (id > 0) {
                    fprintf(stderr, "image: loaded %dx%d %s\n",
                            g_slots[id].w, g_slots[id].h, url);
                    /* image_load_png() picked the first free slot; move the
                     * pixels onto the slot that owns this URL so image_request()
                     * finds them. */
                    g_slots[i].px = g_slots[id].px;
                    g_slots[i].w = g_slots[id].w;
                    g_slots[i].h = g_slots[id].h;
                    g_slots[i].frames = g_slots[id].frames;
                    g_slots[i].delays = g_slots[id].delays;
                    g_slots[i].state = IMG_READY;
                    g_slots[i].last_used = ++g_clock;
                    g_slots[id].px = NULL;
                    g_slots[id].delays = NULL;
                    g_slots[id].state = IMG_FREE;
                    /* A scaled request keeps only the small copy: the full
                     * picture is decoded again if the preview asks for it. */
                    if (max_w > 0 && g_slots[i].w > max_w) {
                        int nw = 0, nh = 0;
                        unsigned char *small = downscale_rgba(g_slots[i].px,
                                                              g_slots[i].w,
                                                              g_slots[i].h, max_w,
                                                              &nw, &nh);
                        if (small) {
                            size_t was = entry_bytes(&g_slots[i]);
                            free(g_slots[i].px);
                            g_slots[i].px = small;
                            g_slots[i].w = nw;
                            g_slots[i].h = nh;
                            size_t now_b = entry_bytes(&g_slots[i]);
                            g_image_bytes = g_image_bytes > was
                                                ? g_image_bytes - was + now_b
                                                : now_b;
                        }
                    }
                } else {
                    g_slots[i].state = IMG_FAILED;
                }
                /* The decode adopted a temporary slot before this one owned
                 * the pixels; bump again so a UI that already consumed the
                 * first bump still sees the picture arrive. */
                g_generation++;
                break;
            }
        }
        pthread_mutex_unlock(&g_mu);
    }

    pthread_mutex_lock(&g_mu);
    if (--g_workers_alive <= 0) pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

/* ---- public API ---------------------------------------------------------- */

void image_init(void) {
    pthread_mutex_lock(&g_mu);
    bool start = !g_thread_live;
    if (start) {
        g_thread_live = true;
        g_thread_count = 0;
        g_workers_alive = 0;
    }
    pthread_mutex_unlock(&g_mu);
    if (!start) return;

    /* A pool, not one thread: a channel full of screenshots used to arrive one
     * picture per round trip, in the order they were asked for, which is what
     * "images take forever to show up" was. Four downloads in flight is enough
     * to fill the cache of a screenful before the reader gets there, and every
     * worker shares the one queue. */
    for (int i = 0; i < IMAGE_WORKERS; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, worker, NULL) != 0) break;
        pthread_mutex_lock(&g_mu);
        g_threads[g_thread_count++] = t;
        g_workers_alive++;
        pthread_mutex_unlock(&g_mu);
    }
    pthread_mutex_lock(&g_mu);
    int started = g_thread_count;
    if (started == 0) g_thread_live = false;
    pthread_mutex_unlock(&g_mu);
    if (started == 0) fprintf(stderr, "claycord: could not start the image threads\n");
}

void image_shutdown(void) {
    pthread_mutex_lock(&g_mu);
    if (!g_thread_live) { pthread_mutex_unlock(&g_mu); return; }
    g_stop = true;
    pthread_cond_broadcast(&g_cv);

    /* A download in flight can sit in a 10 s socket timeout; quitting must not
     * wait for it. Give the pool two seconds, then leave what is left detached
     * - the process is on its way out anyway. */
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 2;
    while (g_workers_alive > 0) {
        if (pthread_cond_timedwait(&g_cv, &g_mu, &deadline) != 0) break;
    }
    bool joined = g_workers_alive == 0;
    int n = g_thread_count;
    pthread_t threads[IMAGE_WORKERS];
    memcpy(threads, g_threads, sizeof threads);
    pthread_mutex_unlock(&g_mu);

    for (int i = 0; i < n; i++) {
        if (joined) pthread_join(threads[i], NULL);
        else pthread_detach(threads[i]);
    }

    pthread_mutex_lock(&g_mu);
    g_workers_alive = 0;
    g_thread_count = 0;
    for (int i = 1; i < IMAGE_MAX; i++) {
        free_slot(&g_slots[i]);
        memset(&g_slots[i], 0, sizeof g_slots[i]);
    }
    g_image_bytes = 0;
    g_thread_live = false;
    g_q_head = g_q_tail = 0;
    pthread_mutex_unlock(&g_mu);
}

unsigned long image_generation(void) {
    pthread_mutex_lock(&g_mu);
    unsigned long v = g_generation;
    pthread_mutex_unlock(&g_mu);
    return v;
}

static ImageId request_key(const char *url) {
    if (!url || !url[0]) return -1;

    pthread_mutex_lock(&g_mu);
    for (int i = 1; i < IMAGE_MAX; i++) {
        if (g_slots[i].url[0] && strcmp(g_slots[i].url, url) == 0) {
            ImageId id = -1;
            if (g_slots[i].state == IMG_READY) {
                g_slots[i].last_used = ++g_clock;
                id = i;
            } else if (g_slots[i].state != IMG_FAILED) {
                id = 0;
            }
            pthread_mutex_unlock(&g_mu);
            return id;
        }
    }

    int slot = -1;
    for (int i = 1; i < IMAGE_MAX; i++)
        if (g_slots[i].state == IMG_FREE) { slot = i; break; }
    if (slot < 0) {
        unsigned long best = ~0ul;
        for (int i = 1; i < IMAGE_MAX; i++) {
            if (g_slots[i].state != IMG_READY) continue;
            if (g_slots[i].last_used < best) { best = g_slots[i].last_used; slot = i; }
        }
        if (slot > 0) free_slot(&g_slots[slot]);
    }
    if (slot <= 0) { pthread_mutex_unlock(&g_mu); return -1; }

    str_cpy(g_slots[slot].url, IMAGE_URL_MAX, url);
    g_slots[slot].state = IMG_QUEUED;
    g_slots[slot].px = NULL;
    g_slots[slot].delays = NULL;
    g_slots[slot].frames = 1;
    g_slots[slot].w = g_slots[slot].h = 0;
    g_slots[slot].last_used = ++g_clock;

    int next = (g_q_tail + 1) % IMAGE_QUEUE;
    if (next != g_q_head) {
        str_cpy(g_queue[g_q_tail], IMAGE_URL_MAX, url);
        g_q_tail = next;
        g_slots[slot].state = IMG_LOADING;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
        return 0;
    }

    /* Queue full: give the slot back so the next frame can ask again instead
     * of leaving a request that will never be downloaded. */
    g_slots[slot].state = IMG_FREE;
    g_slots[slot].url[0] = '\0';
    pthread_mutex_unlock(&g_mu);
    return -1;
}

ImageId image_request(const char *url) { return request_key(url); }

ImageId image_request_full(const char *url) {
    if (!url || !url[0]) return -1;
    char key[IMAGE_URL_MAX];
    snprintf(key, sizeof key, "%s#full", url);
    return request_key(key);
}

ImageId image_request_scaled(const char *url, int max_w) {
    if (!url || !url[0] || max_w <= 0) return image_request(url);
    char key[IMAGE_URL_MAX];
    snprintf(key, sizeof key, "%s#w%d", url, max_w);
    return request_key(key);
}

size_t image_cache_bytes(void) { return g_image_bytes; }

void image_forget_id(ImageId id) {
    if (id <= 0 || id >= IMAGE_MAX) return;
    pthread_mutex_lock(&g_mu);
    if (g_slots[id].state == IMG_READY || g_slots[id].state == IMG_LOADING) {
        free_slot(&g_slots[id]);
        g_slots[id].state = IMG_FREE;
        g_slots[id].url[0] = '\0';
    }
    pthread_mutex_unlock(&g_mu);
}

void image_forget(const char *key) {
    if (!key || !key[0]) return;
    pthread_mutex_lock(&g_mu);
    for (int i = 1; i < IMAGE_MAX; i++) {
        if (!g_slots[i].url[0] || strcmp(g_slots[i].url, key) != 0) continue;
        free_slot(&g_slots[i]);
        memset(&g_slots[i], 0, sizeof g_slots[i]);
        g_generation++;
        break;
    }
    pthread_mutex_unlock(&g_mu);
}

const unsigned char *image_pixels(ImageId id, int *w, int *h) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (id <= 0 || id >= IMAGE_MAX) return NULL;

    pthread_mutex_lock(&g_mu);
    const unsigned char *px = NULL;
    if (g_slots[id].state == IMG_READY) {
        g_slots[id].last_used = ++g_clock;
        px = g_slots[id].px;
        if (w) *w = g_slots[id].w;
        if (h) *h = g_slots[id].h;
    }
    pthread_mutex_unlock(&g_mu);
    return px;
}

int image_frame_count(ImageId id) {
    if (id <= 0 || id >= IMAGE_MAX) return 0;
    pthread_mutex_lock(&g_mu);
    int n = 0;
    if (g_slots[id].state == IMG_READY) n = g_slots[id].frames;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int image_frame_delay(ImageId id, int frame) {
    if (id <= 0 || id >= IMAGE_MAX) return 0;
    pthread_mutex_lock(&g_mu);
    int d = 0;
    if (g_slots[id].state == IMG_READY && frame >= 0 &&
        frame < g_slots[id].frames) {
        d = g_slots[id].delays ? g_slots[id].delays[frame] : 100;
    }
    pthread_mutex_unlock(&g_mu);
    return d;
}

int image_frame_at(ImageId id, double ms) {
    if (id <= 0 || id >= IMAGE_MAX) return 0;
    pthread_mutex_lock(&g_mu);
    int frame = 0;
    if (g_slots[id].state == IMG_READY && g_slots[id].frames > 1) {
        double total = 0.0;
        for (int i = 0; i < g_slots[id].frames; i++)
            total += g_slots[id].delays ? g_slots[id].delays[i] : 100;
        if (total > 0.0) {
            double t = fmod(ms, total);
            if (t < 0.0) t += total;
            for (int i = 0; i < g_slots[id].frames; i++) {
                double d = g_slots[id].delays ? g_slots[id].delays[i] : 100;
                if (t < d) { frame = i; break; }
                t -= d;
                frame = i;
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
    return frame;
}

const unsigned char *image_frame_pixels(ImageId id, int frame, int *w, int *h) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (id <= 0 || id >= IMAGE_MAX) return NULL;

    pthread_mutex_lock(&g_mu);
    const unsigned char *px = NULL;
    ImageEntry *e = &g_slots[id];
    if (e->state == IMG_READY && frame >= 0 && frame < e->frames) {
        e->last_used = ++g_clock;
        px = e->px + (size_t)frame * (size_t)e->w * (size_t)e->h * 4u;
        if (w) *w = e->w;
        if (h) *h = e->h;
    }
    pthread_mutex_unlock(&g_mu);
    return px;
}

bool image_animation_active(void) {
    pthread_mutex_lock(&g_mu);
    bool any = false;
    for (int i = 1; i < IMAGE_MAX && !any; i++)
        if (g_slots[i].state == IMG_READY && g_slots[i].frames > 1) any = true;
    pthread_mutex_unlock(&g_mu);
    return any;
}

bool image_write_test_png(const char *path) {
    if (!path || !path[0]) return false;
    unsigned char px[4 * 4 * 4];
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            unsigned char *q = px + (y * 4 + x) * 4;
            q[0] = (unsigned char)(x * 60 + 20);
            q[1] = (unsigned char)(y * 60 + 10);
            q[2] = 90;
            q[3] = 255;
        }
    }
    return stbi_write_png(path, 4, 4, 4, px, 4 * 4) != 0;
}

/* ---- self test ----------------------------------------------------------- */

bool image_selftest(void) {
    /* A 4x4 RGBA PNG (four distinct quadrants), decoded through the same path
     * the worker uses. Embedded so the check needs no network and no encoder:
     * stb_image_write is only compiled into stb_impl.c for --screenshot. */
    static const unsigned char png[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04,
    0x08, 0x06, 0x00, 0x00, 0x00, 0xa9, 0xf1, 0x9e, 0x7e, 0x00, 0x00, 0x00,
    0x32, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x15, 0xc8, 0xa1, 0x01, 0x00,
    0x20, 0x0c, 0x04, 0xb1, 0x6a, 0x74, 0x67, 0xaa, 0x46, 0x33, 0x4e, 0xf5,
    0xcf, 0x84, 0xfe, 0xad, 0xe0, 0x2a, 0x62, 0x12, 0xb9, 0xce, 0xdb, 0x10,
    0x8c, 0xc8, 0x22, 0x20, 0xb8, 0x26, 0x9a, 0x80, 0xe0, 0x9e, 0xb8, 0x04,
    0x04, 0xe3, 0x03, 0x2c, 0x28, 0x22, 0xb1, 0x3b, 0x86, 0x15, 0xf2, 0x00,
    0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82,
    };
    ImageId id = image_load_png(png, (int)sizeof png);
    if (id <= 0) { fprintf(stderr, "image: PNG decode failed\n"); return false; }

    int w = 0, h = 0;
    const unsigned char *px = image_pixels(id, &w, &h);
    bool ok = px && w == 4 && h == 4;
    if (ok) {
        for (int y = 0; y < 4 && ok; y++) {
            for (int x = 0; x < 4 && ok; x++) {
                const unsigned char *q = px + (y * 4 + x) * 4;
                if (q[0] != (unsigned char)(x * 60 + 20) ||
                    q[1] != (unsigned char)(y * 60 + 10) || q[2] != 90 || q[3] != 255) {
                    fprintf(stderr, "image: pixel (%d,%d) is %u,%u,%u,%u\n", x, y,
                            q[0], q[1], q[2], q[3]);
                    ok = false;
                }
            }
        }
    } else if (!px) {
        fprintf(stderr, "image: decoded image is not readable\n");
    }

    /* An animated GIF: two 8x8 frames (red, green), 100 ms each. */
    static const unsigned char gif[] = {
        0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x08, 0x00, 0x08, 0x00, 0x81, 0x00,
        0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x21, 0xff, 0x0b, 0x4e, 0x45, 0x54, 0x53, 0x43, 0x41, 0x50, 0x45,
        0x32, 0x2e, 0x30, 0x03, 0x01, 0x00, 0x00, 0x00, 0x21, 0xf9, 0x04, 0x00,
        0x0a, 0x00, 0x00, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x08,
        0x00, 0x00, 0x08, 0x0f, 0x00, 0x01, 0x08, 0x1c, 0x48, 0xb0, 0xa0, 0xc1,
        0x83, 0x08, 0x13, 0x2a, 0x4c, 0x18, 0x10, 0x00, 0x21, 0xf9, 0x04, 0x01,
        0x0a, 0x00, 0x01, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x08,
        0x00, 0x81, 0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x08, 0x0f, 0x00, 0x01, 0x08, 0x1c, 0x48, 0xb0, 0xa0, 0xc1,
        0x83, 0x08, 0x13, 0x2a, 0x4c, 0x18, 0x10, 0x00, 0x3b,
    };
    ImageId gid = image_load_png(gif, (int)sizeof gif);
    if (gid <= 0) {
        fprintf(stderr, "image: GIF decode failed\n");
        return false;
    }
    if (image_frame_count(gid) != 2) {
        fprintf(stderr, "image: GIF has %d frame(s), wanted 2\n",
                image_frame_count(gid));
        ok = false;
    }
    int gw = 0, gh = 0;
    const unsigned char *f0 = image_frame_pixels(gid, 0, &gw, &gh);
    const unsigned char *f1 = image_frame_pixels(gid, 1, &gw, &gh);
    if (!f0 || !f1 || gw != 8 || gh != 8) {
        fprintf(stderr, "image: GIF frames are not readable\n");
        ok = false;
    } else if (f0[0] < 200 || f1[1] < 200) {
        fprintf(stderr, "image: GIF frame colours are wrong (%u,%u,%u / %u,%u,%u)\n",
                f0[0], f0[1], f0[2], f1[0], f1[1], f1[2]);
        ok = false;
    }
    if (image_frame_delay(gid, 0) != 100) {
        fprintf(stderr, "image: GIF delay is %d ms, wanted 100\n",
                image_frame_delay(gid, 0));
        ok = false;
    }
    if (image_frame_at(gid, 50.0) != 0 || image_frame_at(gid, 150.0) != 1) {
        fprintf(stderr, "image: GIF frame timing is wrong\n");
        ok = false;
    }
    if (!image_animation_active()) {
        fprintf(stderr, "image: the GIF did not report an active animation\n");
        ok = false;
    }

    /* Accounting: what the cache says it holds has to be the pictures that are
     * really there, and dropping one has to give the bytes back (this is what
     * keeps a long session from growing without a limit). */
    if (ok) {
        size_t held = image_cache_bytes();
        size_t want = (size_t)(4 * 4 * 4) + (size_t)(8 * 8 * 4 * 2);
        if (held < want) {
            fprintf(stderr, "image: cache accounts %zu bytes, holds %zu\n", held, want);
            ok = false;
        } else {
            image_forget_id(gid);
            if (image_cache_bytes() >= held ||
                image_cache_bytes() != held - (size_t)(8 * 8 * 4 * 2)) {
                fprintf(stderr, "image: dropping a GIF did not return its bytes\n");
                ok = false;
            }
            if (image_pixels(gid, &gw, &gh) != NULL) {
                fprintf(stderr, "image: a dropped picture is still readable\n");
                ok = false;
            }
        }
    }

    if (ok) printf("image self-test: ok (PNG/GIF decode, animation, cache)\n");
    return ok;
}
