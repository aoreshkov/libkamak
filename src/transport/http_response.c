/* SPDX-License-Identifier: Apache-2.0 */
#include "http_response.h"

#include <string.h>

#include "xheader.h"

void kamak__http_resp_init(kamak__http_resp *r, const kamak_allocator *alloc,
                           const kamak_http_transfer_callbacks *cb, bool sse, size_t max_event,
                           size_t max_body)
{
    memset(r, 0, sizeof *r);
    r->alloc = alloc;
    r->cb = (kamak_http_transfer_callbacks)KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
    if (cb != NULL) {
        size_t n = cb->struct_size < sizeof r->cb ? cb->struct_size : sizeof r->cb;
        memcpy(&r->cb, cb, n);
        r->cb.struct_size = (uint32_t)sizeof r->cb;
    }
    r->want_sse = sse;
    r->max_body = max_body != 0 ? max_body : KAMAK__HTTP_DEFAULT_MAX_BODY;
    kamak__buf_init(&r->bytes, alloc, KAMAK__HTTP_MAX_HEADER_BYTES);
    kamak__sse_init(&r->parser, alloc, max_event != 0 ? max_event : KAMAK__HTTP_DEFAULT_MAX_EVENT);
}

void kamak__http_resp_dispose(kamak__http_resp *r)
{
    kamak__buf_dispose(&r->bytes);
    kamak__free(r->alloc, r->fields);
    r->fields = NULL;
    r->field_count = 0;
    r->field_cap = 0;
    kamak__sse_dispose(&r->parser);
}

int kamak__http_resp_status(const kamak__http_resp *r)
{
    return r->head_done ? r->status : 0;
}

static char lower(char c)
{
    if (c >= 'A' && c <= 'Z') {
        c = (char)(c - 'A' + 'a');
    }
    return c;
}

static bool eq_ci(const char *a, size_t n, const char *lit)
{
    size_t ln = strlen(lit);
    if (n != ln) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (lower(a[i]) != lit[i]) {
            return false;
        }
    }
    return true;
}

static bool is_ows(char c)
{
    return c == ' ' || c == '\t';
}

/* The response's Content-Type is text/event-stream (parameters allowed). */
static bool is_event_stream(const kamak__http_resp *r)
{
    static const char want[] = "text/event-stream";
    const size_t wl = sizeof want - 1;
    for (size_t i = 0; i < r->field_count; i++) {
        const kamak__http_field *f = &r->fields[i];
        if (!eq_ci(r->bytes.data + f->name, f->name_len, "content-type")) {
            continue;
        }
        const char *v = r->bytes.data + f->value;
        size_t vl = f->value_len;
        if (vl < wl || !eq_ci(v, wl, want)) {
            return false; /* the first Content-Type decides */
        }
        return vl == wl || v[wl] == ';' || is_ows(v[wl]);
    }
    return false;
}

/* Reports the response whose header block just ended. */
static kamak_status report(kamak__http_resp *r)
{
    r->head_done = true;
    r->sse = r->want_sse && is_event_stream(r);
    r->body_len = 0;
    kamak__sse_reset(&r->parser);
    kamak_status st = KAMAK_OK;
    if (r->cb.on_response != NULL && !r->stopped) {
        kamak_header *view = NULL;
        if (r->field_count != 0) {
            view = kamak__malloc_n(r->alloc, r->field_count, sizeof *view);
            if (view == NULL) {
                return KAMAK_ERR_NO_MEMORY;
            }
            for (size_t i = 0; i < r->field_count; i++) {
                const kamak__http_field *f = &r->fields[i];
                view[i].name = (kamak_str){r->bytes.data + f->name, f->name_len};
                view[i].value = (kamak_str){r->bytes.data + f->value, f->value_len};
            }
        }
        st = r->cb.on_response(r->cb.user, r->status, view, r->field_count);
        kamak__free(r->alloc, view);
    }
    kamak__buf_clear(&r->bytes);
    r->field_count = 0;
    return st;
}

/* "HTTP/<version> <3 digits>[ <reason>]" */
static kamak_status status_line(kamak__http_resp *r, const char *p, size_t n)
{
    size_t i = 5;
    while (i < n && p[i] != ' ') {
        i++;
    }
    while (i < n && p[i] == ' ') {
        i++;
    }
    if (n - i < 3 || (n - i > 3 && p[i + 3] != ' ')) {
        return KAMAK_ERR_PROTOCOL;
    }
    int code = 0;
    for (size_t k = 0; k < 3; k++) {
        if (p[i + k] < '0' || p[i + k] > '9') {
            return KAMAK_ERR_PROTOCOL;
        }
        code = code * 10 + (p[i + k] - '0');
    }
    if (code < 100) {
        return KAMAK_ERR_PROTOCOL;
    }
    r->status = code;
    r->in_block = true;
    r->head_done = false; /* a new response: libcurl follows a redirect */
    kamak__buf_clear(&r->bytes);
    r->field_count = 0;
    return KAMAK_OK;
}

