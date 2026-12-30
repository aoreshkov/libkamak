/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Streamable HTTP client transport on the HTTP agent (kamak/http_agent.h).
 * Responses are collected in the agent's callbacks and delivered to the engine
 * from poll, after the agent's poll returns, so the engine and the application
 * may start and cancel requests freely while handling them.
 *
 * Legacy-era sessions (2025-11-25 and earlier), once the engine reports one:
 * the `Mcp-Session-Id` of the initialize response goes on every later request
 * and a DELETE ends the session on destroy; a GET stream carries the server's
 * own messages and is reopened when it ends, with `Last-Event-ID` once it had
 * an event with an id (waiting longer after each failure; never after a 405,
 * and after a 404 only for a new session; after another 4xx, which refuses the
 * resumption, without the id); a response stream that breaks before its
 * response is resumed with a GET and `Last-Event-ID`, after the server's
 * `retry` delay.
 *
 * HTTP+SSE (2024-11-05) servers: when the initialize POST is refused with a
 * 4xx, a GET of the URL is tried. If it opens an event stream whose first event
 * is `endpoint`, the server speaks the old transport: every POST goes to the
 * endpoint it names (same origin only) and the answers arrive on that stream,
 * matched to their requests by JSON-RPC id. The stream is the session: when it
 * ends, the requests awaiting an answer fail, and later ones report a 404 so
 * that the engine initializes a new session over a new stream.
 */
#include "kamak/http_client.h"

#if !KAMAK_HAS_HTTP_CLIENT

kamak_status kamak_http_client_transport_create(const kamak_http_client_options *options,
                                                kamak_client_transport *out)
{
    (void)options;
    (void)out;
    return KAMAK_ERR_UNSUPPORTED;
}

#else

#  include <curl/curl.h> /* the URL API, for HTTP+SSE endpoints */
#  include <limits.h>
#  include <string.h>

#  include "buf.h"
#  include "crypto.h"
#  include "deprecation.h"
#  include "http_agent_internal.h"
#  include "http_client_internal.h"
#  include "internal.h"
#  include "kamak/http_agent.h"
#  include "oauth_internal.h"
#  include "platform.h"
#  include "sse.h"
#  include "xheader.h"

#  define HC_DEFAULT_RETRY_MS 1000       /* reconnection delay without a `retry` field */
#  define HC_MAX_RESUMES 16              /* resumptions of one exchange */
#  define HC_MAX_LISTEN_BACKOFF_MS 30000 /* longest wait before reopening a failed GET stream */
#  define HC_MIN_RECONNECT_MS 100        /* before a reconnection the server may ask for forever */
#  define HC_STEADY_MS 1000              /* a GET stream open this long did not fail */
#  define HC_REPLY_TIMEOUT_MS 30000u     /* a POST of a notification or a response */
#  define HC_MAX_REPLIES 64              /* those in progress at once */
#  define HC_ANSWERED_MS 500             /* for a stream to end after its response */
#  define HC_DELETE_TIMEOUT_MS 2000u     /* ending the session on destroy */
#  define HC_MAX_AUTH 3                  /* authorizations for one request */
#  define HC_MAX_CHALLENGE 8192          /* WWW-Authenticate values kept */
#  define HC_MAX_ENDPOINT 4096           /* the URL of an HTTP+SSE `endpoint` event */

typedef struct hc_event {
    uint64_t exchange;
    bool end;
    bool resume; /* end of a resumable stream: data is the last event ID */
    int64_t retry_ms;
    unsigned resumes;
    kamak_status status;
    int http_status;
    char *data;
    size_t len;
    struct hc_event *next;
} hc_event;

typedef struct hc hc;

/* A request header field, owned: its name, then its value, in one allocation. */
typedef struct hc_field {
    char *mem;
    size_t name_len;
    size_t value_len;
} hc_field;

typedef struct hc_fields {
    hc_field *v;
    size_t n;
    size_t cap;
} hc_fields;

typedef enum hx_kind {
    HX_POST,   /* a message */
    HX_RESUME, /* GET resuming the response stream of an exchange */
    HX_LISTEN, /* GET stream for the server's own messages (legacy session) */
    HX_SSE     /* GET stream of the HTTP+SSE transport: the session and every answer */
} hx_kind;

typedef struct hx {
    hc *t;
    hx_kind kind;
    uint64_t exchange; /* 0: a notification, a response or the GET stream */
    bool initialize;   /* adopts the Mcp-Session-Id of its response */
    bool sent_session; /* carried Mcp-Session-Id */
    uint64_t start_at; /* not started yet: start then (monotonic ms) */
    uint64_t started;  /* when it started */
    uint64_t close_at; /* answered: close it then, unless it has ended by itself; 0: no */
    unsigned resumes;
    bool delivered;          /* a message arrived on it */
    bool sent_last_id;       /* a GET with Last-Event-ID */
    kamak_http_transfer *tr; /* NULL: not running */
    hc_fields fields;        /* the request's fields, without Authorization */
    const char *method;      /* NULL: GET, or POST with a body */
    char *body;
    size_t body_len;
    bool head_done;
    bool sse;
    bool json;
    kamak__buf buf; /* JSON body */
    /* The event stream's last event ID and `retry`: the position to resume from, and,
       once the transfer is over, where its stream got to. */
    char last_id[256];
    size_t last_id_len;
    bool moved; /* it is over, and its stream named another last event ID than the request */
    int64_t retry_ms;
    /* Authorization (t->o.oauth). */
    kamak__buf challenge; /* WWW-Authenticate values of the response */
    uint64_t auth_gen;    /* the token generation sent (0: none) */
    unsigned auth_attempts;
    bool auth_asked; /* the user was asked on its behalf */
    int auth_http;   /* the refusal awaiting authorization: 401 or 403 */
    bool await_auth; /* refused: authorize, then start again */
    /* HTTP+SSE. */
    bool await_endpoint; /* a POST held until the stream names its endpoint */
    uint64_t sse_gen;    /* the stream it was sent on */
    struct hx *next;
} hx;

struct hc {
    const kamak_allocator *alloc;
    kamak_client *client;
    kamak_http_agent *agent;
    char *url;
    hc_fields extra; /* the fields of the options */
    kamak_http_client_options o;
    size_t max;
    hx *xs;
    hc_event *head;
    hc_event *tail;
    kamak_status failed; /* a queued event could not be allocated */
    /* Legacy session. */
    char *session_id;      /* NULL: none */
    char *version;         /* protocol version of the session; NULL: modern era */
    bool listen_off;       /* the server does not offer the GET stream (405) */
    unsigned listen_fails; /* GET streams that failed since the last one that opened */
    /* HTTP+SSE (2024-11-05). */
    bool sse;           /* the server spoke HTTP+SSE: POSTs go to the endpoint */
    bool sse_reported;  /* the deprecation was reported */
    char *endpoint;     /* the POST URL the current stream named; NULL: none (yet) */
    uint64_t sse_gen;   /* the current stream (counts streams) */
    int fallback_http;  /* the status that refused the initialize POST */
    uint64_t *awaiting; /* exchanges POSTed on the current stream, answered on it */
    size_t awaiting_len;
    size_t awaiting_cap;
};

/* ---- Events --------------------------------------------------------------- */

static hc_event *queue(hc *t, uint64_t exchange, bool end, kamak_status st, int http,
                       kamak_str data)
{
    hc_event *e = kamak__calloc(t->alloc, 1, sizeof *e);
    char *copy = data.len != 0 ? kamak__malloc(t->alloc, data.len) : NULL;
    if (e == NULL || (data.len != 0 && copy == NULL)) {
        kamak__free(t->alloc, e);
        kamak__free(t->alloc, copy);
        t->failed = KAMAK_ERR_NO_MEMORY;
        return NULL;
    }
    if (copy != NULL) {
        memcpy(copy, data.ptr, data.len);
    }
    e->exchange = exchange;
    e->end = end;
    e->status = st;
    e->http_status = http;
    e->data = copy;
    e->len = data.len;
    if (t->tail != NULL) {
        t->tail->next = e;
    } else {
        t->head = e;
    }
    t->tail = e;
    return e;
}

