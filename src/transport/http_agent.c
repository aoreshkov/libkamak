/* SPDX-License-Identifier: Apache-2.0 */
/*
 * HTTP agent (kamak/http_agent.h) on libcurl's multi interface.
 *
 * libcurl calls back only from curl_multi_perform(), which runs only inside
 * kamak_http_agent_poll(); the response goes from there through the parser of
 * http_response.c to the request's callbacks. libcurl refuses calls into the
 * multi handle from its callbacks, so a request started from one is added, and
 * a request cancelled from one is removed, once curl_multi_perform() returns.
 * on_done always runs outside libcurl. Requests are freed only at the end of a
 * poll or by destroy, so a request stays valid through every callback.
 */
#include "kamak/http_agent.h"

#if !KAMAK_HAS_HTTP_CLIENT

kamak_status kamak_http_agent_create(const kamak_http_agent_options *options,
                                     const kamak_allocator *alloc, kamak_http_agent **out)
{
    (void)options;
    (void)alloc;
    if (out != NULL) {
        *out = NULL;
    }
    return KAMAK_ERR_UNSUPPORTED;
}

kamak_status kamak_http_transfer_start(kamak_http_agent *agent,
                                       const kamak_http_transfer_options *options,
                                       kamak_http_transfer **out)
{
    (void)agent;
    (void)options;
    if (out != NULL) {
        *out = NULL;
    }
    return KAMAK_ERR_UNSUPPORTED;
}

void kamak_http_transfer_cancel(kamak_http_transfer *request)
{
    (void)request;
}

kamak_status kamak_http_agent_poll_fds(kamak_http_agent *agent, kamak_poll_fd *fds, size_t cap,
                                       size_t *count, int *timeout_ms)
{
    (void)agent;
    (void)fds;
    (void)cap;
    (void)count;
    (void)timeout_ms;
    return KAMAK_ERR_UNSUPPORTED;
}

kamak_status kamak_http_agent_poll(kamak_http_agent *agent, int timeout_ms)
{
    (void)agent;
    (void)timeout_ms;
    return KAMAK_ERR_UNSUPPORTED;
}

void kamak_http_agent_destroy(kamak_http_agent *agent)
{
    (void)agent;
}

#else

#  include <curl/curl.h>
#  include <limits.h>
#  include <string.h>

#  include "crypto.h"
#  include "http_agent_internal.h"
#  include "http_response.h"
#  include "internal.h"
#  include "oauth_internal.h"
#  include "platform.h"
#  include "xheader.h"

#  define HA_DEFAULT_CONNECT_MS 10000u
#  define HA_MAX_METHOD 64

struct kamak_http_transfer {
    kamak_http_agent *agent;
    CURL *easy;
    struct curl_slist *headers; /* may carry credentials: wiped on free */
    char *body;                 /* the copy of the body (copy_body) */
    kamak__http_resp resp;
    uint32_t idle_ms;   /* 0: no idle timeout */
    uint64_t active_at; /* monotonic ms of the start, or of the last byte sent or received */
    curl_off_t sent;    /* body bytes sent, as libcurl last reported them */
    bool added;         /* on the multi handle */
    bool cancelled;     /* only on_done(KAMAK_ERR_CANCELLED) is left to report */
    bool done;          /* on_done was called: freed at the end of the poll */
    kamak_status err;   /* why a callback aborted the transfer */
    struct kamak_http_transfer *next;
};

struct kamak_http_agent {
    const kamak_allocator *alloc;
    CURLM *multi;
    char *ca_file; /* copy of the option; NULL: libcurl's default */
    void (*configure)(void *user, void *curl_easy);
    void *user;
    kamak_http_transfer *reqs;
    bool in_curl;      /* inside curl_multi_perform(): no calls into libcurl */
    bool in_poll;      /* inside kamak_http_agent_poll() */
    bool doomed;       /* destroyed from a callback: done when the poll returns */
    bool destroying;   /* inside destroy: no new requests */
    unsigned progress; /* bumped by every callback: poll does not wait after one */
};

/* ---- Requests --------------------------------------------------------------------- */

static void free_wiped(struct curl_slist *list)
{
    for (struct curl_slist *l = list; l != NULL; l = l->next) {
        kamak__wipe(l->data, strlen(l->data));
    }
    curl_slist_free_all(list);
}

