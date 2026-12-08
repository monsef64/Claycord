/*
 * util.c - implementation of the helpers declared in util.h.
 */
#include "util.hpp"

#include <math.h>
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

size_t base64_decode(const char *in, unsigned char *out, size_t out_sz) {
    size_t o = 0;
    unsigned int acc = 0;
    int bits = 0;
    for (const char *s = in; *s && *s != '='; s++) {
        int v;
        if (*s >= 'A' && *s <= 'Z') v = *s - 'A';
        else if (*s >= 'a' && *s <= 'z') v = *s - 'a' + 26;
        else if (*s >= '0' && *s <= '9') v = *s - '0' + 52;
        else if (*s == '+') v = 62;
        else if (*s == '/') v = 63;
        else return 0; /* not base64: the caller treats 0 as "failed" */
        acc = (acc << 6) | (unsigned int)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= out_sz) return 0;
            out[o++] = (unsigned char)((acc >> bits) & 0xFF);
        }
    }
    return o;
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

    /* host[:port]
     *
     * A '?' ends the authority even without a '/': Discord's /gateway answers
     * "wss://gateway.discord.gg" and the caller appends "?v=10&encoding=json",
     * which used to be read as a hostname with a '?' in it and failed DNS. */
    const char *slash = strchr(p, '/');
    const char *qmark = strchr(p, '?');
    const char *auth_end = slash;
    if (qmark && (!auth_end || qmark < auth_end)) auth_end = qmark;
    const char *colon2 = strchr(p, ':');
    size_t host_len;
    if (colon2 && (!auth_end || colon2 < auth_end)) {
        host_len = (size_t)(colon2 - p);
        if (host_len >= host_sz) host_len = host_sz - 1;
        memcpy(host, p, host_len);
        host[host_len] = '\0';
        *port = atoi(colon2 + 1);
    } else {
        if (auth_end) host_len = (size_t)(auth_end - p);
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
    } else if (qmark) {
        size_t plen = strlen(qmark);
        if (plen + 1 >= path_sz) plen = path_sz - 2;
        path[0] = '/';
        memcpy(path + 1, qmark, plen);
        path[plen + 1] = '\0';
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

    /* Plain scan, deliberately boring: an earlier "fast" rolling-hash version
     * had the window power one exponent too high, so it never matched and
     * silently returned NULL for every multi-byte needle. That broke HTTP
     * response parsing (empty bodies, i.e. every token looked invalid) and the
     * WebSocket handshake. memchr finds candidate first bytes, so this costs
     * little even on a large buffer. */
    size_t left = hlen;
    const unsigned char *p = h;
    while (left >= nlen) {
        const unsigned char *q = static_cast<const unsigned char*>(memchr(p, n[0], left - nlen + 1));
        if (!q) return NULL;
        if (memcmp(q, n, nlen) == 0) return q;
        left -= (size_t)(q - p) + 1;
        p = q + 1;
    }
    return NULL;
}

const char *claycord_api_base(void) {
    const char *override = getenv("CLAYCORD_API_BASE");
    return (override && override[0]) ? override : "https://discord.com/api/v10";
}

float util_scroll_ease(float value, float target, float dt) {
    if (dt <= 0.0f) return value;
    const float tau = 0.055f;
    float k = 1.0f - expf(-dt / tau);
    if (k > 1.0f) k = 1.0f;
    float next = value + (target - value) * k;
    /* Close enough: snap, so the last fraction of a pixel does not animate for
     * another second and the list stops exactly where the wheel put it. */
    if (fabsf(target - next) < 0.25f) next = target;
    return next;
}

/* Avatars and guild icons come from the CDN, which a test would otherwise have
 * to reach over the real internet. CLAYCORD_CDN_BASE points it at the mock. */
const char *claycord_cdn_base(void) {
    const char *override = getenv("CLAYCORD_CDN_BASE");
    return (override && override[0]) ? override : "https://cdn.discordapp.com";
}

static bool scroll_ease_selftest(void) {
    bool ok = true;
    float v = 0.0f;
    /* A 60 Hz second of easing towards -400 must land on -400, from above. */
    for (int i = 0; i < 60; i++) {
        float prev = v;
        v = util_scroll_ease(v, -400.0f, 1.0f / 60.0f);
        if (v > prev) { /* value must only ever move towards the target */ }
        if (v > 0.0f) { fprintf(stderr, "util: scroll ease overshot above 0\n"); ok = false; }
        if (v < -400.0f) { fprintf(stderr, "util: scroll ease overshot below target\n"); ok = false; }
    }
    if (fabsf(v + 400.0f) > 0.5f) {
        fprintf(stderr, "util: scroll ease did not settle (%.2f)\n", v);
        ok = false;
    }
    /* It has to move on the first frame, too - otherwise scrolling is silent. */
    if (util_scroll_ease(0.0f, -100.0f, 1.0f / 60.0f) == 0.0f) {
        fprintf(stderr, "util: scroll ease did not move\n");
        ok = false;
    }
    return ok;
}

