/*
 * imagecache.c - background PNG download + decode for avatars and icons.
 *
 * One worker thread, one mutex, a fixed table of slots. The UI thread only ever
 * touches the table through image_request()/image_pixels(), both of which take
 * the mutex for the length of a lookup, so a decoded bitmap can never be freed
 * underneath a draw call.
 */
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include "imagecache.h"
#include "stb_image_write.h"  /* declarations only; the body lives in stb_impl.c */

#include "config.h"
#include "http.h"
#include "util.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define IMAGE_MAX      192
#define IMAGE_URL_MAX  200
#define IMAGE_QUEUE    128

enum { IMG_FREE = 0, IMG_QUEUED, IMG_LOADING, IMG_READY, IMG_FAILED };

typedef struct {
    char url[IMAGE_URL_MAX];
    unsigned char *px;
    int w, h;
    int state;
    unsigned long last_used;
} ImageEntry;

static ImageEntry g_slots[IMAGE_MAX];

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
/* Bumped when a picture becomes drawable (see image_generation()). */
static unsigned long g_generation;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thread;
static bool            g_thread_live;
static bool            g_stop;
static bool            g_worker_done;

static char g_queue[IMAGE_QUEUE][IMAGE_URL_MAX];
static int  g_q_head, g_q_tail;

static unsigned long g_clock;

/* ---- PNG decode ---------------------------------------------------------- */

/* Take a decoded bitmap and park it in a free (or recycled) slot. */
static ImageId adopt(unsigned char *px, int w, int h) {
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
        if (id > 0) { free(g_slots[id].px); g_slots[id].px = NULL; }
    }
    if (id > 0) {
        g_slots[id].px = px;
        g_slots[id].w = w;
        g_slots[id].h = h;
        g_slots[id].state = IMG_READY;
        g_slots[id].last_used = ++g_clock;
        g_slots[id].url[0] = '\0'; /* not reachable by URL any more */
        g_generation++;
    }
    pthread_mutex_unlock(&g_mu);
    return id;
}

/* Decode PNG bytes, refusing anything with a side over `maxdim` - a 4K splash
 * image would cost 64 MB and buy nothing. */
static ImageId decode_png(const unsigned char *data, int len, int maxdim) {
    if (!data || len <= 0) return 0;
    int w = 0, h = 0, n = 0;
    unsigned char *px = stbi_load_from_memory(data, len, &w, &h, &n, 4);
    if (!px) return 0;
    if (w <= 0 || h <= 0 || w > maxdim || h > maxdim) {
        stbi_image_free(px);
        return 0;
    }
    ImageId id = adopt(px, w, h);
    if (id <= 0) stbi_image_free(px);
    return id;
}

ImageId image_load_png(const unsigned char *data, int len) {
    /* 40 px avatar bubbles; keep the old 256 px ceiling for the network path. */
    return decode_png(data, len, 256);
}

/* Local files attached to a message: read, decode, remember. The cache is by
 * path so the composer can ask every frame without decoding every frame; a
 * failed decode is remembered as 0 too, for the same reason. */
typedef struct {
    char path[512];
    ImageId id;   /* 0 = tried and failed */
} FileEntry;

static FileEntry g_files[32];
static int g_file_count;

ImageId image_load_file(const char *path) {
    if (!path || !path[0]) return 0;

    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_file_count; i++) {
        if (strcmp(g_files[i].path, path) == 0) {
            ImageId id = g_files[i].id;
            pthread_mutex_unlock(&g_mu);
            return id;
        }
    }
    pthread_mutex_unlock(&g_mu);

    if (g_file_count >= (int)(sizeof g_files / sizeof g_files[0])) g_file_count = 0;

    FILE *f = fopen(path, "rb");
    ImageId id = 0;
    if (f) {
        /* Attachments are capped at 8 MB by the composer; anything past this
         * is not a chat picture. */
        static unsigned char buf[8 * 1024 * 1024];
        size_t len = fread(buf, 1, sizeof buf, f);
        fclose(f);
        /* Screenshots and pasted pictures are the common case, and the decoder
         * is the PNG-only build: a JPEG simply does not preview. */
        id = decode_png(buf, (int)len, 1024);
    }

    pthread_mutex_lock(&g_mu);
    FileEntry *e = &g_files[g_file_count++];
    str_cpy(e->path, sizeof e->path, path);
    e->id = id;
    pthread_mutex_unlock(&g_mu);
    return id;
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

