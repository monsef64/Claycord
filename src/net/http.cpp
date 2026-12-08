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
#include "http.hpp"
#include "util.hpp"
#include "config.hpp"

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

/* Value of header `name` in an HTTP head (status line + headers). The head is
 * NOT NUL terminated on its own, so everything is length-based. Names and
 * values are compared case-insensitively, as HTTP requires. */
static bool head_field(const char *head, size_t head_len, const char *name,
                       char *out, size_t out_sz) {
    size_t nlen = strlen(name);
    const char *first_end = static_cast<const char*>(memmem_portable(head, head_len, "\r\n", 2));
    if (!first_end) return false; /* no status line: not an HTTP head */

    size_t i = (size_t)(first_end - head) + 2;
    while (i < head_len) {
        const char *line = head + i;
        const char *end = static_cast<const char*>(memmem_portable(line, head_len - i, "\r\n", 2));
        size_t llen = end ? (size_t)(end - line) : head_len - i;
        if (end && llen == 0) break; /* the blank line ends the head */

        if (llen > nlen && line[nlen] == ':' && strncasecmp(line, name, nlen) == 0) {
            const char *v = line + nlen + 1;
            size_t vlen = llen - nlen - 1;
            while (vlen && (*v == ' ' || *v == '\t')) { v++; vlen--; }
            while (vlen && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
            if (out_sz) {
                size_t c = vlen < out_sz - 1 ? vlen : out_sz - 1;
                memcpy(out, v, c);
                out[c] = '\0';
            }
            return true;
        }
        if (!end) break;
        i += llen + 2;
    }
    return false;
}

/* Does header `name` contain `needle` (case-insensitive)? Used for
 * "Transfer-Encoding: chunked" and "Content-Encoding: gzip". */
static bool head_field_has(const char *head, size_t head_len, const char *name,
                           const char *needle) {
    char v[256];
    if (!head_field(head, head_len, name, v, sizeof v)) return false;
    return strcasestr_portable(v, needle) != NULL;
}

typedef enum { BODY_NEED_MORE, BODY_DONE, BODY_BAD } BodyStatus;

/* Decode a chunked transfer-encoded body. Returns BODY_NEED_MORE when the
 * buffer does not hold a complete body yet (the caller reads more and retries),
 * BODY_DONE with a malloc'd, NUL-terminated `*out`, or BODY_BAD on malformed
 * framing. */
static BodyStatus body_dechunk(const char *in, size_t in_len, char **out, size_t *out_len) {
    size_t pos = 0, len = 0, cap = in_len + 1;
    char *buf = static_cast<char*>(malloc(cap));
    if (!buf) return BODY_BAD;

    for (;;) {
        const char *crlf = static_cast<const char*>(memmem_portable(in + pos, in_len - pos, "\r\n", 2));
        if (!crlf) { free(buf); return BODY_NEED_MORE; }
        size_t line_len = (size_t)(crlf - (in + pos));
        if (line_len == 0 || line_len > 16) { free(buf); return BODY_BAD; }

        char hex[17];
        memcpy(hex, in + pos, line_len);
        hex[line_len] = '\0';
        char *endp = NULL;
        unsigned long chunk = strtoul(hex, &endp, 16);
        if (endp == hex) { free(buf); return BODY_BAD; }
        pos += line_len + 2;

        if (chunk == 0) {
            /* Last chunk. Trailers, if any, end at the next CRLF. */
            if (in_len - pos < 2) { free(buf); return BODY_NEED_MORE; }
            const char *t = static_cast<const char*>(memmem_portable(in + pos, in_len - pos, "\r\n", 2));
            if (!t) { free(buf); return BODY_NEED_MORE; }
            buf[len] = '\0';
            *out = buf;
            *out_len = len;
            return BODY_DONE;
        }
        if (in_len - pos < chunk + 2) { free(buf); return BODY_NEED_MORE; }
        if (len + chunk + 1 > cap) {
            size_t ncap = (len + chunk + 1) * 2;
            char *nb = static_cast<char*>(realloc(buf, ncap));
            if (!nb) { free(buf); return BODY_BAD; }
            buf = nb;
            cap = ncap;
        }
        memcpy(buf + len, in + pos, chunk);
        len += chunk;
        pos += chunk;
        if (memcmp(in + pos, "\r\n", 2) != 0) { free(buf); return BODY_BAD; }
        pos += 2;
    }
}

bool http_request_n(const char *method, const char *url, const void *body,
                    size_t body_len, const char *content_type,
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

    /* Build the request. The body is length-delimited, so arbitrary bytes -
     * a PNG inside a multipart upload - survive. */
    if (!content_type) content_type = "application/json";
    size_t req_cap = 1024 + body_len + (size_t)(nheaders * 128);
    char *req = static_cast<char*>(malloc(req_cap));
    if (!req) { BIO_free_all(bio); SSL_CTX_free(ctx); return false; }
    int off = 0;
#define APP(...) do { off += snprintf(req + off, req_cap - off, __VA_ARGS__); } while (0)
    APP("%s %s HTTP/1.1\r\n", method, path);
    APP("Host: %s\r\n", host);
    APP("User-Agent: %s\r\n", DISCORD_USER_AGENT);
    APP("Accept: */*\r\n");
    APP("Accept-Language: %s\r\n", DISCORD_ACCEPT_LANGUAGE);
    /* No gzip: the client has no inflate. Servers honour identity. */
    APP("Accept-Encoding: identity\r\n");
    APP("Connection: close\r\n");
    if (body) {
        APP("Content-Type: %s\r\n", content_type);
        APP("Content-Length: %zu\r\n", body_len);
    }
    for (int i = 0; i < nheaders; i++)
        APP("%s\r\n", headers[i]);
    APP("\r\n");
#undef APP
    size_t req_len = strlen(req);
    if (body) {
        memcpy(req + req_len, body, body_len);
        req_len += body_len;
    }

    if (BIO_write(bio, req, (int)req_len) <= 0) {
        fprintf(stderr, "[http] write failed\n");
        free(req); BIO_free_all(bio); SSL_CTX_free(ctx);
        return false;
    }
    free(req);

    /* Read headers until we see the blank line. */
    size_t hcap = 8192, hlen = 0;
    char *hdr = static_cast<char*>(malloc(hcap + 1)); /* +1: the NUL terminator is written at hlen */
    if (!hdr) { BIO_free_all(bio); SSL_CTX_free(ctx); return false; }
    bool header_done = false;
    while (!header_done) {
        if (hlen + 1024 + 1 > hcap) { hcap *= 2; char *nh = static_cast<char*>(realloc(hdr, hcap + 1)); if (!nh){free(hdr);BIO_free_all(bio);SSL_CTX_free(ctx);return false;} hdr = nh; }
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

    /* Body. Discord (Cloudflare) answers with Transfer-Encoding: chunked and
     * no Content-Length, so all three framings have to work: chunked,
     * Content-Length and "read until the server closes" (we ask for that with
     * Connection: close). */
    char *body_out = NULL;
    size_t body_out_len = 0;
    size_t head_len = 0;
    const char *sep = static_cast<const char*>(memmem_portable(hdr, hlen, "\r\n\r\n", 4));
    if (sep) {
        head_len = (size_t)(sep - hdr) + 4;

        bool chunked = head_field_has(hdr, head_len, "Transfer-Encoding", "chunked");
        char clbuf[32];
        long content_length =
            head_field(hdr, head_len, "Content-Length", clbuf, sizeof clbuf)
                ? strtol(clbuf, NULL, 10) : -1;
        if (head_field_has(hdr, head_len, "Content-Encoding", "gzip") ||
            head_field_has(hdr, head_len, "Content-Encoding", "deflate")) {
            fprintf(stderr, "[http] server ignored Accept-Encoding: identity and "
                            "sent a compressed body; the UI cannot read it\n");
        }

        /* Everything already read past the head belongs to the body. */
        size_t cap = hlen - head_len + 65536, len = hlen - head_len;
        char *payload = static_cast<char*>(malloc(cap + 1));
        if (payload) {
            memcpy(payload, hdr + head_len, len);

            bool eof = false;
            char *decoded = NULL;
            size_t decoded_len = 0;
            for (;;) {
                if (chunked) {
                    BodyStatus st = body_dechunk(payload, len, &decoded, &decoded_len);
                    if (st == BODY_DONE) break;
                    if (st == BODY_BAD) {
                        fprintf(stderr, "[http] malformed chunked response\n");
                        break;
                    }
                    if (eof) break;
                } else if (content_length >= 0) {
                    if (len >= (size_t)content_length || eof) break;
                } else if (eof) {
                    break;
                }

                if (len + 8192 + 1 > cap) {
                    size_t ncap = cap * 2;
                    char *nb = static_cast<char*>(realloc(payload, ncap + 1));
                    if (!nb) break;
                    payload = nb;
                    cap = ncap;
                }
                int n = BIO_read(bio, payload + len, 8192);
                if (n > 0) { len += (size_t)n; continue; }
                if (n < 0 && BIO_should_retry(bio)) continue;
                eof = true;
            }

            if (chunked && decoded) {
                body_out = decoded;
                body_out_len = decoded_len;
                decoded = NULL; /* ownership moved to the caller */
            } else if (!chunked) {
                size_t take = len;
                if (content_length >= 0 && (size_t)content_length < take)
                    take = (size_t)content_length;
                payload[take] = '\0';
                body_out = payload;
                body_out_len = take;
                payload = NULL;
            }
            free(decoded);
            free(payload);
        }
    } else {
        fprintf(stderr, "[http] response head has no blank line (got %zu bytes)\n", hlen);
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

bool http_selftest(void) {
    bool ok = true;

    /* --- a Discord-shaped response: chunked, no Content-Length ------------ */
    const char *chunked_response =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "a\r\n{\"id\":\"1\"}\r\n"   /* 10 bytes */
        "0\r\n\r\n";
    size_t clen = strlen(chunked_response);

    const char *sep = static_cast<const char*>(memmem_portable(chunked_response, clen, "\r\n\r\n", 4));
    if (!sep) {
        fprintf(stderr, "http: no head/body separator in a synthetic response\n");
        return false;
    }
    size_t head_len = (size_t)(sep - chunked_response) + 4;

    if (!head_field_has(chunked_response, head_len, "Transfer-Encoding", "chunked")) {
        fprintf(stderr, "http: missed Transfer-Encoding: chunked\n");
        ok = false;
    }
    if (head_field(chunked_response, head_len, "Content-Length", NULL, 0)) {
        fprintf(stderr, "http: invented a Content-Length\n");
        ok = false;
    }
    char ct[64];
    if (!head_field(chunked_response, head_len, "content-type", ct, sizeof ct) ||
        strcmp(ct, "application/json") != 0) {
        fprintf(stderr, "http: Content-Type lookup is wrong (%s)\n", ct);
        ok = false;
    }

    /* The decoder must cope with the body arriving in pieces, which is what a
     * TLS record boundary does in practice. */
    const char *payload = chunked_response + head_len;
    size_t payload_len = clen - head_len;
    for (size_t cut = 0; cut <= payload_len; cut++) {
        char *out = NULL;
        size_t out_len = 0;
        BodyStatus st = body_dechunk(payload, cut, &out, &out_len);
        free(out);
        if (cut < payload_len && st == BODY_DONE) {
            fprintf(stderr, "http: chunk decoder finished early at %zu/%zu bytes\n",
                    cut, payload_len);
            ok = false;
            break;
        }
    }
    char *decoded = NULL;
    size_t decoded_len = 0;
    if (body_dechunk(payload, payload_len, &decoded, &decoded_len) != BODY_DONE) {
        fprintf(stderr, "http: chunk decoder rejected a valid body\n");
        ok = false;
    } else if (decoded_len != 10 || strcmp(decoded, "{\"id\":\"1\"}") != 0) {
        fprintf(stderr, "http: chunk decoder produced [%.*s] (%zu bytes)\n",
                (int)decoded_len, decoded, decoded_len);
        ok = false;
    }
    free(decoded);

    /* --- Content-Length wins over "read until close" ---------------------- */
    const char *cl_response =
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokTRAILING-GARBAGE";
    sep = static_cast<const char*>(memmem_portable(cl_response, strlen(cl_response), "\r\n\r\n", 4));
    if (sep) {
        char n[16];
        if (!head_field(cl_response, (size_t)(sep - cl_response) + 4,
                        "Content-Length", n, sizeof n) || strcmp(n, "2") != 0) {
            fprintf(stderr, "http: Content-Length lookup is wrong (got '%s')\n", n);
            ok = false;
        }
    }

    /* --- malformed chunking must be rejected, not accepted ---------------- */
    char *bad = NULL;
    size_t bad_len = 0;
    if (body_dechunk("zz\r\n", 4, &bad, &bad_len) != BODY_BAD) {
        fprintf(stderr, "http: chunk decoder accepted a non-hex size\n");
        ok = false;
    }
    free(bad);

    if (ok) printf("http self-test: ok (header lookup, chunked, content-length)\n");
    return ok;
}

bool http_request(const char *method, const char *url, const char *body,
                  const char **headers, int nheaders, HttpResponse *out) {
    return http_request_n(method, url, body, body ? strlen(body) : 0, NULL,
                          headers, nheaders, out);
}

void http_response_free(HttpResponse *r) {
    if (!r) return;
    if (r->body) free(r->body);
    r->body = NULL;
    r->body_len = 0;
    r->code = -1;
    r->ok = false;
}