static kamak_status add_field(kamak__http_resp *r, const char *name, size_t nl, const char *value,
                              size_t vl)
{
    if (r->field_count == KAMAK__HTTP_MAX_FIELDS ||
        nl + vl > KAMAK__HTTP_MAX_HEADER_BYTES - r->bytes.len) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    if (r->field_count == r->field_cap) {
        size_t cap = r->field_cap != 0 ? r->field_cap * 2 : 16;
        kamak__http_field *f =
            kamak__realloc(r->alloc, r->fields, r->field_cap * sizeof *f, cap * sizeof *f);
        if (f == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        r->fields = f;
        r->field_cap = cap;
    }
    kamak_status st = kamak__buf_reserve(&r->bytes, nl + vl); /* then neither append fails */
    if (st != KAMAK_OK) {
        return st;
    }
    kamak__http_field f = {(uint32_t)r->bytes.len, (uint32_t)nl, (uint32_t)(r->bytes.len + nl),
                           (uint32_t)vl};
    (void)kamak__buf_append(&r->bytes, name, nl);
    (void)kamak__buf_append(&r->bytes, value, vl);
    r->fields[r->field_count++] = f;
    return KAMAK_OK;
}

/* An obs-fold line continues the last field's value, joined by one space (RFC 9112, 5.2). */
static kamak_status fold(kamak__http_resp *r, const char *v, size_t vl)
{
    if (r->field_count == 0) {
        return KAMAK_ERR_PROTOCOL;
    }
    if (vl == 0) {
        return KAMAK_OK;
    }
    kamak__http_field *f = &r->fields[r->field_count - 1];
    if (vl + 1 > KAMAK__HTTP_MAX_HEADER_BYTES - r->bytes.len) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    kamak_status st = kamak__buf_reserve(&r->bytes, vl + 1); /* then neither append fails */
    if (st != KAMAK_OK) {
        return st;
    }
    if (f->value_len != 0) {
        (void)kamak__buf_append_byte(&r->bytes, ' ');
    }
    (void)kamak__buf_append(&r->bytes, v, vl);
    f->value_len = (uint32_t)(r->bytes.len - f->value); /* the value is the last bytes */
    return KAMAK_OK;
}

kamak_status kamak__http_resp_header(kamak__http_resp *r, const char *line, size_t len)
{
    while (len != 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) {
        len--;
    }
    if (len >= 5 && memcmp(line, "HTTP/", 5) == 0) {
        return r->in_block ? KAMAK_ERR_PROTOCOL : status_line(r, line, len);
    }
    if (!r->in_block) {
        return r->head_done ? KAMAK_OK : KAMAK_ERR_PROTOCOL; /* trailers are ignored */
    }
    if (len == 0) {
        r->in_block = false;
        if (r->status < 200) {
            kamak__buf_clear(&r->bytes); /* 1xx: the real response follows */
            r->field_count = 0;
            return KAMAK_OK;
        }
        return report(r);
    }
    if (is_ows(line[0])) {
        if (memchr(line, '\0', len) != NULL || memchr(line, '\r', len) != NULL ||
            memchr(line, '\n', len) != NULL) {
            return KAMAK_OK; /* not a continuation: skipped */
        }
        size_t i = 0;
        while (i < len && is_ows(line[i])) {
            i++;
        }
        size_t end = len;
        while (end > i && is_ows(line[end - 1])) {
            end--;
        }
        return fold(r, line + i, end - i);
    }
    const char *colon = memchr(line, ':', len);
    size_t nl = colon != NULL ? (size_t)(colon - line) : 0;
    for (size_t i = 0; i < nl; i++) {
        if (!kamak__http_tchar((unsigned char)line[i])) {
            nl = 0;
            break;
        }
    }
    if (nl == 0 || memchr(line, '\0', len) != NULL || memchr(line, '\r', len) != NULL ||
        memchr(line, '\n', len) != NULL) {
        return KAMAK_OK; /* not a field: skipped */
    }
    size_t i = nl + 1;
    while (i < len && is_ows(line[i])) {
        i++;
    }
    size_t end = len;
    while (end > i && is_ows(line[end - 1])) {
        end--;
    }
    return add_field(r, line, nl, line + i, end - i);
}

static kamak_status on_event(void *user, kamak_str event, kamak_str data)
{
    kamak__http_resp *r = user;
    if (r->stopped) {
        return KAMAK_ERR_CANCELLED;
    }
    if (r->cb.on_event == NULL) {
        return KAMAK_OK;
    }
    kamak_str id = {r->parser.last_id, r->parser.last_id_len};
    kamak_status st = r->cb.on_event(r->cb.user, event, data, id);
    return st == KAMAK_OK && r->stopped ? KAMAK_ERR_CANCELLED : st;
}

kamak_status kamak__http_resp_body(kamak__http_resp *r, const char *bytes, size_t len)
{
    if (r->stopped) {
        return KAMAK_ERR_CANCELLED;
    }
    if (!r->head_done || r->in_block) {
        return KAMAK_ERR_PROTOCOL;
    }
    if (len == 0) {
        return KAMAK_OK;
    }
    if (r->sse) {
        return kamak__sse_feed(&r->parser, bytes, len, on_event, r);
    }
    if (len > r->max_body - r->body_len) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    r->body_len += len;
    if (r->cb.on_data == NULL) {
        return KAMAK_OK;
    }
    kamak_status st = r->cb.on_data(r->cb.user, bytes, len);
    return st == KAMAK_OK && r->stopped ? KAMAK_ERR_CANCELLED : st;
}
