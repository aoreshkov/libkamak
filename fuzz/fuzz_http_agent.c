/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The response parser of the HTTP agent (kamak/http_agent.h), fed what libcurl
 * would hand over: header lines, then body bytes in chunks. The first byte
 * chooses the options; the input up to the first NUL byte is the header lines
 * (split at LF), the rest is the body.
 *
 * Invariants: a response is reported with a status from 200 to 999 and fields
 * whose names are tokens and whose values have no surrounding whitespace and
 * no CR, LF or NUL, within the header limits; data passed on stays within the
 * body limit; once stopped, nothing more is reported; the events are those the
 * public SSE parser finds in the same body; nothing reads out of bounds.
 */
#include <stdlib.h>
#include <string.h>

#include "http_response.h"
#include "kamak/sse.h"
#include "xheader.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum { SMALL_EVENT = 64, SMALL_BODY = 256 };

typedef struct seen {
    kamak__http_resp *r;
    size_t max_body;
    size_t data;    /* bytes passed to on_data for the current response */
    size_t events;  /* events passed to on_event */
    size_t calls;   /* callbacks */
    size_t stop_at; /* stop the response at this callback (0: never) */
    bool stopped;
    kamak__buf body; /* the body bytes of an event-stream response, as fed */
} seen;

static void after_call(seen *s)
{
    CHECK(!s->stopped);
    if (++s->calls == s->stop_at) {
        s->stopped = true;
        s->r->stopped = true;
    }
}

static kamak_status on_response(void *user, int status, const kamak_header *h, size_t n)
{
    seen *s = user;
    after_call(s);
    CHECK(status >= 200 && status <= 999);
    CHECK(n <= KAMAK__HTTP_MAX_FIELDS);
    size_t bytes = 0;
    for (size_t i = 0; i < n; i++) {
        CHECK(h[i].name.len != 0);
        for (size_t k = 0; k < h[i].name.len; k++) {
            CHECK(kamak__http_tchar((unsigned char)h[i].name.ptr[k]));
        }
        kamak_str v = h[i].value;
        if (v.len != 0) {
            CHECK(v.ptr[0] != ' ' && v.ptr[0] != '\t');
            CHECK(v.ptr[v.len - 1] != ' ' && v.ptr[v.len - 1] != '\t');
            CHECK(memchr(v.ptr, '\r', v.len) == NULL && memchr(v.ptr, '\n', v.len) == NULL &&
                  memchr(v.ptr, '\0', v.len) == NULL);
        }
        bytes += h[i].name.len + v.len;
    }
    CHECK(bytes <= KAMAK__HTTP_MAX_HEADER_BYTES);
    s->data = 0;
    return KAMAK_OK;
}

static kamak_status on_data(void *user, const char *bytes, size_t len)
{
    seen *s = user;
    after_call(s);
    CHECK(len != 0);
    s->data += len;
    CHECK(s->data <= s->max_body);
    volatile char first = bytes[0];
    volatile char last = bytes[len - 1];
    (void)first;
    (void)last;
    return KAMAK_OK;
}

static kamak_status on_event(void *user, kamak_str event, kamak_str d, kamak_str id)
{
    seen *s = user;
    after_call(s);
    CHECK(event.len != 0);
    CHECK(id.len < 256);
    (void)d;
    s->events++;
    return KAMAK_OK;
}

static kamak_status count_event(void *user, kamak_str event, kamak_str d, kamak_str id)
{
    (void)event;
    (void)d;
    (void)id;
    (*(size_t *)user)++;
    return KAMAK_OK;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size == 0) {
        return 0;
    }
    uint8_t flags = data[0];
    const char *in = (const char *)data + 1;
    size_t len = size - 1;
    bool sse = (flags & 1) != 0;
    bool small = (flags & 2) != 0;
    size_t chunk = (size_t)(flags >> 4) + 1;

    seen s;
    memset(&s, 0, sizeof s);
    kamak__http_resp r;
    s.r = &r;
    s.max_body = small ? SMALL_BODY : KAMAK__HTTP_DEFAULT_MAX_BODY;
    s.stop_at = (flags & 4) != 0 ? 3 : 0;
    kamak__buf_init(&s.body, NULL, 0);
    kamak_http_transfer_callbacks cb = KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
    cb.on_response = on_response;
    cb.on_data = on_data;
    cb.on_event = on_event;
    cb.user = &s;
    kamak__http_resp_init(&r, NULL, &cb, sse, small ? SMALL_EVENT : 0, small ? SMALL_BODY : 0);

    const char *nul = memchr(in, '\0', len);
    size_t head_len = nul != NULL ? (size_t)(nul - in) : len;
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; st == KAMAK_OK && i < head_len;) {
        const char *lf = memchr(in + i, '\n', head_len - i);
        size_t n = lf != NULL ? (size_t)(lf - (in + i)) + 1 : head_len - i;
        st = kamak__http_resp_header(&r, in + i, n);
        i += n;
    }
    bool events = st == KAMAK_OK && r.head_done && r.sse;
    int status = kamak__http_resp_status(&r);
    CHECK(status == 0 || (status >= 200 && status <= 999));
    if (st == KAMAK_OK && nul != NULL) {
        const char *body = nul + 1;
        size_t body_len = len - head_len - 1;
        for (size_t i = 0; st == KAMAK_OK && i < body_len; i += chunk) {
            size_t n = body_len - i < chunk ? body_len - i : chunk;
            if (events && kamak__buf_append(&s.body, body + i, n) != KAMAK_OK) {
                events = false;
            }
            st = kamak__http_resp_body(&r, body + i, n);
        }
        if (s.stopped) {
            CHECK(st == KAMAK_ERR_CANCELLED || st == KAMAK_OK);
        }
    }
    /* With no error and no stop, the events are the public parser's. */
    if (events && st == KAMAK_OK && !s.stopped) {
        kamak_sse_options o = KAMAK_SSE_OPTIONS_INIT;
        o.max_event_bytes = small ? SMALL_EVENT : KAMAK__HTTP_DEFAULT_MAX_EVENT;
        kamak_sse *p = NULL;
        CHECK(kamak_sse_create(&o, NULL, &p) == KAMAK_OK);
        size_t n = 0;
        CHECK(kamak_sse_feed(p, s.body.data, s.body.len, count_event, &n) == KAMAK_OK);
        CHECK(n == s.events);
        kamak_sse_free(p);
    }
    kamak__buf_dispose(&s.body);
    kamak__http_resp_dispose(&r);
    return 0;
}
