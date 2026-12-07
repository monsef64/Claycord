/*
 * http.c - minimal HTTPS client on top of OpenSSL.
 *
 * Design notes:
 *  - One BIO + SSL per request (simple, no connection reuse needed for a chat
 *    client's REST traffic).
 *  - We send "Connection: close" so the server terminates the socket after the
 *    response, which lets us read the body until EOF when no Content-Length is
 *    present.
 *  - Peer certificate verification is enabled by default; set the environment
 *    variable CLAYCORD_INSECURE=1 to disable it (not recommended).
 */
#include "http.h"
#include "util.h"
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <openssl/ssl.h>
#include <openssl/bio.h>
#include <openssl/err.h>

static int g_init_done = 0;

void http_global_init(void) {
    if (g_init_done) return;
    g_init_done = 1;
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    OPENSSL_init_ssl(OPENSSL_INIT_SSL_DEFAULT, NULL);
#else
    SSL_library_init();
    SSL_load_error_strings();
#endif
}

/* Read exactly `want` bytes into buf, looping as needed. Returns bytes read
 * (may be < want on EOF/error). */
static long bio_read_full(BIO *bio, char *buf, long want) {
    long got = 0;
    while (got < want) {
        int n = BIO_read(bio, buf + got, (int)(want - got));
        if (n <= 0) {
            if (BIO_should_retry(bio)) continue;
            break;
        }
        got += n;
    }
    return got;
}

