/*
 * http.h - tiny HTTPS client built on OpenSSL (used for Discord's REST API).
 */
#ifndef CLAYCORD_HTTP_H
#define CLAYCORD_HTTP_H

#include <stddef.h>
#include <stdbool.h>

typedef struct {
    long   code;     /* HTTP status code, or -1 on transport/TLS error */
    bool   ok;       /* true if the request was transported (any HTTP code) */
    char  *body;     /* malloc'd, NUL terminated; may be NULL */
    size_t body_len;
} HttpResponse;

/* One-time OpenSSL initialisation (idempotent, thread-safe enough for us). */
void http_global_init(void);

/*
 * Perform an HTTPS request.
 *  method    - "GET"/"POST"/"PUT"/...
 *  url       - full https://host/path
 *  body      - request body (may be NULL)
 *  headers   - array of "Name: Value" strings (may be NULL when nheaders==0)
 *  nheaders  - number of entries in `headers`
 *  out       - result; call http_response_free() afterwards
 *
 * Returns true if the request was transported (even for 4xx/5xx). `out->ok`
 * mirrors this; `out->code` carries the HTTP status.
 */
bool http_request(const char *method, const char *url, const char *body,
                  const char **headers, int nheaders, HttpResponse *out);

/* Same, but the body is length-delimited and the caller picks the content
 * type. Multipart uploads need both: the parts are binary and the header is
 * not JSON. */
bool http_request_n(const char *method, const char *url, const void *body,
                    size_t body_len, const char *content_type,
                    const char **headers, int nheaders, HttpResponse *out);

void http_response_free(HttpResponse *r);

/* Checks the response-body machinery (header lookup, chunked framing,
 * Content-Length truncation) against synthetic responses. Run by
 * `claycord --self-test`; returns false after printing the failing case. */
bool http_selftest(void);

#endif /* CLAYCORD_HTTP_H */
