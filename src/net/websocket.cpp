/*
 * websocket.c - RFC 6455 client implementation (see websocket.h).
 */
#include "websocket.hpp"
#include "util.hpp"
#include "config.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/select.h>
#include <netdb.h>
#include <errno.h>
#include <openssl/ssl.h>
#include <openssl/bio.h>
#include <openssl/err.h>

#define WS_GUID WS_HANDSHAKE_GUID

static WsConnection *ws_alloc(void) {
    WsConnection *ws = static_cast<WsConnection*>(calloc(1, sizeof(*ws)));
    if (!ws) return NULL;
    ws->rbuf_cap = 65536;
    ws->rbuf = static_cast<unsigned char*>(malloc(ws->rbuf_cap));
    if (!ws->rbuf) { free(ws); return NULL; }
    return ws;
}

static void ws_consume(WsConnection *ws, size_t n) {
    if (n >= ws->rbuf_len) { ws->rbuf_len = 0; return; }
    memmove(ws->rbuf, ws->rbuf + n, ws->rbuf_len - n);
    ws->rbuf_len -= n;
}

static bool ws_ensure_rbuf(WsConnection *ws, size_t need) {
    if (need <= ws->rbuf_cap) return true;
    size_t ncap = ws->rbuf_cap;
    while (ncap < need) ncap *= 2;
    unsigned char *nb = static_cast<unsigned char*>(realloc(ws->rbuf, ncap));
    if (!nb) return false;
    ws->rbuf = nb;
    ws->rbuf_cap = ncap;
    return true;
}

/* BIO_do_connect() reports "everything failed" whatever went wrong, so ask DNS
 * again to say something a user can act on. */
static void explain_connect_failure(const char *host, int port) {
    char svc[16];
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(svc, sizeof svc, "%d", port);
    int rc = getaddrinfo(host, svc, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "claycord: cannot resolve '%s': %s\n", host,
                gai_strerror(rc));
        if (strchr(host, '?') || strchr(host, '/'))
            fprintf(stderr, "claycord: that looks like a URL, not a host name\n");
    } else {
        fprintf(stderr, "claycord: '%s' resolves, so the TCP connection itself "
                        "was refused or timed out (network, proxy or firewall)\n",
                host);
        freeaddrinfo(res);
    }
}

