/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The response side of an HTTP agent request (kamak/http_agent.h), without I/O:
 * header lines and body bytes go in as libcurl hands them over; the request's
 * callbacks come out. Portable core: no OS calls.
 */
#ifndef KAMAK_TRANSPORT_HTTP_RESPONSE_H
#define KAMAK_TRANSPORT_HTTP_RESPONSE_H

#include "buf.h"
#include "internal.h"
#include "kamak/http_agent.h"
#include "sse.h"

#define KAMAK__HTTP_MAX_HEADER_BYTES 131072u /* names and values of one header block */
#define KAMAK__HTTP_MAX_FIELDS 1024u         /* fields of one header block */
#define KAMAK__HTTP_DEFAULT_MAX_EVENT ((size_t)16 << 20)
#define KAMAK__HTTP_DEFAULT_MAX_BODY ((size_t)64 << 20)

typedef struct kamak__http_field {
    uint32_t name; /* offsets into kamak__http_resp.bytes */
    uint32_t name_len;
    uint32_t value;
    uint32_t value_len;
} kamak__http_field;

typedef struct kamak__http_resp {
    const kamak_allocator *alloc;
    kamak_http_transfer_callbacks cb;
    bool want_sse; /* read a text/event-stream body as events */
    size_t max_body;
    kamak__buf bytes; /* names and values of the header block being read */
    kamak__http_field *fields;
    size_t field_count;
    size_t field_cap;
    int status;     /* of the header block being read, or of the response reported */
    bool in_block;  /* a status line was read: its fields follow */
    bool head_done; /* the response was reported: the body follows */
    bool sse;       /* the body is read as events */
    size_t body_len;
    kamak__sse parser;
    bool stopped; /* the request was cancelled: report nothing more */
} kamak__http_resp;

/*
 * @p cb is copied (its struct_size bytes, the rest defaulted). @p max_event 0:
 * 16 MiB; @p max_body 0: 64 MiB.
 */
KAMAK__HIDDEN void kamak__http_resp_init(kamak__http_resp *r, const kamak_allocator *alloc,
                                         const kamak_http_transfer_callbacks *cb, bool sse,
                                         size_t max_event, size_t max_body);
KAMAK__HIDDEN void kamak__http_resp_dispose(kamak__http_resp *r);

/*
 * One header line, its CR LF included or not: a status line ("HTTP/1.1 200
 * OK"), a field, a folded continuation, or the blank line that ends a block.
 * The blank line of a final (non-1xx) block reports the response. A status
 * line after that starts a new response (libcurl following a redirect); other
 * lines after it (trailers) are ignored. Returns KAMAK_OK,
 * KAMAK_ERR_LIMIT_EXCEEDED, KAMAK_ERR_PROTOCOL for a malformed status line or
 * a field outside a block, KAMAK_ERR_NO_MEMORY, or what on_response returned.
 */
KAMAK__HIDDEN kamak_status kamak__http_resp_header(kamak__http_resp *r, const char *line,
                                                   size_t len);

/*
 * The next body bytes: events or data, by the reported response. Returns
 * KAMAK_OK, KAMAK_ERR_CANCELLED once stopped, KAMAK_ERR_LIMIT_EXCEEDED,
 * KAMAK_ERR_NO_MEMORY, KAMAK_ERR_PROTOCOL before the response was reported, or
 * what a callback returned.
 */
KAMAK__HIDDEN kamak_status kamak__http_resp_body(kamak__http_resp *r, const char *bytes,
                                                 size_t len);

/* The status of the response reported, or 0 before it was. */
KAMAK__HIDDEN int kamak__http_resp_status(const kamak__http_resp *r);

#endif /* KAMAK_TRANSPORT_HTTP_RESPONSE_H */
