/* SPDX-License-Identifier: Apache-2.0 */
#include "sse.h"

#include <string.h>

void kamak__sse_init(kamak__sse *p, const kamak_allocator *alloc, size_t max_event)
{
    size_t max = max_event != 0 ? max_event : (size_t)4 << 20;
    memset(p, 0, sizeof *p);
    p->retry_ms = -1;
    kamak__buf_init(&p->line, alloc, max);
    kamak__buf_init(&p->data, alloc, max);
    kamak__buf_init(&p->event, alloc, 256);
}

void kamak__sse_dispose(kamak__sse *p)
{
    kamak__buf_dispose(&p->line);
    kamak__buf_dispose(&p->data);
    kamak__buf_dispose(&p->event);
}

void kamak__sse_reset(kamak__sse *p)
{
    kamak__buf_clear(&p->line);
    kamak__buf_clear(&p->data);
    kamak__buf_clear(&p->event);
    /* An `id` field of the discarded event does not count. */
    memcpy(p->id_buf, p->last_id, p->last_id_len);
    p->id_buf_len = p->last_id_len;
    p->bom_len = 0;
    p->started = false;
    p->after_cr = false;
    p->has_data = false;
    p->failed = false;
}

static bool field_is(kamak_str f, const char *name)
{
    return kamak_str_eq(f, kamak_str_from_cstr(name));
}

static kamak_status dispatch(kamak__sse *p, kamak__sse_event_fn fn, void *user)
{
    kamak_status st = KAMAK_OK;
    /* The last event ID is updated even by an event without data (a priming event). */
    memcpy(p->last_id, p->id_buf, p->id_buf_len);
    p->last_id_len = p->id_buf_len;
    if (p->has_data) {
        size_t n = p->data.len;
        if (n != 0 && p->data.data[n - 1] == '\n') {
            n--; /* the LF appended after the last data line */
        }
        kamak_str event =
            p->event.len != 0 ? (kamak_str){p->event.data, p->event.len} : KAMAK_STR("message");
        st = fn(user, event, (kamak_str){p->data.data != NULL ? p->data.data : "", n});
    }
    kamak__buf_clear(&p->data);
    kamak__buf_clear(&p->event);
    p->has_data = false;
    return st;
}

static kamak_status process_line(kamak__sse *p, kamak__sse_event_fn fn, void *user)
{
    kamak_str line = {p->line.data != NULL ? p->line.data : "", p->line.len};
    if (line.len == 0) {
        return dispatch(p, fn, user);
    }
    if (line.ptr[0] == ':') {
        return KAMAK_OK; /* comment */
    }
    const char *colon = memchr(line.ptr, ':', line.len);
    kamak_str field = line;
    kamak_str value = {"", 0};
    if (colon != NULL) {
        field.len = (size_t)(colon - line.ptr);
        value.ptr = colon + 1;
        value.len = line.len - field.len - 1;
        if (value.len != 0 && value.ptr[0] == ' ') {
            value.ptr++;
            value.len--;
        }
    }
    if (field_is(field, "data")) {
        p->has_data = true;
        KAMAK__TRY(kamak__buf_append(&p->data, value.ptr, value.len));
        return kamak__buf_append_byte(&p->data, '\n');
    }
    if (field_is(field, "event")) {
        kamak__buf_clear(&p->event);
        return kamak__buf_append(&p->event, value.ptr, value.len);
    }
    if (field_is(field, "id")) {
        if (memchr(value.ptr, '\0', value.len) == NULL && value.len < sizeof p->id_buf) {
            memcpy(p->id_buf, value.ptr, value.len);
            p->id_buf_len = value.len;
        }
        return KAMAK_OK;
    }
    if (field_is(field, "retry")) {
        enum { DAY_MS = 86400000 };
        int64_t ms = 0;
        size_t i = 0;
        for (; i < value.len && value.ptr[i] >= '0' && value.ptr[i] <= '9'; i++) {
            if (ms <= DAY_MS) { /* past a day the value no longer matters */
                ms = ms * 10 + (value.ptr[i] - '0');
            }
        }
        if (i == value.len && i != 0) {
            p->retry_ms = ms < DAY_MS ? ms : DAY_MS; /* only ASCII digits; at most a day */
        }
        return KAMAK_OK;
    }
    return KAMAK_OK; /* unknown fields are ignored */
}