WsConnection *ws_connect(const char *wss_url) {
    char host[256], path[2048];
    int port;
    bool tls;
    if (!url_parse(wss_url, host, sizeof host, &port, path, sizeof path, &tls) || !tls) {
        fprintf(stderr, "[ws] invalid wss url: %s\n", wss_url);
        return NULL;
    }

    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;
    SSL_CTX_set_default_verify_paths(ctx);
    if (getenv("CLAYCORD_INSECURE")) SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);

    BIO *bio = BIO_new_ssl_connect(ctx);
    if (!bio) { SSL_CTX_free(ctx); return NULL; }
    char conn[320];
    snprintf(conn, sizeof conn, "%s:%d", host, port);
    BIO_set_conn_hostname(bio, conn);

    SSL *ssl = NULL;
    BIO_get_ssl(bio, &ssl);
    if (!ssl) { BIO_free_all(bio); SSL_CTX_free(ctx); return NULL; }
    SSL_set_tlsext_host_name(ssl, host);

    ERR_clear_error();
    if (BIO_do_connect(bio) <= 0) {
        char ebuf[256] = "";
        unsigned long e = ERR_get_error();
        if (e) ERR_error_string_n(e, ebuf, sizeof ebuf);
        if (!ebuf[0]) str_cpy(ebuf, sizeof ebuf, "TCP connect failed");
        fprintf(stderr, "[ws] cannot open %s: %s\n", conn, ebuf);
        explain_connect_failure(host, port);
        BIO_free_all(bio); SSL_CTX_free(ctx);
        return NULL;
    }
    if (BIO_do_handshake(bio) <= 0) {
        char ebuf[256] = "";
        unsigned long e = ERR_get_error();
        if (e) ERR_error_string_n(e, ebuf, sizeof ebuf);
        if (!ebuf[0]) str_cpy(ebuf, sizeof ebuf, "handshake rejected");
        long vr = SSL_get_verify_result(ssl);
        if (vr != X509_V_OK)
            fprintf(stderr, "[ws] TLS handshake with %s failed: %s "
                            "(certificate: %s - start Claycord with "
                            "CLAYCORD_INSECURE=1 only if you trust the network)\n",
                    conn, ebuf, X509_verify_cert_error_string(vr));
        else
            fprintf(stderr, "[ws] TLS handshake with %s failed: %s\n", conn, ebuf);
        BIO_free_all(bio); SSL_CTX_free(ctx);
        return NULL;
    }

    /* Only now does the socket exist: asking BIO_get_fd() before connecting
     * leaves fd at -1, and ws_recv_message() then refuses to wait for data
     * (WS_ERROR) as soon as the buffered handshake bytes are used up. */
    int fd = -1;
    if (BIO_get_fd(bio, &fd) <= 0 || fd < 0) {
        fd = SSL_get_fd(ssl);
    }

    /* Generate Sec-WebSocket-Key (16 random bytes, base64). */
    unsigned char key[16];
    rand_bytes(key, sizeof key);
    char key_b64[32];
    base64_encode(key, sizeof key, key_b64);

    char req[1024];
    int n = snprintf(req, sizeof req,
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "User-Agent: Claycord/%s\r\n"
        "\r\n",
        path, host, key_b64, CLAYCORD_VERSION);
    if (BIO_write(bio, req, n) <= 0) {
        BIO_free_all(bio); SSL_CTX_free(ctx);
        return NULL;
    }

    /* Read the handshake response headers.
     *
     * A TLS record can hold the 101 response *and* the first gateway frame
     * (Discord sends HELLO immediately), so whatever follows the blank line has
     * to be kept: it is the start of the WebSocket stream, not junk. */
    size_t hcap = 8192, hlen = 0;
    char *hdr = static_cast<char*>(malloc(hcap + 1));
    if (!hdr) { BIO_free_all(bio); SSL_CTX_free(ctx); return NULL; }
    bool done = false;
    while (!done) {
        if (hlen + 1024 + 1 > hcap) {
            hcap *= 2;
            char *nh = static_cast<char*>(realloc(hdr, hcap + 1));
            if (!nh) { free(hdr); BIO_free_all(bio); SSL_CTX_free(ctx); return NULL; }
            hdr = nh;
        }
        int r = BIO_read(bio, hdr + hlen, 1024);
        if (r <= 0) { if (BIO_should_retry(bio)) continue; break; }
        hlen += r;
        if (hlen >= 4 && memmem_portable(hdr, hlen, "\r\n\r\n", 4)) done = true;
    }
    hdr[hlen] = '\0';

    /* Copy the bytes that follow the head out of `hdr` before it is freed. */
    unsigned char *leftover = NULL;
    size_t leftover_len = 0;
    const char *hdr_end = (const char *)memmem_portable(hdr, hlen, "\r\n\r\n", 4);
    if (hdr_end) {
        size_t avail = hlen - (size_t)((hdr_end + 4) - hdr);
        if (avail > 65536) avail = 65536;
        if (avail) {
            leftover = static_cast<unsigned char*>(malloc(avail));
            if (leftover) {
                memcpy(leftover, hdr_end + 4, avail);
                leftover_len = avail;
            }
        }
    }

    bool ok = false;
    if (strncasecmp(hdr, "HTTP/1.1 101", 12) == 0 ||
        strncasecmp(hdr, "HTTP/1.0 101", 12) == 0) {
        const char *acc = strcasestr_portable(hdr, "\r\nSec-WebSocket-Accept:");
        if (acc) {
            const char *v = acc + strlen("\r\nSec-WebSocket-Accept:");
            while (*v == ' ') v++;
            char server_accept[128];
            int i = 0;
            while (*v && *v != '\r' && *v != '\n' && i < 127) server_accept[i++] = *v++;
            server_accept[i] = '\0';

            /* Expected = base64(sha1(key + GUID)). */
            char concat[160];
            snprintf(concat, sizeof concat, "%s%s", key_b64, WS_GUID);
            unsigned char dig[20];
            sha1((const unsigned char *)concat, strlen(concat), dig);
            char expect[64];
            base64_encode(dig, 20, expect);
            if (str_casecmp(server_accept, expect) == 0) ok = true;
            else fprintf(stderr, "[ws] accept mismatch: got %s want %s\n", server_accept, expect);
        }
    } else {
        fprintf(stderr, "[ws] handshake failed: %s\n", hdr);
    }
    free(hdr);

    if (!ok) {
        free(leftover);
        BIO_free_all(bio);
        SSL_CTX_free(ctx);
        return NULL;
    }

    WsConnection *ws = ws_alloc();
    if (!ws) {
        free(leftover);
        BIO_free_all(bio);
        SSL_CTX_free(ctx);
        return NULL;
    }
    ws->ssl = ssl;
    ws->bio = bio;
    ws->fd = fd;
    ws->connected = true;

    /* Seed the stream with anything that arrived together with the 101. */
    if (leftover_len) {
        if (ws_ensure_rbuf(ws, leftover_len)) {
            memcpy(ws->rbuf, leftover, leftover_len);
            ws->rbuf_len = leftover_len;
        }
        free(leftover);
    }
    return ws;
}