/* Read until EOF (or socket timeout) appending into a growable buffer. */
static char *bio_read_until_eof(BIO *bio, size_t *out_len) {
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (len + 8192 > cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        int n = BIO_read(bio, buf + len, 8192);
        if (n > 0) { len += n; continue; }
        if (n < 0 && BIO_should_retry(bio)) continue;
        break; /* EOF or hard error */
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

bool http_request(const char *method, const char *url, const char *body,
                  const char **headers, int nheaders, HttpResponse *out) {
    http_global_init();
    memset(out, 0, sizeof(*out));
    out->code = -1;

    char host[256], path[2048];
    int port;
    bool tls;
    if (!url_parse(url, host, sizeof host, &port, path, sizeof path, &tls)) {
        fprintf(stderr, "[http] bad url: %s\n", url);
        return false;
    }
    if (!tls) {
        fprintf(stderr, "[http] only https is supported\n");
        return false;
    }

    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) { fprintf(stderr, "[http] SSL_CTX_new failed\n"); return false; }
    if (getenv("CLAYCORD_INSECURE")) {
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    } else {
        SSL_CTX_set_default_verify_paths(ctx);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        SSL_CTX_set_verify_depth(ctx, 4);
    }

    BIO *bio = BIO_new_ssl_connect(ctx);
    if (!bio) { SSL_CTX_free(ctx); return false; }

    char conn[320];
    snprintf(conn, sizeof conn, "%s:%d", host, port);
    BIO_set_conn_hostname(bio, conn);

    SSL *ssl = NULL;
    BIO_get_ssl(bio, &ssl);
    if (!ssl) { BIO_free_all(bio); SSL_CTX_free(ctx); return false; }
    SSL_set_tlsext_host_name(ssl, host);

    /* Set a recv timeout so a stalled server cannot hang us forever. */
    int fd = -1;
    if (BIO_get_fd(bio, &fd) && fd >= 0) {
        struct timeval tv; tv.tv_sec = 10; tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    }

    if (BIO_do_connect(bio) <= 0) {
        fprintf(stderr, "[http] connect failed to %s\n", conn);
        BIO_free_all(bio); SSL_CTX_free(ctx);
        return false;
    }
    if (BIO_do_handshake(bio) <= 0) {
        fprintf(stderr, "[http] TLS handshake failed to %s\n", conn);
        BIO_free_all(bio); SSL_CTX_free(ctx);
        return false;
    }

    /* Build the request. */
    size_t body_len = body ? strlen(body) : 0;
    size_t req_cap = 1024 + (body ? body_len : 0) + (size_t)(nheaders * 128);
    char *req = malloc(req_cap);
    if (!req) { BIO_free_all(bio); SSL_CTX_free(ctx); return false; }
    int off = 0;
#define APP(...) do { off += snprintf(req + off, req_cap - off, __VA_ARGS__); } while (0)
    APP("%s %s HTTP/1.1\r\n", method, path);
    APP("Host: %s\r\n", host);
    APP("User-Agent: %s\r\n", DISCORD_USER_AGENT);
    APP("Accept: */*\r\n");
    APP("Accept-Language: %s\r\n", DISCORD_ACCEPT_LANGUAGE);
    APP("Connection: close\r\n");
    if (body) {
        APP("Content-Type: application/json\r\n");
        APP("Content-Length: %zu\r\n", body_len);
    }
    for (int i = 0; i < nheaders; i++)
        APP("%s\r\n", headers[i]);
    APP("\r\n");
    if (body) APP("%s", body);
#undef APP

    if (BIO_write(bio, req, (int)strlen(req)) <= 0) {
        fprintf(stderr, "[http] write failed\n");
        free(req); BIO_free_all(bio); SSL_CTX_free(ctx);
        return false;
    }
    free(req);

    /* Read headers until we see the blank line. */
    size_t hcap = 8192, hlen = 0;
    char *hdr = malloc(hcap);
    if (!hdr) { BIO_free_all(bio); SSL_CTX_free(ctx); return false; }
    bool header_done = false;
    while (!header_done) {
        if (hlen + 1024 > hcap) { hcap *= 2; char *nh = realloc(hdr, hcap); if (!nh){free(hdr);BIO_free_all(bio);SSL_CTX_free(ctx);return false;} hdr = nh; }
        int n = BIO_read(bio, hdr + hlen, 1024);
        if (n <= 0) {
            if (BIO_should_retry(bio)) continue;
            break;
        }
        hlen += n;
        if (hlen >= 4 && memmem_portable(hdr, hlen, "\r\n\r\n", 4)) header_done = true;
    }
    hdr[hlen] = '\0';

    /* Status code. */
    long code = -1;
    if (hlen > 0) {
        /* "HTTP/1.1 200 OK" */
        char *sp = hdr;
        while (*sp && *sp != ' ') sp++;
        if (*sp == ' ') code = strtol(sp + 1, NULL, 10);
    }

    /* Content-Length (if any). */
    long content_length = -1;
    const char *cl = strcasestr_portable(hdr, "\r\nContent-Length:");
    if (cl) content_length = strtol(cl + strlen("\r\nContent-Length:"), NULL, 10);

    /* Body. */
    char *body_out = NULL;
    size_t body_out_len = 0;
    const char *sep = memmem_portable(hdr, hlen, "\r\n\r\n", 4);
    if (sep) {
        /* Any bytes already read past the header separator belong to the body. */
        const char *body_start = sep + 4;
        size_t leftover = (size_t)(hlen - (body_start - hdr));
        if (content_length >= 0) {
            size_t need = (size_t)content_length;
            body_out = malloc(need + 1);
            if (body_out) {
                size_t have = leftover < need ? leftover : (size_t)need;
                memcpy(body_out, body_start, have);
                long more = bio_read_full(bio, body_out + have, (long)(need - have));
                body_out_len = have + (more > 0 ? (size_t)more : 0);
                body_out[body_out_len] = '\0';
            }
        } else {
            /* Read the leftover, then the rest until EOF. */
            size_t cap = leftover + 65536, len = 0;
            char *buf = malloc(cap);
            if (buf) {
                memcpy(buf, body_start, leftover);
                len = leftover;
                char *rest = bio_read_until_eof(bio, &body_out_len);
                if (rest) {
                    /* append rest (excluding its trailing NUL) */
                    size_t rest_len = body_out_len;
                    char *nb = realloc(buf, len + rest_len + 1);
                    if (nb) { buf = nb; memcpy(buf + len, rest, rest_len); len += rest_len; }
                    free(rest);
                }
                buf[len] = '\0';
                body_out = buf;
                body_out_len = len;
            }
        }
    }

    free(hdr);
    BIO_free_all(bio);
    SSL_CTX_free(ctx);

    out->code = code;
    out->ok = true;
    out->body = body_out;
    out->body_len = body_out_len;
    return true;
}

void http_response_free(HttpResponse *r) {
    if (!r) return;
    if (r->body) free(r->body);
    r->body = NULL;
    r->body_len = 0;
    r->code = -1;
    r->ok = false;
}
