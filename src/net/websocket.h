/*
 * websocket.h - a small RFC 6455 WebSocket client over TLS (OpenSSL).
 *
 * Only the client->server masking and the server->client unmasking we need are
 * implemented, plus automatic PING/PONG handling. Enough for the Discord
 * gateway (JSON text frames, heartbeats, resume).
 */
#ifndef CLAYCORD_WEBSOCKET_H
#define CLAYCORD_WEBSOCKET_H

#include <stddef.h>
#include <stdbool.h>

typedef enum {
    WS_OK = 0,     /* a complete text message is available in *out */
    WS_TIMEOUT,    /* nothing arrived within the timeout (keep looping) */
    WS_CLOSED,     /* peer sent Close or the socket went away */
    WS_ERROR       /* transport error */
} WsStatus;

typedef struct {
    void   *ssl;
    void   *bio;
    int     fd;
    bool    connected;
    /* Reassembly buffer for incoming bytes. */
    unsigned char *rbuf;
    size_t rbuf_len;
    size_t rbuf_cap;
    /* In-progress fragmented message accumulator. */
    unsigned char *acc;
    size_t acc_len;
    size_t acc_cap;
    bool   frag_active;
    int    frag_opcode;
} WsConnection;

/* Connect + perform the WebSocket upgrade. Returns NULL on failure. */
WsConnection *ws_connect(const char *wss_url);

void ws_close(WsConnection *ws);

/* Send a UTF-8 text frame (always masked, per the spec). */
bool ws_send_text(WsConnection *ws, const char *text);

/* Send a PONG with the given payload (used to answer server PINGs). */
bool ws_send_pong(WsConnection *ws, const unsigned char *payload, size_t len);

/*
 * Block (up to timeout_ms) for the next complete application message.
 * On WS_OK, *out is a malloc'd NUL-terminated string (caller frees).
 */
WsStatus ws_recv_message(WsConnection *ws, char **out, int timeout_ms);

/* Checks the handshake digest and the frame parser against RFC 6455 vectors.
 * Run by `claycord --self-test`. */
bool ws_selftest(void);

#endif /* CLAYCORD_WEBSOCKET_H */