void ws_close(WsConnection *ws) {
    if (!ws) return;
    if (ws->connected && ws->bio) {
        /* Best-effort close frame (unmasked, server->client not required to mask). */
        unsigned char frame[2] = { 0x88, 0x00 };
        BIO_write((BIO *)ws->bio, frame, 2);
    }
    if (ws->bio) BIO_free_all((BIO *)ws->bio);
    if (ws->rbuf) free(ws->rbuf);
    if (ws->acc) free(ws->acc);
    free(ws);
}

static bool ws_raw_send(WsConnection *ws, unsigned char opcode, bool mask,
                        const unsigned char *data, size_t len) {
    /* opcode in low nibble; FIN always set here. */
    unsigned char hdr[10];
    size_t hlen = 0;
    hdr[0] = (unsigned char)(0x80 | (opcode & 0x0F));
    if (len < 126) {
        hdr[1] = (unsigned char)(len | (mask ? 0x80 : 0));
        hlen = 2;
    } else if (len < 65536) {
        hdr[1] = (unsigned char)(126 | (mask ? 0x80 : 0));
        hdr[2] = (unsigned char)((len >> 8) & 0xFF);
        hdr[3] = (unsigned char)(len & 0xFF);
        hlen = 4;
    } else {
        hdr[1] = (unsigned char)(127 | (mask ? 0x80 : 0));
        for (int i = 0; i < 8; i++)
            hdr[2 + i] = (unsigned char)((len >> (8 * (7 - i))) & 0xFF);
        hlen = 10;
    }
    if (BIO_write((BIO *)ws->bio, hdr, (int)hlen) <= 0) return false;

    if (mask) {
        unsigned char mask_key[4];
        rand_bytes(mask_key, 4);
        if (BIO_write((BIO *)ws->bio, mask_key, 4) <= 0) return false;
        /* Send masked copy. */
        unsigned char *buf = static_cast<unsigned char*>(malloc(len ? len : 1));
        if (!buf) return false;
        for (size_t i = 0; i < len; i++) buf[i] = data[i] ^ mask_key[i & 3];
        int w = BIO_write((BIO *)ws->bio, buf, (int)len);
        free(buf);
        if (w <= 0) return false;
    } else {
        if (len && BIO_write((BIO *)ws->bio, data, (int)len) <= 0) return false;
    }
    return true;
}

bool ws_send_text(WsConnection *ws, const char *text) {
    if (!ws || !ws->connected) return false;
    return ws_raw_send(ws, 0x1, true, (const unsigned char *)text, strlen(text));
}

bool ws_send_pong(WsConnection *ws, const unsigned char *payload, size_t len) {
    if (!ws || !ws->connected) return false;
    return ws_raw_send(ws, 0xA, true, payload, len);
}

/* Parse the next frame from rbuf. Returns:
 *   1  -> frame parsed; *ppayload holds malloc'd unmasked payload (may be NULL),
 *        *plen its length, *pfin and *popcode set, and the frame bytes were consumed.
 *   0  -> need more bytes (nothing consumed).
 *  -1  -> malformed frame (treat as error).  */