static kamak_status add_raw(struct curl_slist **list, const char *line)
{
    struct curl_slist *l = curl_slist_append(*list, line); /* copies */
    if (l == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    *list = l;
    return KAMAK_OK;
}

static bool is_token(kamak_str s)
{
    if (s.len == 0) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        if (!kamak__http_tchar((unsigned char)s.ptr[i])) {
            return false;
        }
    }
    return true;
}

/* "Name: value"; a field with an empty value as "Name;", which libcurl sends as "Name:". */
static kamak_status add_field(const kamak_allocator *alloc, struct curl_slist **list,
                              kamak_header h)
{
    if (!is_token(h.name) || (h.value.len != 0 && h.value.ptr == NULL)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < h.value.len; i++) {
        char c = h.value.ptr[i];
        if (c == '\r' || c == '\n' || c == '\0') {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    size_t n = 0;
    if (kamak__add_overflow(h.name.len, h.value.len, &n) || kamak__add_overflow(n, 2, &n)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    char *line = kamak__malloc_str(alloc, n);
    if (line == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(line, h.name.ptr, h.name.len);
    if (h.value.len != 0) {
        memcpy(line + h.name.len, ": ", 2);
        memcpy(line + h.name.len + 2, h.value.ptr, h.value.len);
        n = h.name.len + 2 + h.value.len;
    } else {
        line[h.name.len] = ';';
        n = h.name.len + 1;
    }
    line[n] = '\0';
    kamak_status st = add_raw(list, line);
    kamak__wipe(line, n);
    kamak__free(alloc, line);
    return st;
}

static bool eq_ci(kamak_str a, const char *lit)
{
    size_t n = strlen(lit);
    if (a.len != n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = a.ptr[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != lit[i]) {
            return false;
        }
    }
    return true;
}

static bool has_field(const kamak_http_transfer_options *o, const char *lower_name)
{
    for (size_t i = 0; i < o->header_count; i++) {
        if (eq_ci(o->headers[i].name, lower_name)) {
            return true;
        }
    }
    return false;
}

static bool http_url(const char *url)
{
    static const char *const schemes[] = {"http://", "https://"};
    for (size_t s = 0; s < 2; s++) {
        size_t n = strlen(schemes[s]);
        if (strlen(url) > n && eq_ci((kamak_str){url, n}, schemes[s])) {
            return true;
        }
    }
    return false;
}

static kamak_status map_multi(CURLMcode c)
{
    return c == CURLM_OK ? KAMAK_OK : c == CURLM_OUT_OF_MEMORY ? KAMAK_ERR_NO_MEMORY : KAMAK_ERR_IO;
}

/* Takes r off the multi handle, which closes an unfinished connection. */
static void remove_easy(kamak_http_agent *a, kamak_http_transfer *r)
{
    kamak__sigpipe sp;
    kamak__os_sigpipe_block(&sp); /* closing TLS writes */
    curl_multi_remove_handle(a->multi, r->easy);
    kamak__os_sigpipe_restore(&sp);
    r->added = false;
}

static void free_request(kamak_http_agent *a, kamak_http_transfer *r)
{
    if (r->easy != NULL) {
        if (r->added) {
            remove_easy(a, r);
        }
        curl_easy_cleanup(r->easy); /* its connections are the multi handle's */
    }
    free_wiped(r->headers);
    kamak__free(a->alloc, r->body);
    kamak__http_resp_dispose(&r->resp);
    kamak__free(a->alloc, r);
}

/* Reports the end of the request (once), outside libcurl. */
static void finish(kamak_http_agent *a, kamak_http_transfer *r, kamak_status st)
{
    if (r->done) {
        return;
    }
    r->done = true;
    r->resp.stopped = true;
    if (r->added) {
        remove_easy(a, r);
    }
    a->progress++;
    if (r->resp.cb.on_done != NULL) {
        r->resp.cb.on_done(r->resp.cb.user, st, kamak__http_resp_status(&r->resp));
    }
}

/* ---- libcurl callbacks -------------------------------------------------------------- */

static size_t on_header(char *data, size_t size, size_t n, void *user)
{
    kamak_http_transfer *r = user;
    size_t len = size * n;
    r->agent->progress++;
    r->active_at = kamak__os_mono_ms();
    if (r->cancelled) {
        return 0; /* aborts the transfer */
    }
    kamak_status st = kamak__http_resp_header(&r->resp, data, len);
    if (st != KAMAK_OK || r->cancelled) {
        r->err = st;
        return 0;
    }
    return len;
}

static size_t on_write(char *data, size_t size, size_t n, void *user)
{
    kamak_http_transfer *r = user;
    size_t len = size * n;
    r->agent->progress++;
    r->active_at = kamak__os_mono_ms();
    if (r->cancelled) {
        return 0;
    }
    kamak_status st = kamak__http_resp_body(&r->resp, data, len);
    if (st != KAMAK_OK || r->cancelled) {
        r->err = st;
        return 0;
    }
    return len;
}

/* Counts body bytes sent as activity for the idle timeout. */
static int on_progress(void *user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal,
                       curl_off_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    kamak_http_transfer *r = user;
    if (ulnow != r->sent) {
        r->sent = ulnow;
        r->active_at = kamak__os_mono_ms();
    }
    return r->cancelled ? 1 : 0;
}

/* ---- Starting ------------------------------------------------------------------------- */

static long clamp_ms(uint32_t ms)
{
    return ms > INT32_MAX ? (long)INT32_MAX : (long)ms; /* long is 32 bits on Windows */
}

static kamak_status setup(kamak_http_agent *a, kamak_http_transfer *r,
                          const kamak_http_transfer_options *o, const char *method, bool has_body)
{
    CURL *e = r->easy;
    CURLcode c = CURLE_OK;
#  define SET(opt, val)                                                                            \
      do {                                                                                         \
          if (c == CURLE_OK) {                                                                     \
              c = curl_easy_setopt(e, opt, val);                                                   \
          }                                                                                        \
      } while (0)
    SET(CURLOPT_URL, o->url);
    SET(CURLOPT_NOSIGNAL, 1L);
    if (has_body) {
        const char *body = r->body != NULL ? r->body : o->body.ptr != NULL ? o->body.ptr : "";
        SET(CURLOPT_POST, 1L);
        SET(CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)o->body.len);
        SET(CURLOPT_POSTFIELDS, body);
        if (strcmp(method, "POST") != 0) {
            SET(CURLOPT_CUSTOMREQUEST, method);
        }
    } else if (strcmp(method, "HEAD") == 0) {
        SET(CURLOPT_NOBODY, 1L);
    } else if (strcmp(method, "GET") == 0) {
        SET(CURLOPT_HTTPGET, 1L);
    } else {
        SET(CURLOPT_CUSTOMREQUEST, method);
    }
    SET(CURLOPT_HTTPHEADER, r->headers);
    SET(CURLOPT_HEADERFUNCTION, on_header);
    SET(CURLOPT_HEADERDATA, r);
    SET(CURLOPT_WRITEFUNCTION, on_write);
    SET(CURLOPT_WRITEDATA, r);
    SET(CURLOPT_FOLLOWLOCATION, 0L);
    SET(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L); /* a proxy's CONNECT reply is no response */
    SET(CURLOPT_TCP_KEEPALIVE, 1L);
    SET(CURLOPT_CONNECTTIMEOUT_MS,
        clamp_ms(o->connect_timeout_ms != 0 ? o->connect_timeout_ms : HA_DEFAULT_CONNECT_MS));
    if (o->total_timeout_ms != 0) {
        SET(CURLOPT_TIMEOUT_MS, clamp_ms(o->total_timeout_ms));
    }
    SET(CURLOPT_USERAGENT, "libkamak/" KAMAK_VERSION_STRING);
#  if LIBCURL_VERSION_NUM >= 0x075500 /* 7.85.0 */
    const char *schemes = "http,https";
    if (c == CURLE_OK &&
        curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, schemes) == CURLE_UNSUPPORTED_PROTOCOL) {
        schemes = "http"; /* this libcurl was built without TLS */
    }
    SET(CURLOPT_PROTOCOLS_STR, schemes);
    SET(CURLOPT_REDIR_PROTOCOLS_STR, schemes);
#  else
    SET(CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    SET(CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#  endif
    if (a->ca_file != NULL) {
        SET(CURLOPT_CAINFO, a->ca_file);
    }
    if (kamak__oauth_url_cleartext_loopback(o->url)) {
        /* Cleartext is fine because it stays on this machine, so the
           environment's proxy is not used. The configure hook can still set one. */
        SET(CURLOPT_PROXY, "");
    }
    if (r->idle_ms != 0) {
        SET(CURLOPT_XFERINFOFUNCTION, on_progress);
        SET(CURLOPT_XFERINFODATA, r);
        SET(CURLOPT_NOPROGRESS, 0L);
    }
#  undef SET
    if (c != CURLE_OK) {
        return c == CURLE_OUT_OF_MEMORY ? KAMAK_ERR_NO_MEMORY : KAMAK_ERR_UNSUPPORTED;
    }
    if (a->configure != NULL) {
        a->configure(a->user, e);
    }
    return KAMAK_OK;
}

static kamak_status build_headers(kamak_http_agent *a, kamak_http_transfer *r,
                                  const kamak_http_transfer_options *o, bool has_body)
{
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; st == KAMAK_OK && i < o->header_count; i++) {
        st = add_field(a->alloc, &r->headers, o->headers[i]);
    }
    /* "Name:" removes a field libcurl would add: no form Content-Type, no 100-continue. */
    if (st == KAMAK_OK && has_body && !has_field(o, "content-type")) {
        st = add_raw(&r->headers, "Content-Type:");
    }
    if (st == KAMAK_OK && !has_field(o, "expect")) {
        st = add_raw(&r->headers, "Expect:");
    }
    if (st == KAMAK_OK && o->sse && !has_field(o, "accept")) {
        st = add_raw(&r->headers, "Accept: text/event-stream");
    }
    return st;
}

static bool valid_method(const char *m)
{
    size_t n = strlen(m);
    return n <= HA_MAX_METHOD && is_token((kamak_str){m, n});
}

kamak_status kamak_http_transfer_start(kamak_http_agent *a,
                                       const kamak_http_transfer_options *options,
                                       kamak_http_transfer **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (a == NULL || options == NULL || a->destroying || a->doomed) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!KAMAK__OPTS_VALID(options, kamak_http_transfer_options)) {
        return KAMAK__OPTS_ERROR(options, kamak_http_transfer_options);
    }
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    if (o.url == NULL || o.callbacks == NULL || (o.header_count != 0 && o.headers == NULL) ||
        (o.body.len != 0 && o.body.ptr == NULL) || !http_url(o.url)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!KAMAK__OPTS_VALID(o.callbacks, kamak_http_transfer_callbacks)) {
        return KAMAK__OPTS_ERROR(o.callbacks, kamak_http_transfer_callbacks);
    }
    bool has_body = o.body.ptr != NULL;
    const char *method = o.method != NULL ? o.method : has_body ? "POST" : "GET";
    if (!valid_method(method)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_http_transfer *r = kamak__calloc(a->alloc, 1, sizeof *r);
    if (r == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    r->agent = a;
    r->idle_ms = o.idle_timeout_ms;
    kamak__http_resp_init(&r->resp, a->alloc, o.callbacks, o.sse, o.max_event_bytes,
                          o.max_body_bytes);
    kamak_status st = build_headers(a, r, &o, has_body);
    if (st == KAMAK_OK && has_body && o.copy_body && o.body.len != 0) {
        r->body = kamak__malloc(a->alloc, o.body.len);
        if (r->body != NULL) {
            memcpy(r->body, o.body.ptr, o.body.len);
        } else {
            st = KAMAK_ERR_NO_MEMORY;
        }
    }
    if (st == KAMAK_OK) {
        r->easy = curl_easy_init();
        st = r->easy != NULL ? setup(a, r, &o, method, has_body) : KAMAK_ERR_NO_MEMORY;
    }
    if (st == KAMAK_OK && !a->in_curl) { /* inside libcurl: added once it returns */
        st = map_multi(curl_multi_add_handle(a->multi, r->easy));
        if (st == KAMAK_OK) {
            r->added = true;
            r->active_at = kamak__os_mono_ms();
        }
    }
    if (st != KAMAK_OK) {
        free_request(a, r);
        return st;
    }
    r->next = a->reqs;
    a->reqs = r;
    if (out != NULL) {
        *out = r;
    }
    return KAMAK_OK;
}

void kamak_http_transfer_cancel(kamak_http_transfer *r)
{
    if (r == NULL || r->done || r->cancelled) {
        return;
    }
    r->cancelled = true;
    r->resp.stopped = true;
    kamak_http_agent *a = r->agent;
    if (r->added && !a->in_curl) {
        remove_easy(a, r);
    }
}

kamak__sse *kamak__http_transfer_sse(kamak_http_transfer *r)
{
    return &r->resp.parser;
}

void kamak__http_transfer_abandon(kamak_http_transfer *r)
{
    if (r == NULL || r->done) {
        return;
    }
    r->resp.cb = (kamak_http_transfer_callbacks)KAMAK_HTTP_TRANSFER_CALLBACKS_INIT; /* no on_done */
    kamak_http_transfer_cancel(r);
}

void kamak__http_agent_wait(kamak_http_agent *a, int timeout_ms)
{
    (void)curl_multi_poll(a->multi, NULL, 0, timeout_ms, NULL);
}

/* ---- Polling -------------------------------------------------------------------------- */

static kamak_status map_curl(CURLcode c)
{
    switch (c) {
    case CURLE_OK:
        return KAMAK_OK;
    case CURLE_OPERATION_TIMEDOUT:
        return KAMAK_ERR_TIMEOUT;
    case CURLE_UNSUPPORTED_PROTOCOL:
        return KAMAK_ERR_UNSUPPORTED;
    case CURLE_OUT_OF_MEMORY:
        return KAMAK_ERR_NO_MEMORY;
    default:
        return KAMAK_ERR_IO;
    }
}

/* Transfers that libcurl finished. */
static void reap(kamak_http_agent *a)
{
    CURLMsg *m;
    int left = 0;
    while ((m = curl_multi_info_read(a->multi, &left)) != NULL) {
        if (m->msg != CURLMSG_DONE) {
            continue;
        }
        kamak_http_transfer *r = a->reqs;
        while (r != NULL && (r->done || r->easy != m->easy_handle)) {
            r = r->next;
        }
        if (r == NULL) {
            continue;
        }
        kamak_status st = r->cancelled                 ? KAMAK_ERR_CANCELLED
                          : r->err != KAMAK_OK         ? r->err
                          : m->data.result != CURLE_OK ? map_curl(m->data.result)
                          : r->resp.head_done          ? KAMAK_OK
                                                       : KAMAK_ERR_IO;
        finish(a, r, st);
    }
}

/*
 * Adds the requests started from callbacks, ends cancelled ones and, with
 * @p idle, idle ones: only right after libcurl has looked at the sockets, or a
 * caller that polls late would lose a transfer whose bytes are waiting there.
 */
static void tend(kamak_http_agent *a, bool idle)
{
    uint64_t now = kamak__os_mono_ms();
    for (kamak_http_transfer *r = a->reqs; r != NULL; r = r->next) {
        if (r->done) {
            continue;
        }
        if (r->cancelled) {
            finish(a, r, KAMAK_ERR_CANCELLED);
        } else if (!r->added) {
            kamak_status st = map_multi(curl_multi_add_handle(a->multi, r->easy));
            if (st == KAMAK_OK) {
                r->added = true;
                r->active_at = now;
            } else {
                finish(a, r, st);
            }
        } else if (idle && r->idle_ms != 0 && now >= r->active_at &&
                   now - r->active_at >= r->idle_ms) {
            finish(a, r, KAMAK_ERR_TIMEOUT);
        }
    }
}

static kamak_status step(kamak_http_agent *a)
{
    tend(a, false);
    int running = 0;
    a->in_curl = true;
    kamak__sigpipe sp;
    kamak__os_sigpipe_block(&sp);
    CURLMcode mc = curl_multi_perform(a->multi, &running);
    kamak__os_sigpipe_restore(&sp);
    a->in_curl = false;
    reap(a);
    tend(a, true);
    return map_multi(mc);
}

/* Milliseconds until the first idle timeout (-1: none). */
static int idle_wait(const kamak_http_agent *a)
{
    uint64_t now = kamak__os_mono_ms();
    int wait = -1;
    for (const kamak_http_transfer *r = a->reqs; r != NULL; r = r->next) {
        if (r->done || r->idle_ms == 0) {
            continue;
        }
        uint64_t due = r->active_at + r->idle_ms;
        uint64_t d = due > now ? due - now : 0;
        int di = d > INT_MAX ? INT_MAX : (int)d;
        wait = wait < 0 || di < wait ? di : wait;
    }
    return wait;
}

static bool running(const kamak_http_agent *a)
{
    for (const kamak_http_transfer *r = a->reqs; r != NULL; r = r->next) {
        if (!r->done) {
            return true;
        }
    }
    return false;
}

static void free_done(kamak_http_agent *a)
{
    kamak_http_transfer **pp = &a->reqs;
    while (*pp != NULL) {
        kamak_http_transfer *r = *pp;
        if (r->done) {
            *pp = r->next;
            free_request(a, r);
        } else {
            pp = &r->next;
        }
    }
}

static void destroy_now(kamak_http_agent *a);

kamak_status kamak_http_agent_poll(kamak_http_agent *a, int timeout_ms)
{
    if (a == NULL || a->in_poll || a->destroying) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    a->in_poll = true;
    unsigned before = a->progress;
    kamak_status st = step(a);
    if (st == KAMAK_OK && a->progress == before && timeout_ms != 0 && !a->doomed && running(a)) {
        int wait = timeout_ms < 0 ? INT_MAX : timeout_ms;
        int idle = idle_wait(a);
        if (idle >= 0 && idle < wait) {
            wait = idle;
        }
        st = map_multi(curl_multi_poll(a->multi, NULL, 0, wait, NULL));
        if (st == KAMAK_OK) {
            st = step(a);
        }
    }
    a->in_poll = false;
    free_done(a);
    if (a->doomed) {
        destroy_now(a);
    }
    return st;
}

static int min_wait(int a, int b)
{
    return a < 0 ? b : b < 0 ? a : a < b ? a : b;
}

static void put_fd(kamak_poll_fd *fds, size_t cap, size_t *n, curl_socket_t s, unsigned events)
{
    if (*n < cap) {
        fds[*n] = (kamak_poll_fd){(intptr_t)s, events};
    }
    (*n)++;
}

kamak_status kamak_http_agent_poll_fds(kamak_http_agent *a, kamak_poll_fd *fds, size_t cap,
                                       size_t *count, int *timeout_ms)
{
    if (a == NULL || count == NULL || timeout_ms == NULL || (fds == NULL && cap != 0) ||
        a->in_poll || a->destroying) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *count = 0;
    *timeout_ms = -1;
    size_t active = 0;
    for (const kamak_http_transfer *r = a->reqs; r != NULL; r = r->next) {
        if (r->done) {
            continue;
        }
        active++;
        if (r->cancelled || !r->added) {
            *timeout_ms = 0; /* poll has work to do at once */
            return KAMAK_OK;
        }
    }
    if (active == 0) {
        return KAMAK_OK;
    }
    long ct = -1;
    if (curl_multi_timeout(a->multi, &ct) != CURLM_OK) {
        ct = 0;
    }
    int timer = min_wait(idle_wait(a), ct > INT_MAX ? INT_MAX : (int)ct);
    size_t n = 0;
    /* curl_multi_waitfds() came with 8.8.0, but until 8.11.0 it refused to only count. */
#  if LIBCURL_VERSION_NUM >= 0x080b00 && !defined(KAMAK__CURL_NO_WAITFDS)
    unsigned int need = 0;
    if (curl_multi_waitfds(a->multi, NULL, 0, &need) != CURLM_OK) {
        return KAMAK_ERR_IO;
    }
    if (need != 0) {
        struct curl_waitfd *w = kamak__calloc(a->alloc, need, sizeof *w);
        if (w == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        unsigned int got = 0;
        CURLMcode rc = curl_multi_waitfds(a->multi, w, need, &got);
        for (unsigned int i = 0; rc == CURLM_OK && i < got; i++) {
            unsigned ev = ((w[i].events & CURL_WAIT_POLLIN) != 0 ? KAMAK_POLL_IN : 0u) |
                          ((w[i].events & CURL_WAIT_POLLOUT) != 0 ? KAMAK_POLL_OUT : 0u);
            put_fd(fds, cap, &n, w[i].fd, ev != 0 ? ev : KAMAK_POLL_IN);
        }
        kamak__free(a->alloc, w);
        if (rc != CURLM_OK) {
            timer = 0; /* the sockets changed meanwhile: poll, then ask again */
        }
    }
#  else
    fd_set r;
    fd_set w;
    fd_set e;
    FD_ZERO(&r);
    FD_ZERO(&w);
    FD_ZERO(&e);
    int maxfd = -1;
    if (curl_multi_fdset(a->multi, &r, &w, &e, &maxfd) != CURLM_OK) {
        return KAMAK_ERR_IO;
    }
#    if defined(_WIN32)
    (void)maxfd;
    for (u_int i = 0; i < r.fd_count; i++) {
        put_fd(fds, cap, &n, r.fd_array[i],
               FD_ISSET(r.fd_array[i], &w) ? KAMAK_POLL_IN | KAMAK_POLL_OUT : KAMAK_POLL_IN);
    }
    for (u_int i = 0; i < w.fd_count; i++) {
        if (!FD_ISSET(w.fd_array[i], &r)) {
            put_fd(fds, cap, &n, w.fd_array[i], KAMAK_POLL_OUT);
        }
    }
#    else
    for (int fd = 0; fd <= maxfd; fd++) {
        unsigned ev =
            (FD_ISSET(fd, &r) ? KAMAK_POLL_IN : 0u) | (FD_ISSET(fd, &w) ? KAMAK_POLL_OUT : 0u);
        if (ev != 0) {
            put_fd(fds, cap, &n, fd, ev);
        }
    }
#    endif
    if (n < active) {
        /* Transfers without a socket yet, or with one that does not fit in an fd_set, which
           libcurl leaves out without saying so (or that share one): poll again soon. */
        timer = min_wait(timer, 100);
    }
#  endif
    *count = n;
    *timeout_ms = timer;
    return n > cap ? KAMAK_ERR_BUFFER_TOO_SMALL : KAMAK_OK;
}

/* ---- The agent ------------------------------------------------------------------------ */

kamak_status kamak_http_agent_create(const kamak_http_agent_options *options,
                                     const kamak_allocator *alloc, kamak_http_agent **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    kamak_http_agent_options o = KAMAK_HTTP_AGENT_OPTIONS_INIT;
    if (options != NULL) {
        if (!KAMAK__OPTS_VALID(options, kamak_http_agent_options)) {
            return KAMAK__OPTS_ERROR(options, kamak_http_agent_options);
        }
        memcpy(&o, options, options->struct_size);
    }
    alloc = kamak__alloc_or_default(alloc);
    kamak_http_agent *a = kamak__calloc(alloc, 1, sizeof *a);
    if (a == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    a->alloc = alloc;
    a->configure = o.configure;
    a->user = o.user;
    kamak_status st = KAMAK_OK;
    if (o.ca_file != NULL) {
        size_t n = strlen(o.ca_file);
        a->ca_file = kamak__malloc_str(alloc, n);
        if (a->ca_file != NULL) {
            memcpy(a->ca_file, o.ca_file, n + 1);
        } else {
            st = KAMAK_ERR_NO_MEMORY;
        }
    }
    if (st == KAMAK_OK) {
        a->multi = curl_multi_init();
        st = a->multi != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    }
    if (st != KAMAK_OK) {
        kamak__free(alloc, a->ca_file);
        kamak__free(alloc, a);
        return st;
    }
    *out = a;
    return KAMAK_OK;
}

static void destroy_now(kamak_http_agent *a)
{
    a->destroying = true;
    for (kamak_http_transfer *r = a->reqs; r != NULL; r = r->next) {
        if (!r->done) {
            r->cancelled = true;
            finish(a, r, KAMAK_ERR_CANCELLED); /* may cancel others; cannot start any */
        }
    }
    while (a->reqs != NULL) {
        kamak_http_transfer *r = a->reqs;
        a->reqs = r->next;
        free_request(a, r);
    }
    kamak__sigpipe sp;
    kamak__os_sigpipe_block(&sp);
    curl_multi_cleanup(a->multi);
    kamak__os_sigpipe_restore(&sp);
    kamak__free(a->alloc, a->ca_file);
    kamak__free(a->alloc, a);
}

void kamak_http_agent_destroy(kamak_http_agent *a)
{
    if (a == NULL || a->destroying) {
        return;
    }
    if (a->in_poll) {
        a->doomed = true; /* when the poll returns */
        return;
    }
    destroy_now(a);
}

#endif /* KAMAK_HAS_HTTP_CLIENT */