kamak_status kamak__sse_feed(kamak__sse *p, const char *bytes, size_t len, kamak__sse_event_fn fn,
                             void *user)
{
    if (p->failed) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_status st = KAMAK_OK;
    size_t i = 0;
    while (!p->started && i < len) {
        static const char bom[] = "\xEF\xBB\xBF";
        if (bytes[i] == bom[p->bom_len]) {
            i++;
            p->started = ++p->bom_len == 3;
        } else {
            p->started = true; /* not a BOM: what looked like one is data */
            st = kamak__buf_append(&p->line, bom, p->bom_len);
        }
    }
    while (st == KAMAK_OK && i < len) {
        char ch = bytes[i];
        if (p->after_cr) {
            p->after_cr = false;
            if (ch == '\n') {
                i++;
                continue;
            }
        }
        if (ch == '\r' || ch == '\n') {
            p->after_cr = ch == '\r';
            st = process_line(p, fn, user);
            kamak__buf_clear(&p->line);
            i++;
            continue;
        }
        /* Copy the run up to the next line terminator in one go. */
        size_t j = i;
        while (j < len && bytes[j] != '\r' && bytes[j] != '\n') {
            j++;
        }
        st = kamak__buf_append(&p->line, bytes + i, j - i);
        i = j;
    }
    if (st != KAMAK_OK) {
        p->failed = true;
    }
    return st;
}

/* ---- The public parser (kamak/sse.h) ------------------------------------ */

struct kamak_sse {
    kamak__sse inner;
    const kamak_allocator *alloc;
    kamak_sse_event_fn fn; /* set for the duration of a feed */
    void *user;
    bool feeding;
};

kamak_status kamak_sse_create(const kamak_sse_options *options, const kamak_allocator *alloc,
                              kamak_sse **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    kamak_sse_options o = KAMAK_SSE_OPTIONS_INIT;
    if (options != NULL) {
        if (!KAMAK__OPTS_VALID(options, kamak_sse_options)) {
            return KAMAK__OPTS_ERROR(options, kamak_sse_options);
        }
        memcpy(&o, options, options->struct_size);
    }
    alloc = kamak__alloc_or_default(alloc);
    kamak_sse *p = kamak__malloc(alloc, sizeof *p);
    if (p == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memset(p, 0, sizeof *p);
    p->alloc = alloc;
    kamak__sse_init(&p->inner, alloc, o.max_event_bytes);
    *out = p;
    return KAMAK_OK;
}

/* The internal callback has no id: the last event ID is set just before it runs. */
static kamak_status trampoline(void *user, kamak_str event, kamak_str data)
{
    kamak_sse *p = user;
    kamak_str id = {p->inner.last_id, p->inner.last_id_len};
    return p->fn(p->user, event, data, id);
}

kamak_status kamak_sse_feed(kamak_sse *p, const char *bytes, size_t len, kamak_sse_event_fn fn,
                            void *user)
{
    if (p == NULL || fn == NULL || (bytes == NULL && len != 0) || p->feeding) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    p->fn = fn;
    p->user = user;
    p->feeding = true;
    kamak_status st = kamak__sse_feed(&p->inner, bytes != NULL ? bytes : "", len, trampoline, p);
    p->feeding = false;
    p->fn = NULL;
    p->user = NULL;
    return st;
}

kamak_str kamak_sse_last_event_id(const kamak_sse *p)
{
    if (p == NULL) {
        return (kamak_str){"", 0};
    }
    return (kamak_str){p->inner.last_id, p->inner.last_id_len};
}

int64_t kamak_sse_retry_ms(const kamak_sse *p)
{
    return p != NULL ? p->inner.retry_ms : -1;
}

void kamak_sse_reset(kamak_sse *p)
{
    if (p != NULL) {
        kamak__sse_reset(&p->inner);
    }
}

void kamak_sse_free(kamak_sse *p)
{
    if (p == NULL) {
        return;
    }
    kamak__sse_dispose(&p->inner);
    kamak__free(p->alloc, p);
}