static int ws_parse_frame(WsConnection *ws, unsigned char **ppayload,
                          size_t *plen, bool *pfin, int *popcode) {
    if (ws->rbuf_len < 2) return 0;
    unsigned char b0 = ws->rbuf[0];
    unsigned char b1 = ws->rbuf[1];
    bool fin = (b0 & 0x80) != 0;
    int opcode = b0 & 0x0F;
    bool masked = (b1 & 0x80) != 0;
    size_t len = b1 & 0x7F;
    size_t idx = 2;
    if (len == 126) {
        if (ws->rbuf_len < 4) return 0;
        len = ((size_t)ws->rbuf[2] << 8) | ws->rbuf[3];
        idx = 4;
    } else if (len == 127) {
        if (ws->rbuf_len < 10) return 0;
        len = 0;
        for (int i = 0; i < 8; i++)
            len = (len << 8) | ws->rbuf[2 + i];
        idx = 10;
    }
    unsigned char mask_key[4] = {0};
    if (masked) {
        if (ws->rbuf_len < idx + 4) return 0;
        memcpy(mask_key, ws->rbuf + idx, 4);
        idx += 4;
    }
    if (ws->rbuf_len < idx + len) return 0;

    unsigned char *payload = NULL;
    if (len > 0) {
        payload = static_cast<unsigned char*>(malloc(len + 1));
        if (!payload) return -1;
        memcpy(payload, ws->rbuf + idx, len);
        if (masked)
            for (size_t i = 0; i < len; i++) payload[i] ^= mask_key[i & 3];
        payload[len] = '\0';
    }
    ws_consume(ws, idx + len);
    *ppayload = payload;
    *plen = len;
    *pfin = fin;
    *popcode = opcode;
    return 1;
}

/* RFC 6455 section 1.3: the handshake digest everyone quotes. */
static bool ws_accept_matches(const char *key, const char *want) {
    char concat[160];
    snprintf(concat, sizeof concat, "%s%s", key, WS_GUID);
    unsigned char dig[20];
    sha1((const unsigned char *)concat, strlen(concat), dig);
    char got[64];
    base64_encode(dig, 20, got);
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "ws: accept for %s is %s, want %s\n", key, got, want);
        return false;
    }
    return true;
}