/* ---- Response ---------------------------------------------------------------- */

static bool starts_with_ci(const char *s, size_t n, const char *prefix)
{
    size_t pl = strlen(prefix);
    if (n < pl) {
        return false;
    }
    for (size_t i = 0; i < pl; i++) {
        char a = s[i];
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a - 'A' + 'a');
        }
        if (a != prefix[i]) {
            return false;
        }
    }
    return true;
}

static bool name_is(kamak_str name, const char *lower)
{
    return name.len == strlen(lower) && starts_with_ci(name.ptr, name.len, lower);
}

/* A Content-Type value of the media type @p type (parameters allowed). */
static bool media_is(kamak_str v, const char *type)
{
    size_t n = strlen(type);
    return starts_with_ci(v.ptr, v.len, type) &&
           (v.len == n || v.ptr[n] == ';' || v.ptr[n] == ' ' || v.ptr[n] == '\t');
}

static kamak_status adopt_session(hc *t, kamak_str id)
{
    char *copy = kamak__malloc_str(t->alloc, id.len);
    if (copy == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(copy, id.ptr, id.len);
    copy[id.len] = '\0';
    kamak__free(t->alloc, t->session_id);
    t->session_id = copy;
    return KAMAK_OK;
}

/* The response's header fields: the session it names, its challenge, its body type. */
static kamak_status on_response(void *user, int http, const kamak_header *h, size_t n)
{
    hx *x = user;
    x->head_done = true;
    kamak__buf_clear(&x->challenge);
    bool typed = false;
    kamak_str sid = {NULL, 0}; /* of any length the header section may have */
    for (size_t i = 0; i < n; i++) {
        kamak_str v = h[i].value;
        if (name_is(h[i].name, "mcp-session-id")) {
            bool visible = true;
            for (size_t k = 0; visible && k < v.len; k++) {
                visible = v.ptr[k] >= 0x21 && v.ptr[k] <= 0x7e; /* visible ASCII only */
            }
            sid = visible ? v : (kamak_str){NULL, 0};
        } else if (name_is(h[i].name, "www-authenticate")) {
            if (v.len != 0 && x->challenge.len + v.len + 2 <= HC_MAX_CHALLENGE) {
                if (x->challenge.len != 0) {
                    (void)kamak__buf_append(&x->challenge, ", ", 2); /* best effort */
                }
                (void)kamak__buf_append(&x->challenge, v.ptr, v.len);
            }
        } else if (name_is(h[i].name, "content-type") && !typed) {
            typed = true; /* the first one decides, as for the agent */
            x->sse = media_is(v, "text/event-stream");
            x->json = media_is(v, "application/json");
        }
    }
    if (http >= 200 && http < 300 && x->initialize && sid.len != 0 && !x->t->sse) {
        return adopt_session(x->t, sid);
    }
    return KAMAK_OK;
}

static char lower_ascii(char c)
{
    if (c >= 'A' && c <= 'Z') {
        c = (char)(c - 'A' + 'a');
    }
    return c;
}

static bool eq_ci(const char *a, const char *b)
{
    for (;; a++, b++) {
        char ca = lower_ascii(*a);
        char cb = lower_ascii(*b);
        if (ca != cb) {
            return false;
        }
        if (ca == '\0') {
            return true;
        }
    }
}

static kamak_status map_url(CURLUcode c)
{
    return c == CURLUE_OK              ? KAMAK_OK
           : c == CURLUE_OUT_OF_MEMORY ? KAMAK_ERR_NO_MEMORY
                                       : KAMAK_ERR_PROTOCOL;
}

/* A part of the URL; *out is NULL if it has none. */
static kamak_status url_part(CURLU *u, CURLUPart part, unsigned flags, char **out)
{
    *out = NULL;
    CURLUcode c = curl_url_get(u, part, out, flags);
    if (c == CURLUE_NO_USER || c == CURLUE_NO_PASSWORD || c == CURLUE_NO_PORT) {
        *out = NULL;
        return KAMAK_OK;
    }
    return map_url(c);
}

/* KAMAK_ERR_PROTOCOL unless both URLs have the part, equal, or neither has it. */
static kamak_status same_part(CURLU *a, CURLU *b, CURLUPart part, unsigned flags, bool nocase)
{
    char *pa = NULL;
    char *pb = NULL;
    kamak_status st = url_part(a, part, flags, &pa);
    st = st == KAMAK_OK ? url_part(b, part, flags, &pb) : st;
    if (st == KAMAK_OK && pa != NULL && pb != NULL) {
        st = (nocase ? eq_ci(pa, pb) : strcmp(pa, pb) == 0) ? KAMAK_OK : KAMAK_ERR_PROTOCOL;
    } else if (st == KAMAK_OK && pa != pb) {
        st = KAMAK_ERR_PROTOCOL;
    }
    curl_free(pa);
    curl_free(pb);
    return st;
}

/*
 * The POST URL of an `endpoint` event: @p ref resolved against the stream's
 * URL. KAMAK_ERR_PROTOCOL unless it has the same scheme, host, port and
 * credentials, so that a server cannot send the client's messages, or its
 * token, elsewhere.
 */
static kamak_status resolve_endpoint(hc *t, kamak_str ref, char **endpoint)
{
    *endpoint = NULL;
    if (ref.len == 0 || ref.len > HC_MAX_ENDPOINT) {
        return KAMAK_ERR_PROTOCOL;
    }
    for (size_t i = 0; i < ref.len; i++) {
        unsigned char ch = (unsigned char)ref.ptr[i];
        if (ch <= 0x20 || ch >= 0x7f) {
            return KAMAK_ERR_PROTOCOL; /* a URI reference is printable ASCII */
        }
    }
    char *in = kamak__malloc_str(t->alloc, ref.len);
    CURLU *base = curl_url();
    CURLU *u = curl_url();
    char *out = NULL;
    kamak_status st = in != NULL && base != NULL && u != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    if (st == KAMAK_OK) {
        memcpy(in, ref.ptr, ref.len);
        in[ref.len] = '\0';
        CURLUcode uc = curl_url_set(base, CURLUPART_URL, t->url, 0);
        uc = uc != CURLUE_OK ? uc : curl_url_set(u, CURLUPART_URL, t->url, 0);
        uc = uc != CURLUE_OK ? uc : curl_url_set(u, CURLUPART_URL, in, 0); /* against the base */
        st = map_url(uc);
    }
    static const struct {
        CURLUPart part;
        unsigned flags;
        bool nocase;
    } parts[] = {{CURLUPART_SCHEME, 0, true},
                 {CURLUPART_HOST, 0, true},
                 {CURLUPART_PORT, CURLU_DEFAULT_PORT, false},
                 {CURLUPART_USER, 0, false},
                 {CURLUPART_PASSWORD, 0, false}};
    for (size_t i = 0; st == KAMAK_OK && i < KAMAK__ARRAY_LEN(parts); i++) {
        st = same_part(base, u, parts[i].part, parts[i].flags, parts[i].nocase);
    }
    if (st == KAMAK_OK) {
        st = map_url(curl_url_set(u, CURLUPART_FRAGMENT, NULL, 0));
    }
    if (st == KAMAK_OK) {
        st = map_url(curl_url_get(u, CURLUPART_URL, &out, 0));
    }
    if (st == KAMAK_OK) {
        size_t size = strlen(out) + 1;
        *endpoint = kamak__malloc(t->alloc, size);
        if (*endpoint != NULL) {
            memcpy(*endpoint, out, size);
        } else {
            st = KAMAK_ERR_NO_MEMORY;
        }
    }
    curl_free(out);
    curl_url_cleanup(u);
    curl_url_cleanup(base);
    kamak__free(t->alloc, in);
    return st;
}

/* An event of the HTTP+SSE stream: first `endpoint`, then the server's messages. */
static kamak_status on_sse_event(hx *x, kamak_str event, kamak_str data)
{
    hc *t = x->t;
    if (t->endpoint == NULL) {
        if (!kamak_str_eq(event, KAMAK_STR("endpoint"))) {
            return KAMAK_ERR_PROTOCOL; /* not an HTTP+SSE server */
        }
        KAMAK__TRY(resolve_endpoint(t, data, &t->endpoint));
        t->sse = true; /* poll starts the held POSTs: no libcurl calls in a callback */
        return KAMAK_OK;
    }
    if (kamak_str_eq(event, KAMAK_STR("message")) && data.len != 0) {
        queue(t, 0, false, KAMAK_OK, 0, data); /* matched to its request by id */
        x->delivered = true;
    }
    return t->failed;
}

static kamak_status on_event(void *user, kamak_str event, kamak_str data, kamak_str id)
{
    (void)id; /* read from the parser when the stream ends: an event without data moves it too */
    hx *x = user;
    if (x->kind == HX_SSE) {
        return on_sse_event(x, event, data);
    }
    if (kamak_str_eq(event, KAMAK_STR("message")) && data.len != 0 &&
        (x->exchange != 0 || x->kind == HX_LISTEN)) {
        queue(x->t, x->exchange, false, KAMAK_OK, 0, data);
        x->delivered = true;
    }
    return x->t->failed;
}

static kamak_status on_data(void *user, const char *bytes, size_t len)
{
    hx *x = user;
    return kamak__buf_append(&x->buf, bytes, len); /* JSON or an error body */
}

static void finalize(hc *t, hx *x, kamak_status res, int http);

static void on_done(void *user, kamak_status st, int http)
{
    hx *x = user;
    const kamak__sse *p = kamak__http_transfer_sse(x->tr);
    x->moved =
        x->last_id_len != p->last_id_len || memcmp(x->last_id, p->last_id, p->last_id_len) != 0;
    memcpy(x->last_id, p->last_id, p->last_id_len);
    x->last_id_len = p->last_id_len;
    x->retry_ms = p->retry_ms;
    x->tr = NULL; /* the agent frees it after this returns */
    finalize(x->t, x, st, http);
}

/* ---- Exchanges ---------------------------------------------------------------- */

/* Frees fields that may carry credentials. */
static void fields_free(const kamak_allocator *alloc, hc_fields *f)
{
    for (size_t i = 0; i < f->n; i++) {
        kamak__wipe(f->v[i].mem, f->v[i].name_len + f->v[i].value_len);
        kamak__free(alloc, f->v[i].mem);
    }
    kamak__free(alloc, f->v);
    *f = (hc_fields){NULL, 0, 0};
}

/* Adds a copy of a field: a token name and a value without CR, LF or NUL. */
static kamak_status fields_add(const kamak_allocator *alloc, hc_fields *f, kamak_str name,
                               kamak_str value)
{
    if (name.len == 0 || name.ptr == NULL || (value.len != 0 && value.ptr == NULL)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < name.len; i++) {
        if (!kamak__http_tchar((unsigned char)name.ptr[i])) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    for (size_t i = 0; i < value.len; i++) {
        char c = value.ptr[i];
        if (c == '\r' || c == '\n' || c == '\0') {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    size_t n = 0;
    if (kamak__add_overflow(name.len, value.len, &n)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (f->n == f->cap) {
        size_t cap = f->cap != 0 ? f->cap * 2 : 8;
        hc_field *v = kamak__malloc_n(alloc, cap, sizeof *v);
        if (v == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        if (f->n != 0) {
            memcpy(v, f->v, f->n * sizeof *v);
        }
        kamak__free(alloc, f->v);
        f->v = v;
        f->cap = cap;
    }
    char *mem = kamak__malloc_str(alloc, n);
    if (mem == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(mem, name.ptr, name.len);
    if (value.len != 0) {
        memcpy(mem + name.len, value.ptr, value.len);
    }
    mem[n] = '\0';
    f->v[f->n++] = (hc_field){mem, name.len, value.len};
    return KAMAK_OK;
}

static void hx_free(hc *t, hx *x)
{
    kamak__http_transfer_abandon(x->tr); /* closes the connection: the server sees it */
    fields_free(t->alloc, &x->fields);
    kamak__free(t->alloc, x->body);
    kamak__buf_dispose(&x->buf);
    kamak__buf_dispose(&x->challenge);
    kamak__free(t->alloc, x);
}

static void unlink_hx(hc *t, hx *x)
{
    for (hx **pp = &t->xs; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == x) {
            *pp = x->next;
            return;
        }
    }
}

static hx *hx_new(hc *t, hx_kind kind, uint64_t exchange)
{
    hx *x = kamak__calloc(t->alloc, 1, sizeof *x);
    if (x == NULL) {
        return NULL;
    }
    x->t = t;
    x->kind = kind;
    x->exchange = exchange;
    x->retry_ms = -1;
    kamak__buf_init(&x->buf, t->alloc, t->max);
    kamak__buf_init(&x->challenge, t->alloc, HC_MAX_CHALLENGE);
    return x;
}

static kamak_status add_header(hc *t, hx *x, kamak_str name, kamak_str value)
{
    return fields_add(t->alloc, &x->fields, name, value);
}

static kamak_header field_view(const hc_field *f)
{
    return (kamak_header){{f->mem, f->name_len}, {f->mem + f->name_len, f->value_len}};
}

/* The option fields, then Mcp-Session-Id (unless @p fresh). */
static kamak_status add_common(hc *t, hx *x, bool fresh)
{
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; st == KAMAK_OK && i < t->extra.n; i++) {
        kamak_header h = field_view(&t->extra.v[i]);
        st = add_header(t, x, h.name, h.value);
    }
    if (st == KAMAK_OK && !fresh && t->session_id != NULL) {
        st = add_header(t, x, KAMAK_STR("Mcp-Session-Id"), kamak_str_from_cstr(t->session_id));
        x->sent_session = true;
    }
    return st;
}

/*
 * Starts the transfer, with the access token held, if any; @p total_ms bounds it
 * (0: no bound). Without @p on_finish its end goes to finalize() through x.
 */
static kamak_status start_transfer(hc *t, hx *x, uint32_t total_ms,
                                   void (*on_finish)(void *user, kamak_status st, int http),
                                   void *user)
{
    x->auth_gen = 0;
    const char *token =
        t->o.oauth != NULL ? kamak__oauth_token(t->o.oauth, t->url, &x->auth_gen) : NULL;
    size_t n = x->fields.n;
    kamak_header *h = kamak__malloc_n(t->alloc, n + 1, sizeof *h); /* room for Authorization */
    char *auth = NULL;
    size_t auth_len = 0;
    kamak_status st = h != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    if (st == KAMAK_OK && token != NULL) {
        size_t tl = strlen(token);
        auth =
            !kamak__add_overflow(tl, 7, &auth_len) ? kamak__malloc_str(t->alloc, auth_len) : NULL;
        if (auth != NULL) {
            memcpy(auth, "Bearer ", 7);
            memcpy(auth + 7, token, tl);
            auth[auth_len] = '\0';
            h[n++] = (kamak_header){KAMAK_STR("Authorization"), {auth, auth_len}};
        } else {
            st = KAMAK_ERR_NO_MEMORY;
        }
    }
    if (st == KAMAK_OK) {
        for (size_t i = 0; i < x->fields.n; i++) {
            h[i] = field_view(&x->fields.v[i]); /* before Authorization, if any */
        }
        /* HTTP+SSE: messages go to the endpoint of the stream. */
        bool to_endpoint = x->kind == HX_POST && x->body != NULL && t->endpoint != NULL;
        kamak_http_transfer_callbacks cb = KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
        cb.on_response = on_finish == NULL ? on_response : NULL;
        cb.on_data = on_finish == NULL ? on_data : NULL;
        cb.on_event = on_finish == NULL ? on_event : NULL;
        cb.on_done = on_finish != NULL ? on_finish : on_done;
        cb.user = on_finish != NULL ? user : x;
        kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
        o.method = x->method;
        o.url = to_endpoint ? t->endpoint : t->url;
        o.headers = h;
        o.header_count = n;
        o.body = (kamak_str){x->body, x->body_len}; /* x outlives the transfer */
        o.sse = true;                               /* if the response is an event stream */
        o.max_event_bytes = t->max;
        o.max_body_bytes = t->max;
        o.connect_timeout_ms = t->o.connect_timeout_ms;
        o.total_timeout_ms = total_ms;
        o.callbacks = &cb;
        st = kamak_http_transfer_start(t->agent, &o, &x->tr);
    }
    if (auth != NULL) {
        kamak__wipe(auth, auth_len);
        kamak__free(t->alloc, auth);
    }
    kamak__free(t->alloc, h);
    if (st == KAMAK_OK) {
        /* A resumed stream without ids or `retry` keeps the position it resumed from, and the
           time the server asked for before. */
        kamak__sse *p = kamak__http_transfer_sse(x->tr);
        memcpy(p->last_id, x->last_id, x->last_id_len);
        p->last_id_len = x->last_id_len;
        p->retry_ms = x->retry_ms;
    }
    return st;
}

/*
 * Starts the transfer: x is on t->xs either way; on failure it is freed. A
 * request has the engine's timeout; what nobody waits for needs one here.
 */
static kamak_status hx_start(hc *t, hx *x)
{
    x->start_at = 0;
    x->started = kamak__os_mono_ms();
    bool reply = x->kind == HX_POST && x->exchange == 0;
    kamak_status st = start_transfer(t, x, reply ? HC_REPLY_TIMEOUT_MS : 0, NULL, NULL);
    if (st != KAMAK_OK) {
        unlink_hx(t, x);
        hx_free(t, x);
    }
    return st;
}

/* Counts a failure of the session's stream; returns how long to wait before the next try. */
static uint64_t listen_backoff(hc *t)
{
    unsigned n = t->listen_fails < 5 ? t->listen_fails : 5;
    uint64_t backoff = (uint64_t)HC_DEFAULT_RETRY_MS << n;
    t->listen_fails += t->listen_fails < UINT_MAX;
    return backoff < HC_MAX_LISTEN_BACKOFF_MS ? backoff : HC_MAX_LISTEN_BACKOFF_MS;
}

static uint64_t time_after(uint64_t ms)
{
    uint64_t at = kamak__os_mono_ms() + ms;
    return at != 0 ? at : 1; /* 0: not set */
}

/* Makes the request's Last-Event-ID that of x->last_id: none if that is empty. */
static kamak_status sync_last_id(hc *t, hx *x)
{
    static const char name[] = "Last-Event-ID";
    for (size_t i = 0; i < x->fields.n; i++) {
        kamak_header h = field_view(&x->fields.v[i]);
        if (kamak_str_eq(h.name, kamak_str_from_cstr(name))) {
            kamak__free(t->alloc, x->fields.v[i].mem);
            x->fields.v[i] = x->fields.v[--x->fields.n];
            break;
        }
    }
    x->sent_last_id = x->last_id_len != 0;
    return x->last_id_len == 0 ? KAMAK_OK
                               : add_header(t, x, kamak_str_from_cstr(name),
                                            (kamak_str){x->last_id, x->last_id_len});
}

/* Starts the session's stream, or tries again later: nobody else would. */
static void listen_start(hc *t, hx *x)
{
    x->start_at = 0;
    x->started = kamak__os_mono_ms();
    if (sync_last_id(t, x) != KAMAK_OK || start_transfer(t, x, 0, NULL, NULL) != KAMAK_OK) {
        x->start_at = time_after(listen_backoff(t));
    }
}

/*
 * A GET stream: the session's (exchange 0, HX_LISTEN) or the resumption of an
 * exchange's response stream after its event @p last_id. Starts after @p delay_ms.
 * @p retry_ms: the reconnection time the server asked for, or -1.
 */
static kamak_status open_get(hc *t, hx_kind kind, uint64_t exchange, kamak_str last_id,
                             int64_t retry_ms, uint64_t delay_ms, unsigned resumes)
{
    hx *x = hx_new(t, kind, exchange);
    if (x == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    x->resumes = resumes;
    x->retry_ms = retry_ms;
    if (last_id.len != 0 && last_id.len < sizeof x->last_id) {
        memcpy(x->last_id, last_id.ptr, last_id.len);
        x->last_id_len = last_id.len;
    }
    kamak_status st = add_header(t, x, KAMAK_STR("Accept"), KAMAK_STR("text/event-stream"));
    if (st == KAMAK_OK && t->version != NULL) {
        st = add_header(t, x, KAMAK_STR("MCP-Protocol-Version"), kamak_str_from_cstr(t->version));
    }
    if (st == KAMAK_OK) {
        st = sync_last_id(t, x);
    }
    if (st == KAMAK_OK) {
        st = add_common(t, x, false);
    }
    if (st != KAMAK_OK) {
        hx_free(t, x);
        return st;
    }
    x->next = t->xs;
    t->xs = x;
    if (delay_ms != 0) {
        x->start_at = time_after(delay_ms);
        return KAMAK_OK;
    }
    if (kind == HX_LISTEN) {
        listen_start(t, x);
        return KAMAK_OK;
    }
    return hx_start(t, x);
}

static hx *find_kind(hc *t, hx_kind kind)
{
    for (hx *x = t->xs; x != NULL; x = x->next) {
        if (x->kind == kind) {
            return x;
        }
    }
    return NULL;
}

static hx *find_listen(hc *t)
{
    return find_kind(t, HX_LISTEN);
}

static uint64_t retry_of(const hx *x)
{
    return x->retry_ms >= 0 ? (uint64_t)x->retry_ms : HC_DEFAULT_RETRY_MS;
}

/*
 * *yes: the body is a JSON-RPC response with a request id (not null): an answer, not a
 * transport error. KAMAK_ERR_NO_MEMORY if that cannot be told.
 */
static kamak_status answers_request(kamak_str body, bool *yes)
{
    *yes = false;
    kamak_json_doc *doc = NULL;
    kamak_status st = body.len != 0 ? kamak_json_parse(body.ptr, body.len, NULL, NULL, &doc, NULL)
                                    : KAMAK_ERR_PARSE;
    if (st != KAMAK_OK) {
        return st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_OK;
    }
    const kamak_json *root = kamak_json_doc_root(doc);
    kamak_json_type id = kamak_json_type_of(kamak_json_obj_get(root, KAMAK_STR("id")));
    *yes = (id == KAMAK_JSON_STRING || id == KAMAK_JSON_NUMBER) &&
           (kamak_json_obj_get(root, KAMAK_STR("result")) != NULL ||
            kamak_json_obj_get(root, KAMAK_STR("error")) != NULL);
    kamak_json_doc_free(doc);
    return KAMAK_OK;
}

/* Forgets the finished transfer of an exchange that is kept to be started again. */
static void reset_transfer(hx *x)
{
    kamak__buf_clear(&x->buf);
    x->head_done = false;
    x->sse = false;
    x->json = false;
    x->delivered = false;
    x->last_id_len = 0;
}

/* An exchange the server refused: kept, without its transfer, until poll authorizes. */
static void park(hx *x, int http)
{
    size_t position = x->kind == HX_RESUME ? x->last_id_len : 0; /* it resumes from there */
    reset_transfer(x);
    x->last_id_len = position;
    x->auth_http = http;
    x->await_auth = true;
}

/* ---- HTTP+SSE ----------------------------------------------------------------- */

/* A refusal of the initialize POST that may come from an HTTP+SSE server. */
static bool fallback_status(int http)
{
    return http >= 400 && http < 500 && http != 401 && http != 403 && http != 407 && http != 429;
}

/* Opens a new HTTP+SSE stream; the POSTs held until it names its endpoint wait for it. */
static kamak_status open_sse(hc *t)
{
    kamak__free(t->alloc, t->endpoint);
    t->endpoint = NULL;
    t->sse_gen++;
    return open_get(t, HX_SSE, 0, (kamak_str){NULL, 0}, -1, 0, 0);
}

/* The exchange waits for its answer on the current stream. */
static void await_answer(hc *t, uint64_t exchange)
{
    if (t->awaiting_len == t->awaiting_cap) {
        size_t keep = 0; /* drop the answered ones first */
        for (size_t i = 0; i < t->awaiting_len; i++) {
            if (kamak_client_exchange_pending(t->client, t->awaiting[i])) {
                t->awaiting[keep++] = t->awaiting[i];
            }
        }
        t->awaiting_len = keep;
    }
    if (t->awaiting_len == t->awaiting_cap) {
        size_t cap = t->awaiting_cap != 0 ? t->awaiting_cap * 2 : 8;
        uint64_t *a = cap <= SIZE_MAX / sizeof *a ? kamak__malloc(t->alloc, cap * sizeof *a) : NULL;
        if (a == NULL) {
            queue(t, exchange, true, KAMAK_ERR_NO_MEMORY, 0, (kamak_str){NULL, 0});
            return;
        }
        if (t->awaiting_len != 0) {
            memcpy(a, t->awaiting, t->awaiting_len * sizeof *a);
        }
        kamak__free(t->alloc, t->awaiting);
        t->awaiting = a;
        t->awaiting_cap = cap;
    }
    t->awaiting[t->awaiting_len++] = exchange;
}

/*
 * The HTTP+SSE stream is gone (or replaced): the exchanges awaiting an answer
 * on it, and the POSTs held for its endpoint, end with @p st and @p http. A
 * POST that waits for authorization was not processed: it ends like one of an
 * expired session, so that the engine sends it again in a new one.
 */
static void sse_lost(hc *t, kamak_status st, int http)
{
    kamak__free(t->alloc, t->endpoint);
    t->endpoint = NULL;
    for (size_t i = 0; i < t->awaiting_len; i++) {
        queue(t, t->awaiting[i], true, KAMAK_ERR_IO, 0, (kamak_str){NULL, 0});
    }
    t->awaiting_len = 0;
    hx **pp = &t->xs;
    while (*pp != NULL) {
        hx *x = *pp;
        bool refused = x->await_auth && x->sse_gen != 0;
        if (x->kind == HX_SSE || x->await_endpoint || refused) {
            *pp = x->next;
            if (x->await_endpoint && x->exchange != 0) {
                queue(t, x->exchange, true, st, http, (kamak_str){NULL, 0});
            } else if (refused && x->exchange != 0) {
                queue(t, x->exchange, true, KAMAK_ERR_IO, 404, (kamak_str){NULL, 0});
            }
            hx_free(t, x);
        } else {
            pp = &x->next;
        }
    }
}

/* Starts the POSTs held for the endpoint, once the stream has named it. */
static void start_held(hc *t)
{
    if (t->endpoint == NULL) {
        return;
    }
    if (!t->sse_reported && t->client != NULL) {
        t->sse_reported = true;
        kamak__client_deprecated(t->client, KAMAK_DEPRECATION_HTTP_SSE,
                                 "the server uses the HTTP+SSE transport of 2024-11-05: "
                                 "it should move to Streamable HTTP");
    }
    for (hx *x = t->xs; x != NULL;) {
        if (!x->await_endpoint) {
            x = x->next;
            continue;
        }
        x->await_endpoint = false;
        x->sse_gen = t->sse_gen;
        uint64_t exchange = x->exchange;
        kamak_status st = hx_start(t, x); /* on failure x is freed */
        if (st != KAMAK_OK && exchange != 0) {
            queue(t, exchange, true, st, 0, (kamak_str){NULL, 0});
        }
        x = t->xs; /* the list may have changed */
    }
}

/* The request carried the id of the current session, not of an earlier one. */
static bool sent_current_session(const hc *t, const hx *x)
{
    static const char name[] = "Mcp-Session-Id";
    for (size_t i = x->fields.n; x->sent_session && t->session_id != NULL && i-- > 0;) {
        kamak_header h = field_view(&x->fields.v[i]);
        if (kamak_str_eq(h.name, kamak_str_from_cstr(name))) {
            return kamak_str_eq(h.value, kamak_str_from_cstr(t->session_id));
        }
    }
    return false;
}

/* A failure of the connection, not of the response read so far. */
static bool transport_failure(kamak_status st)
{
    return st == KAMAK_ERR_IO || st == KAMAK_ERR_TIMEOUT || st == KAMAK_ERR_UNSUPPORTED;
}

/*
 * The transfer finished with @p res (on_done): queue its message (JSON body)
 * and its end.
 */
static void finalize(hc *t, hx *x, kamak_status res, int http)
{
    /* Why the response could not be read (too large, malformed, no memory); KAMAK_OK
       when it was read whole or the connection failed. */
    kamak_status err = res == KAMAK_OK || transport_failure(res) ? KAMAK_OK : res;
    kamak_status st = KAMAK_OK;
    /* 401, or 403 with a Bearer challenge: authorize and send it again. The session's stream
       is tried again anyway, with the token held then. */
    if (res == KAMAK_OK && x->kind != HX_LISTEN && t->o.oauth != NULL &&
        x->auth_attempts < HC_MAX_AUTH && (http == 401 || (http == 403 && x->challenge.len != 0))) {
        park(x, http);
        return;
    }
    bool answers = false; /* only matters for a refusal */
    if (x->json && http >= 400 && res == KAMAK_OK &&
        answers_request((kamak_str){x->buf.data, x->buf.len}, &answers) != KAMAK_OK) {
        /* Not taken for an expired session or a missing authorization, which it may not be. */
        res = err = KAMAK_ERR_NO_MEMORY;
        http = 0;
    }
    if (x->kind == HX_SSE) {
        /* The stream ended. Before naming an endpoint: no HTTP+SSE server, and the
           initialize POST fails with the status that refused it. */
        bool refused_get = http == 401 || http == 403;
        kamak_status why = err == KAMAK_ERR_NO_MEMORY ? KAMAK_ERR_NO_MEMORY
                           : refused_get              ? KAMAK_ERR_UNAUTHORIZED
                                                      : KAMAK_ERR_IO;
        sse_lost(t, why, t->sse || refused_get ? http : t->fallback_http); /* frees x */
        return;
    }
    if (x->sse_gen != 0 && res == KAMAK_OK && http >= 200 && http < 300) {
        /* Accepted by the HTTP+SSE endpoint: the answer comes on the stream, if it still runs. */
        if (x->exchange != 0 && x->sse_gen == t->sse_gen && t->endpoint != NULL) {
            await_answer(t, x->exchange);
        } else if (x->exchange != 0) {
            queue(t, x->exchange, true, KAMAK_ERR_IO, 0, (kamak_str){NULL, 0});
        }
        unlink_hx(t, x);
        hx_free(t, x);
        return;
    }
    if (res == KAMAK_OK && x->kind == HX_POST && x->initialize && !t->sse &&
        fallback_status(http) && !answers && find_kind(t, HX_SSE) == NULL) {
        /* Perhaps an HTTP+SSE server: hold the initialize until a GET names its endpoint. */
        t->fallback_http = http;
        if (open_sse(t) == KAMAK_OK) {
            reset_transfer(x);
            x->await_endpoint = true;
            return;
        }
    }
    bool refused = (http == 401 || http == 403) && !answers;
    /* 404 for the session: expired, unless the body answers this request (a JSON-RPC error).
       Only a request ends the session here, and only the session it was sent in: after a
       404 to a notification, a response or the GET stream, the next request gets one too,
       and the engine starts a new session for it. */
    bool expired = http == 404 && x->sent_session && !answers;
    if (expired && x->exchange != 0 && sent_current_session(t, x)) {
        kamak__free(t->alloc, t->session_id);
        t->session_id = NULL;
    }
    bool ok_stream = x->sse && x->head_done && http >= 200 && http < 300;
    if (res != KAMAK_OK) {
        st = res;
    } else if (refused) {
        st = KAMAK_ERR_UNAUTHORIZED; /* the body is no JSON-RPC message */
    } else if (!expired && x->json && x->buf.len != 0 && x->exchange != 0) {
        if (queue(t, x->exchange, false, KAMAK_OK, 0, (kamak_str){x->buf.data, x->buf.len}) ==
            NULL) {
            st = KAMAK_ERR_NO_MEMORY; /* not a server that did not answer */
        }
    } else if (expired || (!x->sse && http != 202)) {
        /* Expired: the engine starts a new session and sends the request again.
           Otherwise neither JSON-RPC nor a stream: e.g. a proxy error page. */
        st = KAMAK_ERR_IO;
    }
    if (x->kind == HX_LISTEN) {
        /* The session's stream: reconnect once it ends. The server does not offer one
           (405), or the session or endpoint is gone (404): stop; a new session opens it
           again. Any other failure: try again, waiting longer each time. */
        bool gone = res == KAMAK_OK && (http == 404 || http == 405);
        if (res == KAMAK_OK && http == 405) {
            t->listen_off = true;
        }
        uint64_t delay = retry_of(x);
        uint64_t least = HC_MIN_RECONNECT_MS;
        if (ok_stream && err == KAMAK_OK &&
            (x->delivered || kamak__os_mono_ms() - x->started >= HC_STEADY_MS)) {
            t->listen_fails = 0;
        } else {
            least = listen_backoff(t); /* also for a stream that ended at once, and empty */
        }
        delay = delay > least ? delay : least;
        bool again = !gone && t->version != NULL;
        size_t position = x->last_id_len;
        if (res == KAMAK_OK && x->sent_last_id && http >= 400 && http < 500 && http != 429) {
            position = 0; /* the server cannot resume from there: open a new stream */
        }
        unlink_hx(t, x);
        if (!again || find_listen(t) != NULL) {
            hx_free(t, x);
            return;
        }
        /* The same exchange again, so that this cannot run out of memory. */
        reset_transfer(x);
        x->last_id_len = position;
        x->start_at = time_after(delay);
        x->next = t->xs;
        t->xs = x;
        return;
    }
    if (x->exchange != 0) {
        /* A legacy response stream that broke after an event id may be resumed. */
        bool resumable = t->version != NULL && ok_stream && x->last_id_len != 0 &&
                         err == KAMAK_OK && st != KAMAK_ERR_NO_MEMORY &&
                         x->resumes < HC_MAX_RESUMES;
        hc_event *e =
            queue(t, x->exchange, true, st, http,
                  resumable ? (kamak_str){x->last_id, x->last_id_len} : (kamak_str){NULL, 0});
        if (e != NULL && resumable) {
            e->resume = true;
            e->retry_ms = (int64_t)retry_of(x);
            e->resumes = x->resumes + 1;
            if (x->moved || x->delivered) {
                /* It goes on, perhaps by having the client poll: however often, but not fast. */
                e->resumes = 0;
                e->retry_ms = e->retry_ms > HC_MIN_RECONNECT_MS ? e->retry_ms : HC_MIN_RECONNECT_MS;
            }
        }
    }
    unlink_hx(t, x);
    hx_free(t, x);
}

/* ---- Transport --------------------------------------------------------------- */

static void h_attach(void *ctx, kamak_client *client)
{
    ((hc *)ctx)->client = client;
}

/* The POSTs of notifications and responses in progress. */
static size_t replies(const hc *t)
{
    size_t n = 0;
    for (const hx *x = t->xs; x != NULL; x = x->next) {
        n += x->kind == HX_POST && x->exchange == 0;
    }
    return n;
}

static kamak_status h_send(void *ctx, const kamak_client_message *msg)
{
    hc *t = ctx;
    if (msg->exchange == 0 && replies(t) >= HC_MAX_REPLIES) {
        return KAMAK_ERR_LIMIT_EXCEEDED; /* a server that asks, but does not take the answers */
    }
    hx *x = hx_new(t, HX_POST, msg->exchange);
    if (x == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    x->initialize = kamak_str_eq(msg->method, KAMAK_STR("initialize"));
    kamak_status st = KAMAK_OK;
    x->body = kamak__malloc_str(t->alloc, msg->body.len);
    if (x->body == NULL) {
        st = KAMAK_ERR_NO_MEMORY;
    } else {
        if (msg->body.len != 0) {
            memcpy(x->body, msg->body.ptr, msg->body.len);
        }
        x->body_len = msg->body.len;
    }
    if (st == KAMAK_OK) {
        st = add_header(t, x, KAMAK_STR("Content-Type"), KAMAK_STR("application/json"));
    }
    if (st == KAMAK_OK) {
        st =
            add_header(t, x, KAMAK_STR("Accept"), KAMAK_STR("application/json, text/event-stream"));
    }
    if (st == KAMAK_OK) {
        st = add_common(t, x, x->initialize);
    }
    for (size_t i = 0; st == KAMAK_OK && i < msg->header_count; i++) {
        st = add_header(t, x, msg->headers[i].name, msg->headers[i].value);
    }
    if (st != KAMAK_OK) {
        hx_free(t, x);
        return st;
    }
    x->next = t->xs;
    t->xs = x;
    if (t->sse) {
        if (x->initialize) {
            sse_lost(t, KAMAK_ERR_IO, 0); /* a new session needs a new stream */
            st = open_sse(t);
            if (st != KAMAK_OK) {
                unlink_hx(t, x);
                hx_free(t, x);
                return st;
            }
        }
        if (t->endpoint == NULL && find_kind(t, HX_SSE) == NULL) {
            /* The session ended with its stream: report it like an expired session, so
               that the engine initializes a new one. */
            unlink_hx(t, x);
            hx_free(t, x);
            if (msg->exchange == 0) {
                return KAMAK_ERR_IO;
            }
            return queue(t, msg->exchange, true, KAMAK_ERR_IO, 404, (kamak_str){NULL, 0}) != NULL
                       ? KAMAK_OK
                       : KAMAK_ERR_NO_MEMORY;
        }
        if (t->endpoint == NULL) {
            x->await_endpoint = true; /* poll starts it once the stream names its endpoint */
            return KAMAK_OK;
        }
        x->sse_gen = t->sse_gen;
    }
    return hx_start(t, x);
}

/* Drops what was queued for the exchange. */
static void drop_events(hc *t, uint64_t exchange)
{
    hc_event **pp = &t->head;
    t->tail = NULL;
    while (*pp != NULL) {
        hc_event *e = *pp;
        if (e->exchange == exchange) {
            *pp = e->next;
            kamak__free(t->alloc, e->data);
            kamak__free(t->alloc, e);
        } else {
            t->tail = e;
            pp = &e->next;
        }
    }
}

/* Closes every transfer of the exchange (its POST, a resumption). */
static void close_exchange(hc *t, uint64_t exchange)
{
    hx **pp = &t->xs;
    while (*pp != NULL) {
        hx *x = *pp;
        if (x->exchange == exchange) {
            *pp = x->next;
            hx_free(t, x); /* closes the connection: the server sees the cancellation */
        } else {
            pp = &x->next;
        }
    }
}

/*
 * The exchange has its response: a resumed stream has served its purpose. The
 * POST's stream may end by itself, which keeps the connection for the next
 * request, but not stay open.
 */
static void close_answered(hc *t, uint64_t exchange)
{
    hx **pp = &t->xs;
    while (*pp != NULL) {
        hx *x = *pp;
        if (x->exchange == exchange && x->kind == HX_RESUME) {
            *pp = x->next;
            hx_free(t, x);
            continue;
        }
        if (x->exchange == exchange && x->close_at == 0) {
            x->close_at = time_after(HC_ANSWERED_MS);
        }
        pp = &x->next;
    }
}

static void h_cancel(void *ctx, uint64_t exchange)
{
    hc *t = ctx;
    if (exchange == 0) {
        return;
    }
    close_exchange(t, exchange);
    drop_events(t, exchange);
}

static void h_session(void *ctx, kamak_str version)
{
    hc *t = ctx;
    kamak__free(t->alloc, t->version);
    t->version = NULL;
    t->listen_fails = 0;
    hx *listen = find_listen(t);
    if (listen != NULL) {
        unlink_hx(t, listen);
        hx_free(t, listen);
    }
    if (version.len == 0) {
        if (t->sse) {
            sse_lost(t, KAMAK_ERR_IO, 0);
        }
        return; /* the session ended (expired) */
    }
    t->version = kamak__malloc_str(t->alloc, version.len);
    if (t->version == NULL) {
        t->failed = KAMAK_ERR_NO_MEMORY;
        return;
    }
    memcpy(t->version, version.ptr, version.len);
    t->version[version.len] = '\0';
    if (!t->listen_off && !t->sse) { /* HTTP+SSE: the stream already carries everything */
        (void)open_get(t, HX_LISTEN, 0, (kamak_str){NULL, 0}, -1, 0, 0); /* best effort */
    }
}

/* When something is to be done about x (monotonic ms); 0: nothing. */
static uint64_t due_at(const hx *x)
{
    return x->start_at != 0 ? x->start_at : x->close_at;
}

/*
 * Starts the GETs that are due and closes the answered streams that did not
 * end; returns the milliseconds until the next one (-1: none).
 */
static int start_due(hc *t)
{
    uint64_t now = kamak__os_mono_ms();
    int next = -1;
    for (bool again = true; again;) {
        again = false;
        for (hx *x = t->xs; x != NULL; x = x->next) {
            uint64_t at = due_at(x);
            if (at == 0) {
                continue;
            }
            if (at <= now) {
                uint64_t exchange = x->exchange; /* hx_start frees x on failure */
                if (x->start_at == 0) {
                    unlink_hx(t, x);
                    hx_free(t, x);
                } else if (x->kind == HX_LISTEN) {
                    listen_start(t, x);
                } else {
                    kamak_status st = hx_start(t, x);
                    if (st != KAMAK_OK && exchange != 0) {
                        queue(t, exchange, true, st, 0, (kamak_str){NULL, 0});
                    }
                }
                again = true; /* the list may have changed */
                break;
            }
            uint64_t d = at - now;
            int di = d > INT_MAX ? INT_MAX : (int)d;
            next = next < 0 || di < next ? di : next;
        }
    }
    return next;
}

/* A POST waits for the HTTP+SSE stream to name its endpoint. */
static bool held(const hc *t)
{
    for (const hx *x = t->xs; x != NULL; x = x->next) {
        if (x->await_endpoint) {
            return true;
        }
    }
    return false;
}

/*
 * Authorizes for each refused request, then starts it again (or ends its
 * exchange). The application's callbacks run meanwhile and may cancel any
 * request, so x is not on the list then: it is freed here if it was its own.
 */
static void run_auth(hc *t)
{
    hx *x = t->xs;
    while (x != NULL) {
        if (!x->await_auth) {
            x = x->next;
            continue;
        }
        x->await_auth = false;
        unsigned attempt = x->auth_attempts++;
        uint64_t exchange = x->exchange;
        int http = x->auth_http;
        bool stream = x->kind == HX_SSE;
        uint64_t sse_gen = t->sse_gen;
        unlink_hx(t, x);
        kamak_status st = kamak__oauth_challenge(t->o.oauth, t->url, http,
                                                 (kamak_str){x->challenge.data, x->challenge.len},
                                                 x->auth_gen, attempt, &x->auth_asked);
        kamak__buf_clear(&x->challenge);
        if (stream ? sse_gen != t->sse_gen || !held(t)
                   : exchange != 0 && !kamak_client_exchange_pending(t->client, exchange)) {
            hx_free(t, x); /* cancelled, or a stream replaced or that nobody waits for */
            x = t->xs;
            continue;
        }
        if (st == KAMAK_OK && x->sse_gen != 0 &&
            (t->endpoint == NULL || x->sse_gen != t->sse_gen)) {
            /* The HTTP+SSE stream it was sent for is gone: as in sse_lost(). */
            hx_free(t, x);
            if (exchange != 0) {
                queue(t, exchange, true, KAMAK_ERR_IO, 404, (kamak_str){NULL, 0});
            }
            x = t->xs;
            continue;
        }
        if (st == KAMAK_OK) {
            x->next = t->xs;
            t->xs = x;
            st = hx_start(t, x); /* on failure x is freed */
        } else {
            hx_free(t, x);
        }
        kamak_status why = st == KAMAK_ERR_NO_MEMORY ? st : KAMAK_ERR_UNAUTHORIZED;
        if (st != KAMAK_OK && stream) {
            sse_lost(t, why, http); /* ends the POSTs held for it */
        } else if (st != KAMAK_OK && exchange != 0) {
            queue(t, exchange, true, why, http, (kamak_str){NULL, 0});
        }
        x = t->xs; /* the list may have changed */
    }
}

/* A transfer is running. */
static bool transferring(const hc *t)
{
    for (const hx *x = t->xs; x != NULL; x = x->next) {
        if (x->tr != NULL) {
            return true;
        }
    }
    return false;
}

/* Runs what is due: delayed GETs, the agent's transfers, authorizations, held POSTs. */
static void drive(hc *t, int wait_ms)
{
    if (wait_ms != 0 && !transferring(t)) {
        kamak__http_agent_wait(t->agent, wait_ms); /* until the next delayed GET */
        wait_ms = 0;
    }
    (void)start_due(t);
    kamak_status st = kamak_http_agent_poll(t->agent, wait_ms);
    if (st != KAMAK_OK && t->failed == KAMAK_OK) {
        t->failed = st; /* of libcurl as a whole: a transfer's own goes to its on_done */
    }
    run_auth(t);
    start_held(t);
}

static kamak_status h_poll(void *ctx, int timeout_ms)
{
    hc *t = ctx;
    drive(t, 0);
    if (t->head == NULL && t->failed == KAMAK_OK && timeout_ms != 0 && t->xs != NULL) {
        int wait = timeout_ms < 0 ? INT_MAX : timeout_ms;
        int timer = start_due(t);
        if (timer >= 0 && timer < wait) {
            wait = timer;
        }
        if (wait != INT_MAX || transferring(t)) {
            drive(t, wait);
        }
    }
    kamak_status st = t->failed;
    t->failed = KAMAK_OK;
    /* Deliver one event at a time: a callback may cancel exchanges and edit the queue. */
    while (t->head != NULL) {
        hc_event *e = t->head;
        t->head = e->next;
        if (t->head == NULL) {
            t->tail = NULL;
        }
        if (e->end && e->resume && kamak_client_exchange_pending(t->client, e->exchange)) {
            /* Resume after the server's retry delay (at least 1 ms: never at once). */
            kamak_status r =
                open_get(t, HX_RESUME, e->exchange, (kamak_str){e->data, e->len}, e->retry_ms,
                         e->retry_ms > 0 ? (uint64_t)e->retry_ms : 1, e->resumes);
            if (r != KAMAK_OK) {
                kamak_client_exchange_end(t->client, e->exchange, r, e->http_status);
            }
        } else if (e->end) {
            kamak_client_exchange_end(t->client, e->exchange, e->status, e->http_status);
        } else {
            kamak_status d =
                kamak_client_deliver(t->client, e->exchange, (kamak_str){e->data, e->len});
            st = st != KAMAK_OK ? st : d;
            if (e->exchange != 0 && !kamak_client_exchange_pending(t->client, e->exchange)) {
                close_answered(t, e->exchange);
            }
        }
        kamak__free(t->alloc, e->data);
        kamak__free(t->alloc, e);
    }
    return st;
}

/* Milliseconds until the min of a and b, where -1 is no limit. */
static int min_wait(int a, int b)
{
    return a < 0 ? b : b < 0 ? a : a < b ? a : b;
}

static kamak_status h_fds(void *ctx, kamak_poll_fd *fds, size_t cap, size_t *count, int *timeout_ms)
{
    hc *t = ctx;
    *count = 0;
    *timeout_ms = -1;
    /* Work poll does before waiting: queued events, authorizations, held POSTs. */
    bool now = t->head != NULL || t->failed != KAMAK_OK;
    uint64_t at = kamak__os_mono_ms();
    int timer = -1;
    for (hx *x = t->xs; x != NULL && !now; x = x->next) {
        now = x->await_auth || (x->await_endpoint && t->endpoint != NULL);
        uint64_t due = due_at(x);
        if (due != 0) {
            uint64_t d = due > at ? due - at : 0;
            timer = min_wait(timer, d > INT_MAX ? INT_MAX : (int)d);
        }
    }
    if (now) {
        *timeout_ms = 0;
        return KAMAK_OK;
    }
    size_t n = 0;
    int agent_ms = -1;
    kamak_status st = kamak_http_agent_poll_fds(t->agent, fds, cap, &n, &agent_ms);
    if (st != KAMAK_OK && st != KAMAK_ERR_BUFFER_TOO_SMALL) {
        return st;
    }
    *count = n; /* more than cap: the engine reports it */
    *timeout_ms = min_wait(timer, agent_ms);
    return KAMAK_OK;
}

static void on_deleted(void *user, kamak_status st, int http)
{
    (void)st;
    (void)http;
    *(bool *)user = true;
}

/* Ends the legacy session: a DELETE, waited for briefly. */
static void end_session(hc *t)
{
    hx *x = hx_new(t, HX_POST, 0);
    if (x == NULL) {
        return;
    }
    x->method = "DELETE";
    kamak_status st = KAMAK_OK;
    if (t->version != NULL) {
        st = add_header(t, x, KAMAK_STR("MCP-Protocol-Version"), kamak_str_from_cstr(t->version));
    }
    if (st == KAMAK_OK) {
        st = add_common(t, x, false);
    }
    bool done = false;
    if (st == KAMAK_OK &&
        start_transfer(t, x, HC_DELETE_TIMEOUT_MS, on_deleted, &done) == KAMAK_OK) {
        kamak_http_transfer *tr = x->tr; /* reports to on_deleted, not through x */
        x->tr = NULL;
        /* The server may refuse (405): nothing to do. The timeout bounds the wait. */
        while (!done && kamak_http_agent_poll(t->agent, 100) == KAMAK_OK) {
        }
        if (!done) {
            kamak__http_transfer_abandon(tr); /* still the agent's until it is done */
        }
    }
    hx_free(t, x);
}

static void h_destroy(void *ctx)
{
    hc *t = ctx;
    while (t->xs != NULL) {
        hx *x = t->xs;
        t->xs = x->next;
        hx_free(t, x);
    }
    if (t->session_id != NULL && t->agent != NULL) {
        end_session(t);
    }
    while (t->head != NULL) {
        hc_event *e = t->head;
        t->head = e->next;
        kamak__free(t->alloc, e->data);
        kamak__free(t->alloc, e);
    }
    kamak_http_agent_destroy(t->agent);
    fields_free(t->alloc, &t->extra);
    kamak__free(t->alloc, t->session_id);
    kamak__free(t->alloc, t->version);
    kamak__free(t->alloc, t->endpoint);
    kamak__free(t->alloc, t->awaiting);
    kamak__free(t->alloc, t->url);
    kamak__free(t->alloc, t);
}

kamak_status kamak__http_client_transport_create(const kamak_http_client_options *options,
                                                 const kamak_allocator *alloc,
                                                 kamak_client_transport *out)
{
    if (!KAMAK__OUT_VALID(out)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!KAMAK__OPTS_VALID(options, kamak_http_client_options)) {
        return KAMAK__OPTS_ERROR(options, kamak_http_client_options);
    }
    /* Only the struct_size bytes the caller has are read; later fields keep their defaults. */
    kamak_http_client_options o = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    if (o.url == NULL || (o.header_count != 0 && o.headers == NULL)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    size_t ul = strlen(o.url);
    bool http = starts_with_ci(o.url, ul, "http://") || starts_with_ci(o.url, ul, "https://");
    if (!http) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (o.oauth != NULL && !kamak__oauth_url_secure(o.url)) {
        return KAMAK_ERR_INVALID_ARGUMENT; /* a bearer token never goes over cleartext */
    }
    hc *t = kamak__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->alloc = alloc;
    t->o = o;
    t->o.headers = NULL;
    t->o.header_count = 0;
    t->o.ca_file = NULL; /* the agent's copy */
    t->max = t->o.max_message_bytes != 0 ? t->o.max_message_bytes : (size_t)16 << 20;
    t->url = kamak__malloc(alloc, ul + 1);
    kamak_status st = t->url != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    if (st == KAMAK_OK) {
        memcpy(t->url, o.url, ul + 1);
    }
    for (size_t i = 0; st == KAMAK_OK && i < o.header_count; i++) {
        st = fields_add(alloc, &t->extra, o.headers[i].name, o.headers[i].value);
    }
    if (st == KAMAK_OK) {
        kamak_http_agent_options ao = KAMAK_HTTP_AGENT_OPTIONS_INIT;
        ao.ca_file = o.ca_file;
        ao.configure = o.configure;
        ao.user = o.user;
        st = kamak_http_agent_create(&ao, alloc, &t->agent);
    }
    if (st != KAMAK_OK) {
        h_destroy(t);
        return st;
    }
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = h_attach;
    tr.send = h_send;
    tr.cancel = h_cancel;
    tr.poll = h_poll;
    tr.fds = h_fds;
    tr.destroy = h_destroy;
    tr.session = h_session;
    tr.ctx = t;
    tr.flags = KAMAK_CLIENT_TRANSPORT_HTTP;
    kamak__out_copy(out, &tr, sizeof tr);
    return KAMAK_OK;
}

kamak_status kamak_http_client_transport_create(const kamak_http_client_options *options,
                                                kamak_client_transport *out)
{
    return kamak__http_client_transport_create(options, kamak_allocator_default(), out);
}

#endif /* KAMAK_HAS_HTTP_CLIENT */
