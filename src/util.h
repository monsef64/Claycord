/*
 * util.h - small dependency-free helpers used across Claycord.
 */
#ifndef CLAYCORD_UTIL_H
#define CLAYCORD_UTIL_H

#include <stddef.h>
#include <stdbool.h>

/*
 * Base64 encode `len` bytes. `out` must point to a buffer of at least
 * ((len + 2) / 3) * 4 + 1 bytes. The result is NUL terminated.
 */
void base64_encode(const unsigned char *in, size_t len, char *out);

/*
 * Decode base64 written by base64_encode. Returns the number of bytes written,
 * or 0 when the input is not valid base64 or does not fit in `out`. A caller
 * that can legitimately expect an empty result should therefore check its
 * input first; the profile store always writes at least a 12-byte nonce.
 */
size_t base64_decode(const char *in, unsigned char *out, size_t out_sz);

/* Return true if `c` is a base64 alphabet character (used for validation). */
bool base64_is_valid(const char *s);

/* SHA-1 of `len` bytes into the 20-byte `out` buffer. */
void sha1(const unsigned char *data, size_t len, unsigned char out[20]);

/*
 * Parse a URL of the form scheme://host[:port][/path].
 * `tls` is set to true for https/wss. Host/path buffers are NUL terminated.
 * Returns true on success.
 */
bool url_parse(const char *url, char *host, size_t host_sz, int *port,
               char *path, size_t path_sz, bool *tls);

/* Duplicate a string (caller frees). Returns NULL on alloc failure. */
char *str_dup(const char *s);

/* Copy up to dst_sz-1 chars from src into dst, always NUL terminating. */
void str_cpy(char *dst, size_t dst_sz, const char *src);

/* Case-insensitive string comparison (like strcasecmp, but portable). */
int str_casecmp(const char *a, const char *b);

/* Trim leading/trailing whitespace in place; returns pointer to start. */
char *str_trim(char *s);

/* Generate `n` cryptographically-weak random bytes (for the WS key). */
void rand_bytes(unsigned char *buf, size_t n);

/* Portable memmem/strcasestr (GNU extensions are not available on MinGW).
 * Find `needle` (len bytes) within `hay` (hlen bytes); returns pointer into
 * hay or NULL. */
const void *memmem_portable(const void *hay, size_t hlen,
                            const void *needle, size_t nlen);

/* Case-insensitive search for `needle` within the NUL-terminated `hay`;
 * returns pointer into hay or NULL. */
const char *strcasestr_portable(const char *hay, const char *needle);

/* Exercises memmem_portable/strcasestr_portable/base64. Returns false (after
 * printing the failing case) if any of them misbehaves. Run by
 * `claycord --self-test`. */
/* Exponential ease used by smooth scrolling: move `value` towards `target`
 * over `dt` seconds with a ~0.055 s time constant. Returns the new value; it
 * never overshoots, so a list scrolled with the wheel comes to rest exactly
 * where the wheel put it. */
float util_scroll_ease(float value, float target, float dt);

bool util_selftest(void);

#endif /* CLAYCORD_UTIL_H */