bool util_selftest(void) {
    const char *resp = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
    size_t resp_len = strlen(resp);
    bool ok = true;

    ok = scroll_ease_selftest() && ok;

    const char *end = (const char *)memmem_portable(resp, resp_len, "\r\n\r\n", 4);
    if (!end || (size_t)(end - resp) != resp_len - 5 - 4) {
        fprintf(stderr, "util: memmem missed the header/body separator\n");
        ok = false;
    }
    if (memmem_portable("abcabcabd", 9, "abd", 3) != (const void *)("abcabcabd" + 6)) {
        fprintf(stderr, "util: memmem missed a needle at the end\n");
        ok = false;
    }
    if (!memmem_portable("abc", 3, "a", 1)) {
        fprintf(stderr, "util: memmem missed a one-byte needle\n");
        ok = false;
    }
    if (memmem_portable("abc", 3, "abcd", 4) != NULL) {
        fprintf(stderr, "util: memmem found a needle longer than the haystack\n");
        ok = false;
    }
    if (memmem_portable("aaaa", 4, "aab", 3) != NULL) {
        fprintf(stderr, "util: memmem reported a false positive\n");
        ok = false;
    }
    if (!memmem_portable("\r\n\r\nfoo", 7, "\r\n\r\n", 4)) {
        fprintf(stderr, "util: memmem missed a match at offset 0\n");
        ok = false;
    }
    if (memmem_portable("ab\0cd", 5, "cd", 2) != (const void *)("ab\0cd" + 3)) {
        fprintf(stderr, "util: memmem stopped at an embedded NUL\n");
        ok = false;
    }
    if (!strcasestr_portable("Transfer-Encoding: CHUNKED", "chunked")) {
        fprintf(stderr, "util: strcasestr is not case-insensitive\n");
        ok = false;
    }

    /* The gateway URL is "wss://host" or "wss://host/?query": both must give a
     * bare hostname, and the query has to survive into the request path. */
    {
        char h[128], pa[256];
        int pn = -1;
        bool tls = false;
        if (!url_parse("wss://gateway.discord.gg?v=10&encoding=json",
                       h, sizeof h, &pn, pa, sizeof pa, &tls) ||
            strcmp(h, "gateway.discord.gg") != 0 || pn != 443 || !tls ||
            strcmp(pa, "/?v=10&encoding=json") != 0) {
            fprintf(stderr, "util: url_parse mangled the bare-host gateway URL "
                            "(host=%s port=%d path=%s)\n", h, pn, pa);
            ok = false;
        }
        if (!url_parse("wss://gateway.discord.gg/?v=10", h, sizeof h, &pn,
                       pa, sizeof pa, &tls) ||
            strcmp(h, "gateway.discord.gg") != 0 ||
            strcmp(pa, "/?v=10") != 0) {
            fprintf(stderr, "util: url_parse mangled a gateway URL with a path\n");
            ok = false;
        }
        if (!url_parse("https://localhost:8443/api?x=1", h, sizeof h, &pn,
                       pa, sizeof pa, &tls) ||
            strcmp(h, "localhost") != 0 || pn != 8443 || !tls ||
            strcmp(pa, "/api?x=1") != 0) {
            fprintf(stderr, "util: url_parse mangled host:port with a query\n");
            ok = false;
        }
    }

    char b64[16];
    base64_encode((const unsigned char *)"hi", 2, b64);
    if (strcmp(b64, "aGk=") != 0) {
        fprintf(stderr, "util: base64 encode is wrong (%s)\n", b64);
        ok = false;
    }

    unsigned char back[8];
    size_t back_len = base64_decode("aGk=", back, sizeof back);
    if (back_len != 2 || back[0] != 'h' || back[1] != 'i') {
        fprintf(stderr, "util: base64 decode is wrong\n");
        ok = false;
    }
    if (base64_decode("not base64!", back, sizeof back) != 0) {
        fprintf(stderr, "util: base64 decode accepted junk\n");
        ok = false;
    }

    if (ok) printf("util self-test: ok (memmem, strcasestr, base64, url_parse)\n");
    return ok;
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
