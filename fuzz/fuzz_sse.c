/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SSE parser, through the public API (kamak/sse.h). Invariants: feeding the
 * input in chunks of any size dispatches exactly the events of a one-shot
 * feed of the internal parser, with the same last event ID and retry time;
 * after a reset, the same input dispatches the same events again; the parser
 * never reads out of bounds.
 */
#include <stdlib.h>
#include <string.h>

#include "kamak/sse.h"
#include "sse.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum { MAX_EVENT = 1024 };

typedef struct log {
    kamak__buf text;
    size_t events;
    const kamak__sse *internal; /* the internal path: where its last event ID is */
} log;

static kamak_status record(log *l, kamak_str event, kamak_str d, kamak_str id)
{
    CHECK(event.len != 0);
    l->events++;
    const kamak_str parts[3] = {event, d, id};
    kamak_status st = KAMAK_OK;
    for (int i = 0; st == KAMAK_OK && i < 3; i++) {
        st = kamak__buf_append(&l->text, parts[i].ptr, parts[i].len);
        if (st == KAMAK_OK) {
            st = kamak__buf_append_byte(&l->text, 0);
        }
    }
    return st;
}

static kamak_status on_internal(void *user, kamak_str event, kamak_str d)
{
    log *l = user;
    return record(l, event, d, (kamak_str){l->internal->last_id, l->internal->last_id_len});
}

static kamak_status on_public(void *user, kamak_str event, kamak_str d, kamak_str id)
{
    return record(user, event, d, id);
}

static void log_init(log *l)
{
    kamak__buf_init(&l->text, NULL, 0);
    l->events = 0;
    l->internal = NULL;
}

static bool log_eq(const log *a, const log *b)
{
    return a->events == b->events && a->text.len == b->text.len &&
           (a->text.len == 0 || memcmp(a->text.data, b->text.data, a->text.len) == 0);
}

static kamak_status feed_chunks(kamak_sse *p, const char *s, size_t n, size_t chunk, log *l)
{
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; st == KAMAK_OK && i < n; i += chunk) {
        size_t len = n - i < chunk ? n - i : chunk;
        st = kamak_sse_feed(p, s + i, len, on_public, l);
    }
    return st;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1) {
        return 0;
    }
    size_t chunk = (size_t)data[0] % 16 + 1;
    size_t n = size - 1;
    char *s = malloc(n != 0 ? n : 1);
    if (s == NULL) {
        return 0;
    }
    if (n != 0) {
        memcpy(s, data + 1, n);
    }

    /* The internal parser, fed in one go. */
    kamak__sse in;
    kamak__sse_init(&in, NULL, MAX_EVENT);
    log whole;
    log_init(&whole);
    whole.internal = &in;
    kamak_status a = kamak__sse_feed(&in, s, n, on_internal, &whole);

    /* The public parser, fed in chunks. */
    kamak_sse_options o = KAMAK_SSE_OPTIONS_INIT;
    o.max_event_bytes = MAX_EVENT;
    kamak_sse *p = NULL;
    log parts;
    log_init(&parts);
    kamak_status b = kamak_sse_create(&o, NULL, &p);
    if (b == KAMAK_OK) {
        b = feed_chunks(p, s, n, chunk, &parts);
    }
    if (a != KAMAK_ERR_NO_MEMORY && b != KAMAK_ERR_NO_MEMORY) {
        /* Also when an event is too large: where the chunks end makes no difference. */
        CHECK(a == b);
        CHECK(log_eq(&whole, &parts));
    }
    if (a == KAMAK_OK && b == KAMAK_OK) {
        kamak_str id = kamak_sse_last_event_id(p);
        CHECK(id.len == in.last_id_len && memcmp(id.ptr, in.last_id, id.len) == 0);
        CHECK(kamak_sse_retry_ms(p) == in.retry_ms);
        CHECK(in.retry_ms >= -1 && in.retry_ms <= 86400000);

        /* After a reset, the same stream dispatches the same events again. The IDs are
         * the same unless the first pass set one: a reset keeps it, so compare without. */
        if (id.len == 0) {
            kamak_sse_reset(p);
            log again;
            log_init(&again);
            if (feed_chunks(p, s, n, chunk, &again) == KAMAK_OK) {
                CHECK(log_eq(&parts, &again));
            }
            kamak__buf_dispose(&again.text);
        }
    }
    kamak_sse_free(p);
    kamak__sse_dispose(&in);
    kamak__buf_dispose(&whole.text);
    kamak__buf_dispose(&parts.text);
    free(s);
    return 0;
}
