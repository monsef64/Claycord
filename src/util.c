/*
 * util.c - implementation of the helpers declared in util.h.
 */
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>

static const char B64_ALPHABET[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void base64_encode(const unsigned char *in, size_t len, char *out) {
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        unsigned int n = (in[i] << 16) | (in[i + 1] << 8) | in[i + 2];
        out[o++] = B64_ALPHABET[(n >> 18) & 0x3F];
        out[o++] = B64_ALPHABET[(n >> 12) & 0x3F];
        out[o++] = B64_ALPHABET[(n >> 6) & 0x3F];
        out[o++] = B64_ALPHABET[n & 0x3F];
        i += 3;
    }
    unsigned int rem = (unsigned int)(len - i);
    if (rem == 1) {
        unsigned int n = in[i] << 16;
        out[o++] = B64_ALPHABET[(n >> 18) & 0x3F];
        out[o++] = B64_ALPHABET[(n >> 12) & 0x3F];
        out[o++] = '=';
        out[o++] = '=';
    } else if (rem == 2) {
        unsigned int n = (in[i] << 16) | (in[i + 1] << 8);
        out[o++] = B64_ALPHABET[(n >> 18) & 0x3F];
        out[o++] = B64_ALPHABET[(n >> 12) & 0x3F];
        out[o++] = B64_ALPHABET[(n >> 6) & 0x3F];
        out[o++] = '=';
    }
    out[o] = '\0';
}

bool base64_is_valid(const char *s) {
    if (!s) return false;
    size_t len = strlen(s);
    if (len == 0) return false;
    size_t pad = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '=') {
            pad++;
            if (pad > 2) return false;
            continue;
        }
        if (!(isalnum((unsigned char)c) || c == '+' || c == '/'))
            return false;
        pad = 0;
    }
    return true;
}

/* Classic SHA-1 implementation (FIPS 180-1). */
void sha1(const unsigned char *data, size_t len, unsigned char out[20]) {
    unsigned int h0 = 0x67452301, h1 = 0xEFCDAB89, h2 = 0x98BADCFE,
                 h3 = 0x10325476, h4 = 0xC3D2E1F0;

    /* Pre-processing: padding. */
    size_t new_len = ((len + 8) / 64 + 1) * 64;
    unsigned char *msg = (unsigned char *)calloc(new_len, 1);
    if (!msg) return;
    memcpy(msg, data, len);
    msg[len] = 0x80;
    /* 64-bit big-endian length in bits. */
    unsigned long long bits = (unsigned long long)len * 8;
    for (int i = 0; i < 8; i++)
        msg[new_len - 1 - i] = (unsigned char)((bits >> (i * 8)) & 0xFF);

    for (size_t chunk = 0; chunk < new_len; chunk += 64) {
        unsigned int w[80];
        for (int i = 0; i < 16; i++) {
            w[i] = ((unsigned int)msg[chunk + i * 4] << 24) |
                   ((unsigned int)msg[chunk + i * 4 + 1] << 16) |
                   ((unsigned int)msg[chunk + i * 4 + 2] << 8) |
                   ((unsigned int)msg[chunk + i * 4 + 3]);
        }
        for (int i = 16; i < 80; i++)
            w[i] = (((w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]) << 1) |
                    ((w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]) >> 31));

        unsigned int a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            unsigned int f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;               k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;               k = 0xCA62C1D6; }
            unsigned int tmp = (((a << 5) | (a >> 27)) + f + e + k + w[i]) &
                              0xFFFFFFFF;
            e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
        }
        h0 = (h0 + a) & 0xFFFFFFFF;
        h1 = (h1 + b) & 0xFFFFFFFF;
        h2 = (h2 + c) & 0xFFFFFFFF;
        h3 = (h3 + d) & 0xFFFFFFFF;
        h4 = (h4 + e) & 0xFFFFFFFF;
    }
    free(msg);

    unsigned int hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (unsigned char)((hs[i] >> 24) & 0xFF);
        out[i * 4 + 1] = (unsigned char)((hs[i] >> 16) & 0xFF);
        out[i * 4 + 2] = (unsigned char)((hs[i] >> 8) & 0xFF);
        out[i * 4 + 3] = (unsigned char)(hs[i] & 0xFF);
    }
}

