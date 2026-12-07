/*
 * imagecache.h - a tiny image cache for avatars and server icons.
 *
 * Discord sends avatars and guild icons as *hashes* on the user/guild object;
 * the pixels live on the CDN. The UI thread must never block on a network
 * fetch, so the cache owns one worker thread: image_request() hands a URL over
 * and returns an id immediately, the worker downloads + decodes it in the
 * background, and image_pixels() starts returning data a frame or two later.
 *
 * Decoding is PNG (stb_image, PNG-only build) because Discord's CDN always
 * serves PNG when the URL asks for it (?size=64).
 */
#ifndef CLAYCORD_IMAGECACHE_H
#define CLAYCORD_IMAGECACHE_H

#include <stdbool.h>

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

/* Pixels of a ready image: RGBA8, w*h*4 bytes, top row first. NULL if the id
 * is not ready (or is not an id this cache handed out). */
const unsigned char *image_pixels(ImageId id, int *w, int *h);

/* Bumped every time an image finishes decoding, so a frame loop can tell that
 * something new arrived without comparing every slot. */
unsigned long image_generation(void);

/* Decode a PNG that is already in memory (used by --self-test, and by the
 * worker internally). Returns a new id, or 0 on failure. */
ImageId image_load_png(const unsigned char *data, int len);

/* Decode a PNG from the local disk, for attachment previews. Cached by path,
 * including failures (0). Images larger than 1024 px on a side are refused. */
ImageId image_load_file(const char *path);

/* Write a tiny PNG the self-test can attach; used by --self-test to exercise
 * the local preview path (file -> image_load_file -> thumbnail). */
bool image_write_test_png(const char *path);

/* Round-trip test: encode a small bitmap with stb_image_write, decode it back
 * through the cache and compare the pixels. Run by --self-test. */
bool image_selftest(void);

#endif /* CLAYCORD_IMAGECACHE_H */