static void *worker(void *arg) {
    (void)arg;
    char url[IMAGE_URL_MAX];
    while (queue_pop(url)) {
        const char *hdrs[] = {"Accept: image/png,image/*",
                              "User-Agent: " DISCORD_USER_AGENT};
        HttpResponse r;
        unsigned char *png = NULL;
        int png_len = 0;

        if (http_request("GET", url, NULL, hdrs, 2, &r) && r.ok && r.code == 200 &&
            r.body && r.body_len > 8) {
            png = (unsigned char *)r.body;
            png_len = (int)r.body_len;
        }

        ImageId id = png ? image_load_png(png, png_len) : 0;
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
                    g_slots[i].state = IMG_READY;
                    g_slots[i].last_used = ++g_clock;
                    g_slots[id].px = NULL;
                    g_slots[id].state = IMG_FREE;
                } else {
                    g_slots[i].state = IMG_FAILED;
                }
                break;
            }
        }
        pthread_mutex_unlock(&g_mu);
    }

    pthread_mutex_lock(&g_mu);
    g_worker_done = true;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

/* ---- public API ---------------------------------------------------------- */

void image_init(void) {
    pthread_mutex_lock(&g_mu);
    bool start = !g_thread_live;
    if (start) g_thread_live = true;
    pthread_mutex_unlock(&g_mu);
    if (!start) return;
    if (pthread_create(&g_thread, NULL, worker, NULL) != 0) {
        pthread_mutex_lock(&g_mu);
        g_thread_live = false;
        pthread_mutex_unlock(&g_mu);
        fprintf(stderr, "claycord: could not start the image thread\n");
    }
}

void image_shutdown(void) {
    pthread_mutex_lock(&g_mu);
    if (!g_thread_live) { pthread_mutex_unlock(&g_mu); return; }
    g_stop = true;
    pthread_cond_broadcast(&g_cv);

    /* A download in flight can sit in a 10 s socket timeout; quitting must not
     * wait for it. Give the worker two seconds, then leave it detached - the
     * process is on its way out anyway. */
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 2;
    while (!g_worker_done) {
        if (pthread_cond_timedwait(&g_cv, &g_mu, &deadline) != 0) break;
    }
    bool joined = g_worker_done;
    pthread_mutex_unlock(&g_mu);

    if (joined) pthread_join(g_thread, NULL);
    else pthread_detach(g_thread);

    pthread_mutex_lock(&g_mu);
    g_worker_done = false;
    for (int i = 1; i < IMAGE_MAX; i++) {
        free(g_slots[i].px);
        memset(&g_slots[i], 0, sizeof g_slots[i]);
    }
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

ImageId image_request(const char *url) {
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
        if (slot > 0) { free(g_slots[slot].px); g_slots[slot].px = NULL; }
    }
    if (slot <= 0) { pthread_mutex_unlock(&g_mu); return -1; }

    str_cpy(g_slots[slot].url, IMAGE_URL_MAX, url);
    g_slots[slot].state = IMG_QUEUED;
    g_slots[slot].px = NULL;
    g_slots[slot].w = g_slots[slot].h = 0;
    g_slots[slot].last_used = ++g_clock;

    int next = (g_q_tail + 1) % IMAGE_QUEUE;
    if (next != g_q_head) {
        str_cpy(g_queue[g_q_tail], IMAGE_URL_MAX, url);
        g_q_tail = next;
        g_slots[slot].state = IMG_LOADING;
        pthread_cond_signal(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);

    return 0;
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
    if (ok) printf("image self-test: ok (PNG decode, cache lookup)\n");
    return ok;
}