bool url_parse(const char *url, char *host, size_t host_sz, int *port,
               char *path, size_t path_sz, bool *tls) {
    if (!url || !host || !path) return false;
    *host = '\0';
    *path = '\0';
    *tls = false;
    *port = -1;

    const char *p = url;
    /* scheme */
    const char *colon = strstr(url, "://");
    if (colon) {
        size_t slen = (size_t)(colon - url);
        if (slen == 3 && strncasecmp(url, "wss", 3) == 0)      *tls = true;
        else if (slen == 2 && strncasecmp(url, "ws", 2) == 0)  *tls = false;
        else if (slen == 5 && strncasecmp(url, "https", 5) == 0) *tls = true;
        else if (slen == 4 && strncasecmp(url, "http", 4) == 0) *tls = false;
        else return false;
        p = colon + 3; /* skip past "://" */
    } else {
        /* No scheme: assume host[:port]/path. */
        p = url;
    }

    /* host[:port] */
    const char *slash = strchr(p, '/');
    const char *colon2 = strchr(p, ':');
    size_t host_len;
    if (colon2 && (!slash || colon2 < slash)) {
        host_len = (size_t)(colon2 - p);
        if (host_len >= host_sz) host_len = host_sz - 1;
        memcpy(host, p, host_len);
        host[host_len] = '\0';
        *port = atoi(colon2 + 1);
    } else {
        if (slash) host_len = (size_t)(slash - p);
        else host_len = strlen(p);
        if (host_len >= host_sz) host_len = host_sz - 1;
        memcpy(host, p, host_len);
        host[host_len] = '\0';
    }
    if (*port < 0) *port = *tls ? 443 : 80;

    if (slash) {
        size_t plen = strlen(slash);
        if (plen >= path_sz) plen = path_sz - 1;
        memcpy(path, slash, plen);
        path[plen] = '\0';
    } else {
        str_cpy(path, path_sz, "/");
    }
    return host[0] != '\0';
}

char *str_dup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *r = (char *)malloc(n);
    if (r) memcpy(r, s, n);
    return r;
}

void str_cpy(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0;
    while (src[i] && i + 1 < dst_sz) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

int str_casecmp(const char *a, const char *b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

char *str_trim(char *s) {
    if (!s) return s;
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) { e--; *e = '\0'; }
    return s;
}

void rand_bytes(unsigned char *buf, size_t n) {
    static unsigned int seed = 0;
    if (seed == 0) seed = (unsigned int)time(NULL) ^ 0x9e3779b9u;
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u;
        buf[i] = (unsigned char)(seed >> 16);
    }
}

const void *memmem_portable(const void *hay, size_t hlen,
                            const void *needle, size_t nlen) {
    if (!hay || !needle || nlen == 0) return hay ? hay : NULL;
    if (nlen > hlen) return NULL;
    const unsigned char *h = (const unsigned char *)hay;
    const unsigned char *n = (const unsigned char *)needle;
    if (nlen == 1) {
        for (size_t i = 0; i < hlen; i++)
            if (h[i] == n[0]) return h + i;
        return NULL;
    }
    /* Rabin-Karp for a fast average case, plain scan as fallback. */
    const unsigned long base = 256;
    unsigned long hash_n = 0, hash_win = 0, pow = 1;
    for (size_t i = 0; i < nlen; i++) {
        hash_n = hash_n * base + n[i];
        hash_win = hash_win * base + h[i];
        pow *= base;
    }
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (hash_win == hash_n && memcmp(h + i, n, nlen) == 0)
            return h + i;
        hash_win = (hash_win - h[i] * pow) * base + h[i + nlen];
    }
    return NULL;
}

const char *strcasestr_portable(const char *hay, const char *needle) {
    if (!hay || !needle) return NULL;
    if (needle[0] == '\0') return hay;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0)
            return p;
    }
    return NULL;
}