bool ws_selftest(void) {
    bool ok = true;

    /* --- handshake accept ------------------------------------------------ */
    ok &= ws_accept_matches("dGhlIHNhbXBsZSBub25jZQ==",
                            "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    /* --- frame parser ---------------------------------------------------- */
    WsConnection ws;
    memset(&ws, 0, sizeof ws);
    ws.rbuf_cap = 256;
    ws.rbuf = static_cast<unsigned char*>(malloc(ws.rbuf_cap));
    if (!ws.rbuf) return false;

    /* Text "Hello", masked with key 37 fa 21 3d (RFC 6455 5.7). */
    const unsigned char masked_hello[] = {
        0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d,
        'H' ^ 0x37, 'e' ^ 0xfa, 'l' ^ 0x21, 'l' ^ 0x3d, 'o' ^ 0x37
    };
    ws.rbuf_len = 0;
    memcpy(ws.rbuf, masked_hello, 3); /* partial: must ask for more */
    ws.rbuf_len = 3;
    unsigned char *payload = NULL;
    size_t plen = 0;
    bool fin = false;
    int opcode = 0;
    if (ws_parse_frame(&ws, &payload, &plen, &fin, &opcode) != 0) {
        fprintf(stderr, "ws: parsed a truncated frame\n");
        ok = false;
    }
    free(payload);
    payload = NULL;

    memcpy(ws.rbuf, masked_hello, sizeof masked_hello);
    ws.rbuf_len = sizeof masked_hello;
    if (ws_parse_frame(&ws, &payload, &plen, &fin, &opcode) != 1 ||
        !fin || opcode != 0x1 || plen != 5 || memcmp(payload, "Hello", 5) != 0) {
        fprintf(stderr, "ws: masked text frame decoded wrongly\n");
        ok = false;
    }
    free(payload);
    payload = NULL;

    /* 16-bit length, ping opcode, empty payload. */
    const unsigned char ping16[] = { 0x89, 0x7E, 0x00, 0x03, 'p', 'i', 'n' };
    memcpy(ws.rbuf, ping16, sizeof ping16);
    ws.rbuf_len = sizeof ping16;
    if (ws_parse_frame(&ws, &payload, &plen, &fin, &opcode) != 1 ||
        opcode != 0x9 || plen != 3 || memcmp(payload, "pin", 3) != 0) {
        fprintf(stderr, "ws: ping frame decoded wrongly\n");
        ok = false;
    }
    free(payload);
    payload = NULL;

    /* Close frame with no payload. */
    const unsigned char close_frame[] = { 0x88, 0x00 };
    memcpy(ws.rbuf, close_frame, sizeof close_frame);
    ws.rbuf_len = sizeof close_frame;
    if (ws_parse_frame(&ws, &payload, &plen, &fin, &opcode) != 1 || opcode != 0x8) {
        fprintf(stderr, "ws: close frame decoded wrongly\n");
        ok = false;
    }
    free(payload);

    free(ws.rbuf);
    if (ok) printf("ws self-test: ok (accept digest, masked/short/long frames)\n");
    return ok;
}

WsStatus ws_recv_message(WsConnection *ws, char **out, int timeout_ms) {
    if (!ws || !ws->connected) return WS_ERROR;
    *out = NULL;

    for (;;) {
        /* Try to complete a message from whatever we already have buffered. */
        unsigned char *payload = NULL;
        size_t plen = 0;
        bool fin = false;
        int opcode = 0;
        int r = ws_parse_frame(ws, &payload, &plen, &fin, &opcode);
        if (r == 0) {
            /* Need more bytes: wait for them with a timeout. */
            if (ws->fd < 0) return WS_ERROR;

            /* select() watches the socket, but decrypted bytes may already be
             * buffered inside the SSL object; waiting there would stall until
             * the timeout even though a frame is ready. */
            if (ws->ssl && SSL_pending((SSL *)ws->ssl) > 0) {
                unsigned char *tmp = static_cast<unsigned char*>(malloc(16384));
                if (!tmp) return WS_ERROR;
                int n = BIO_read((BIO *)ws->bio, tmp, 16384);
                if (n <= 0) {
                    free(tmp);
                    if (n < 0 && BIO_should_retry((BIO *)ws->bio)) continue;
                    return WS_CLOSED;
                }
                bool grown = ws_ensure_rbuf(ws, ws->rbuf_len + (size_t)n);
                if (grown) {
                    memcpy(ws->rbuf + ws->rbuf_len, tmp, (size_t)n);
                    ws->rbuf_len += (size_t)n;
                }
                free(tmp);
                if (!grown) return WS_ERROR;
                continue;
            }

            fd_set set;
            FD_ZERO(&set);
            FD_SET(ws->fd, &set);
            struct timeval tv;
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            int s = select(ws->fd + 1, &set, NULL, NULL, &tv);
            if (s < 0) return WS_ERROR;
            if (s == 0) return WS_TIMEOUT;
            unsigned char tmp[16384];
            int n = BIO_read((BIO *)ws->bio, tmp, sizeof tmp);
            if (n <= 0) {
                if (n < 0 && BIO_should_retry((BIO *)ws->bio)) continue;
                return WS_CLOSED;
            }
            if (!ws_ensure_rbuf(ws, ws->rbuf_len + (size_t)n)) return WS_ERROR;
            memcpy(ws->rbuf + ws->rbuf_len, tmp, (size_t)n);
            ws->rbuf_len += (size_t)n;
            continue;
        }
        if (r < 0) return WS_ERROR;

        /* We got a frame. Handle control frames, accumulate data ones. */
        switch (opcode) {
            case 0x8: /* close */
                free(payload);
                return WS_CLOSED;
            case 0x9: /* ping -> reply with pong */
                ws_send_pong(ws, payload, plen);
                free(payload);
                continue;
            case 0xA: /* pong */
                free(payload);
                continue;
            case 0x0: /* continuation */
            case 0x1: /* text */
            case 0x2: /* binary */
            {
                if (!ws->frag_active) {
                    /* Start of a (possibly multi-frame) message. */
                    if (opcode == 0x0) { free(payload); continue; } /* unexpected */
                    ws->frag_active = true;
                    ws->frag_opcode = opcode;
                    if (ws->acc) ws->acc_len = 0;
                }
                /* append payload to accumulator */
                if (plen > 0) {
                    size_t need = ws->acc_len + plen;
                    if (need > ws->acc_cap) {
                        size_t nc = ws->acc_cap ? ws->acc_cap * 2 : 4096;
                        while (nc < need) nc *= 2;
                        unsigned char *na = static_cast<unsigned char*>(realloc(ws->acc, nc));
                        if (!na) { free(payload); return WS_ERROR; }
                        ws->acc = na;
                        ws->acc_cap = nc;
                    }
                    memcpy(ws->acc + ws->acc_len, payload, plen);
                    ws->acc_len += plen;
                }
                free(payload);
                if (fin) {
                    char *msg = static_cast<char*>(malloc(ws->acc_len + 1));
                    if (!msg) return WS_ERROR;
                    memcpy(msg, ws->acc, ws->acc_len);
                    msg[ws->acc_len] = '\0';
                    ws->acc_len = 0;
                    ws->frag_active = false;
                    *out = msg;
                    return WS_OK;
                }
                continue;
            }
            default:
                free(payload);
                continue;
        }
    }
}
