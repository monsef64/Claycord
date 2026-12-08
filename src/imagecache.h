/*
 * imagecache.h - the background image store: avatars, icons, attachments,
 * embed pictures and animated GIFs.
 *
 * Discord sends avatars and guild icons as *hashes* on the user/guild object;
 * the pixels live on the CDN. The UI thread must never block on a network
 * fetch, so the cache owns one worker thread: image_request() hands a URL over
 * and returns an id immediately, the worker downloads + decodes it in the
 * background, and image_pixels() starts returning data a frame or two later.
 *
 * PNG, JPEG and GIF are decoded (stb_image). A GIF keeps every frame and its
 * per-frame delay, so the UI can ask for the frame that should be showing at a
 * given time; still images have one frame.
 */
#ifndef CLAYCORD_IMAGECACHE_H
#define CLAYCORD_IMAGECACHE_H

#include <stdbool.h>
#include <stddef.h>

/* Longest URL (or file path) the cache will hold, and the longest key it will
 * look up. Keys are "<url>", "<url>#w<N>" or "<url>#full". */
#define IMAGE_URL_MAX 1024

/* 0 = "not available (yet)". Positive ids are stable for the session. */
typedef int ImageId;

/* Start the worker thread (idempotent). Called from ui_init(). */
void image_init(void);

/* Stop the worker and free every decoded bitmap. */
void image_shutdown(void);

/*
 * Ask for the image at `url`.
 *   > 0  decoded and ready: usable with image_pixels()
 *   = 0  queued or downloading: ask again next frame
 *   < 0  failed permanently (404, not an image, ...): draw a placeholder
 * Calling it repeatedly with the same URL is cheap and does not re-download.
 */
ImageId image_request(const char *url);

/* Same, but the decoded picture is shrunk to at most `max_w` pixels wide (box
 * filter) and only that copy is kept - an inline attachment does not need the
 * full resolution, and the preview can ask for the full one separately. */
ImageId image_request_scaled(const char *url, int max_w);

/* The full-resolution copy, for the preview: decoded at up to 2560 px instead
 * of the 1024 a message picture needs, on its own cache slot. */
ImageId image_request_full(const char *url);
ImageId image_load_file_full(const char *path);

/* Drop one entry (by its exact cache key, e.g. "<url>#full") and hand its
 * pixels back at once. The lightbox uses it when it closes: a 2560 px decode is
 * tens of megabytes, and nothing else is going to ask for it. */
void image_forget(const char *key);

/* Pixels of a ready image: RGBA8, w*h*4 bytes, top row first. NULL if the id
 * is not ready (or is not an id this cache handed out). */
const unsigned char *image_pixels(ImageId id, int *w, int *h);

/* Number of frames: 1 for a still image, more for an animated GIF. */
int image_frame_count(ImageId id);

/* Delay of one frame, in milliseconds (already clamped to a sane range). */
int image_frame_delay(ImageId id, int frame);

/* Frame that should be visible at `ms` milliseconds into the animation. */
int image_frame_at(ImageId id, double ms);

/* Pixels of one frame: RGBA8, w*h*4 bytes, top row first. */
const unsigned char *image_frame_pixels(ImageId id, int frame, int *w, int *h);

/* True while at least one ready image is animated, so the frame loop knows it
 * has to keep drawing. */
bool image_animation_active(void);

/* Bumped every time an image finishes decoding, so a frame loop can tell that
 * something new arrived without comparing every slot. */
unsigned long image_generation(void);

/* Decode PNG/JPEG/GIF bytes already in memory (used by --self-test, and by
 * the worker internally). Returns a new id, or 0 on failure. The historic
 * name is kept because avatars and icons still funnel through it. */
ImageId image_load_png(const unsigned char *data, int len);

/* Decode an image from the local disk, for attachment previews. Cached by
 * path, including failures (0). Images larger than 1024 px on a side are
 * refused. */
ImageId image_load_file(const char *path);

/* Write a tiny PNG the self-test can attach; used by --self-test to exercise
 * the local preview path (file -> image_load_file -> thumbnail). */
bool image_write_test_png(const char *path);

/* Round-trip test: encode a small bitmap with stb_image_write, decode it back
 * through the cache and compare the pixels. Run by --self-test. */
bool image_selftest(void);

#endif /* CLAYCORD_IMAGECACHE_H */
