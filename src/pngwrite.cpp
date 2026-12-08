#include "pngwrite.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "imagecache.hpp"

/* ---- CRC32 and Adler32 -------------------------------------------------- */

static unsigned long crc_table[256];
static bool crc_ready;

static void crc_init(void) {
    for (unsigned long n = 0; n < 256; n++) {
        unsigned long c = n;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320ul ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
    crc_ready = true;
}

static unsigned long adler32_buf(const unsigned char *buf, size_t len) {
    unsigned long a = 1, b = 0;
    for (size_t i = 0; i < len; i++) {
        a = (a + buf[i]) % 65521ul;
        b = (b + a) % 65521ul;
    }
    return (b << 16) | a;
}

/* ---- a growable byte buffer -------------------------------------------- */

typedef struct {
    unsigned char *p;
    size_t len, cap;
} Buf;

static bool buf_add(Buf *b, const void *data, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n) cap *= 2;
        unsigned char *np = static_cast<unsigned char*>(realloc(b->p, cap));
        if (!np) return false;
        b->p = np;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->len, data, n);
    b->len += n;
    return true;
}

static void put_be32(unsigned char *at, unsigned long v) {
    at[0] = (unsigned char)((v >> 24) & 0xFF);
    at[1] = (unsigned char)((v >> 16) & 0xFF);
    at[2] = (unsigned char)((v >> 8) & 0xFF);
    at[3] = (unsigned char)(v & 0xFF);
}

/* One PNG chunk: length, type, payload, CRC over type + payload. */
static bool chunk(Buf *b, const char *type, const unsigned char *data,
                  size_t n) {
    if (!crc_ready) crc_init();
    unsigned char head[8];
    put_be32(head, (unsigned long)n);
    memcpy(head + 4, type, 4);
    if (!buf_add(b, head, 8)) return false;
    if (n && !buf_add(b, data, n)) return false;

    unsigned long c = 0xFFFFFFFFul;
    for (size_t i = 0; i < 4; i++)
        c = crc_table[(c ^ (unsigned char)type[i]) & 0xFF] ^ (c >> 8);
    for (size_t i = 0; i < n; i++)
        c = crc_table[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    c ^= 0xFFFFFFFFul;

    unsigned char tail[4];
    put_be32(tail, c);
    return buf_add(b, tail, 4);
}

unsigned char *png_encode_rgba(const unsigned char *px, int w, int h,
                               size_t *out_len) {
    if (!px || w <= 0 || h <= 0 || !out_len) return NULL;
    *out_len = 0;

    /* Raw scanlines, each prefixed with filter type 0 (none). */
    size_t stride = (size_t)w * 4u;
    size_t row = stride + 1u;
    size_t raw_len = row * (size_t)h;
    unsigned char *raw = static_cast<unsigned char*>(malloc(raw_len));
    if (!raw) return NULL;
    for (int y = 0; y < h; y++) {
        unsigned char *dst = raw + (size_t)y * row;
        dst[0] = 0;
        memcpy(dst + 1, px + (size_t)y * stride, stride);
    }

    /* zlib stream: header, stored blocks of at most 65535 bytes, Adler-32. */
    Buf z = {0};
    unsigned char zh[2] = {0x78, 0x01};
    bool ok = buf_add(&z, zh, 2);
    size_t off = 0;
    while (ok && off < raw_len) {
        size_t n = raw_len - off;
        if (n > 65535u) n = 65535u;
        bool final = (off + n == raw_len);
        unsigned char bh[5];
        bh[0] = (unsigned char)(final ? 1 : 0);
        bh[1] = (unsigned char)(n & 0xFF);
        bh[2] = (unsigned char)((n >> 8) & 0xFF);
        bh[3] = (unsigned char)((~n) & 0xFF);
        bh[4] = (unsigned char)(((~n) >> 8) & 0xFF);
        ok = buf_add(&z, bh, 5) && buf_add(&z, raw + off, n);
        off += n;
    }
    if (ok) {
        unsigned char ad[4];
        put_be32(ad, adler32_buf(raw, raw_len));
        ok = buf_add(&z, ad, 4);
    }
    free(raw);
    if (!ok) { free(z.p); return NULL; }

    /* Signature, IHDR, IDAT, IEND. */
    Buf out = {0};
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A,
                                         '\n'};
    ok = buf_add(&out, sig, 8);
    unsigned char ihdr[13];
    put_be32(ihdr, (unsigned long)w);
    put_be32(ihdr + 4, (unsigned long)h);
    ihdr[8] = 8;    /* bit depth */
    ihdr[9] = 6;    /* colour type: RGBA */
    ihdr[10] = 0;   /* deflate */
    ihdr[11] = 0;   /* adaptive filtering */
    ihdr[12] = 0;   /* no interlace */
    if (ok) ok = chunk(&out, "IHDR", ihdr, sizeof ihdr);
    if (ok) ok = chunk(&out, "IDAT", z.p, z.len);
    if (ok) ok = chunk(&out, "IEND", NULL, 0);
    free(z.p);
    if (!ok) { free(out.p); return NULL; }
    *out_len = out.len;
    return out.p;
}

bool png_write_rgba(const char *path, const unsigned char *px, int w, int h) {
    if (!path || !path[0]) return false;
    size_t len = 0;
    unsigned char *png = png_encode_rgba(px, w, h, &len);
    if (!png) return false;

    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    bool ok = false;
    if (f) {
        ok = fwrite(png, 1, len, f) == len;
        if (fclose(f) != 0) ok = false;
        if (ok && rename(tmp, path) != 0) ok = false;
        if (!ok) remove(tmp);
    }
    free(png);
    return ok;
}

bool pngwrite_selftest(void) {
    const int w = 23, h = 17;
    unsigned char px[23 * 17 * 4];
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            unsigned char *p = px + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            p[0] = (unsigned char)(x * 10);
            p[1] = (unsigned char)(y * 12);
            p[2] = 40;
            p[3] = 255;
        }
    }

    size_t len = 0;
    unsigned char *png = png_encode_rgba(px, w, h, &len);
    if (!png || len < 32) {
        free(png);
        fprintf(stderr, "pngwrite: encoding produced nothing\n");
        return false;
    }
    /* PNG signature and IEND at the end. */
    if (png[0] != 0x89 || memcmp(png + 1, "PNG", 3) != 0) {
        fprintf(stderr, "pngwrite: bad signature\n");
        free(png);
        return false;
    }
    if (memcmp(png + len - 8, "IEND", 4) != 0) {
        fprintf(stderr, "pngwrite: no IEND\n");
        free(png);
        return false;
    }

    /* Decode it back through the same reader the images use. */
    bool ok = true;
    ImageId id = image_load_png(png, (int)len);
    int iw = 0, ih = 0;
    const unsigned char *back = id > 0 ? image_pixels(id, &iw, &ih) : NULL;
    if (!back) {
        fprintf(stderr, "pngwrite: the encoder's output did not decode\n");
        ok = false;
    } else if (iw != w || ih != h) {
        fprintf(stderr, "pngwrite: decoded %dx%d, wrote %dx%d\n", iw, ih, w, h);
        ok = false;
    } else {
        for (int i = 0; i < w * h; i++) {
            if (memcmp(back + i * 4, px + i * 4, 4) != 0) {
                fprintf(stderr, "pngwrite: pixel %d differs\n", i);
                ok = false;
                break;
            }
        }
    }
    free(png);
    if (ok) printf("pngwrite self-test: ok (encode, decode, pixels)\n");
    return ok;
}
