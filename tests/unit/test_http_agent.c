/* SPDX-License-Identifier: Apache-2.0 */
/*
 * HTTP agent (kamak/http_agent.h): its response parser without I/O, then the
 * agent against a scripted HTTP/1.1 server on loopback.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE /* SO_NOSIGPIPE */
#endif

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#endif

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http_response.h"
#include "kamak/http_agent.h"
#include "sys.h"
#include "test_alloc.h"
#include "utest.h"

/* ---- The response parser ----------------------------------------------------------- */

typedef struct got {
    int responses;
    int status;
    char headers[1024]; /* "name=value\n" for each field */
    char log[2048];     /* "E:event|data|id\n" and "D:bytes\n" */
    kamak_status fail;  /* returned by every callback */
    int stop_after;     /* events: set stopped after this many (0: never) */
    int events;
    kamak__http_resp *r;
} got;

static void append(char *dst, size_t cap, const char *src, size_t n)
{
    size_t have = strlen(dst);
    if (have + n + 1 > cap) {
        n = cap - 1 - have;
    }
    memcpy(dst + have, src, n);
    dst[have + n] = '\0';
}

static void appends(char *dst, size_t cap, const char *src)
{
    append(dst, cap, src, strlen(src));
}

static kamak_status g_on_response(void *user, int status, const kamak_header *h, size_t n)
{
    got *g = user;
    g->responses++;
    g->status = status;
    g->headers[0] = '\0';
    for (size_t i = 0; i < n; i++) {
        append(g->headers, sizeof g->headers, h[i].name.ptr, h[i].name.len);
        appends(g->headers, sizeof g->headers, "=");
        append(g->headers, sizeof g->headers, h[i].value.ptr, h[i].value.len);
        appends(g->headers, sizeof g->headers, "\n");
    }
    return g->fail;
}

static kamak_status g_on_data(void *user, const char *bytes, size_t len)
{
    got *g = user;
    appends(g->log, sizeof g->log, "D:");
    append(g->log, sizeof g->log, bytes, len);
    appends(g->log, sizeof g->log, "\n");
    return g->fail;
}

static kamak_status g_on_event(void *user, kamak_str event, kamak_str data, kamak_str id)
{
    got *g = user;
    appends(g->log, sizeof g->log, "E:");
    append(g->log, sizeof g->log, event.ptr, event.len);
    appends(g->log, sizeof g->log, "|");
    append(g->log, sizeof g->log, data.ptr, data.len);
    appends(g->log, sizeof g->log, "|");
    append(g->log, sizeof g->log, id.ptr, id.len);
    appends(g->log, sizeof g->log, "\n");
    if (++g->events == g->stop_after) {
        g->r->stopped = true;
    }
    return g->fail;
}

static void resp_init(kamak__http_resp *r, got *g, bool sse, size_t max_event, size_t max_body)
{
    memset(g, 0, sizeof *g);
    g->r = r;
    kamak_http_transfer_callbacks cb = KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
    cb.on_response = g_on_response;
    cb.on_data = g_on_data;
    cb.on_event = g_on_event;
    cb.user = g;
    kamak__http_resp_init(r, NULL, &cb, sse, max_event, max_body);
}

static kamak_status feed_head(kamak__http_resp *r, const char *const *lines)
{
    for (; *lines != NULL; lines++) {
        kamak_status st = kamak__http_resp_header(r, *lines, strlen(*lines));
        if (st != KAMAK_OK) {
            return st;
        }
    }
    return KAMAK_OK;
}

UTEST(http_response, headers_are_trimmed_folded_and_reported_once)
{
    kamak__http_resp r;
    got g;
    resp_init(&r, &g, false, 0, 0);
    static const char *const head[] = {"HTTP/1.1 100 Continue\r\n",
                                       "\r\n",
                                       "HTTP/1.1 200 OK\r\n",
                                       "X-A:  one \t\r\n",
                                       "x-b:two\r\n",
                                       " \t more\r\n",
                                       "X-Empty:\r\n",
                                       "no colon here\r\n",
                                       "Bad Name: skipped\r\n",
                                       "X-Cr: a\rb\r\n",
                                       " \t c\rd\r\n",
                                       "\r\n",
                                       NULL};
    ASSERT_EQ(KAMAK_OK, feed_head(&r, head));
    EXPECT_EQ(1, g.responses);
    EXPECT_EQ(200, g.status);
    EXPECT_STREQ("X-A=one\nx-b=two more\nX-Empty=\n", g.headers);
    EXPECT_EQ(200, kamak__http_resp_status(&r));
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_body(&r, "abc", 3));
    /* Trailers after the body are ignored. */
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "X-Trailer: t\r\n", 14));
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "\r\n", 2));
    EXPECT_EQ(1, g.responses);
    EXPECT_STREQ("D:abc\n", g.log);
    kamak__http_resp_dispose(&r);
}

UTEST(http_response, the_content_type_decides_events_or_data)
{
    static const struct {
        const char *type;
        bool events;
    } cases[] = {
        {"Content-Type: text/event-stream\r\n", true},
        {"content-type: TEXT/Event-Stream; charset=utf-8\r\n", true},
        {"Content-Type: text/event-stream \r\n", true},
        {"Content-Type: text/event-streams\r\n", false},
        {"Content-Type: application/json\r\n", false},
        {"X-None: 1\r\n", false},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        kamak__http_resp r;
        got g;
        resp_init(&r, &g, true, 0, 0);
        const char *const head[] = {"HTTP/2 200 \r\n", cases[i].type, "\r\n", NULL};
        ASSERT_EQ(KAMAK_OK, feed_head(&r, head));
        static const char body[] = "id: 7\ndata: x\n\n";
        ASSERT_EQ(KAMAK_OK, kamak__http_resp_body(&r, body, sizeof body - 1));
        EXPECT_STREQ(cases[i].events ? "E:message|x|7\n" : "D:id: 7\ndata: x\n\n\n", g.log);
        kamak__http_resp_dispose(&r);
    }
    /* Without sse, an event stream is data too. */
    kamak__http_resp r;
    got g;
    resp_init(&r, &g, false, 0, 0);
    static const char *const head[] = {"HTTP/1.1 200 OK", "Content-Type: text/event-stream", "",
                                       NULL};
    ASSERT_EQ(KAMAK_OK, feed_head(&r, head));
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_body(&r, "data: x\n\n", 9));
    EXPECT_STREQ("D:data: x\n\n\n", g.log);
    kamak__http_resp_dispose(&r);
}

UTEST(http_response, a_new_status_line_starts_a_new_response)
{
    kamak__http_resp r;
    got g;
    resp_init(&r, &g, true, 0, 0);
    static const char *const first[] = {"HTTP/1.1 302 Found\r\n", "Location: /next\r\n", "\r\n",
                                        NULL};
    ASSERT_EQ(KAMAK_OK, feed_head(&r, first));
    EXPECT_EQ(302, g.status);
    EXPECT_STREQ("Location=/next\n", g.headers);
    static const char *const second[] = {"HTTP/1.1 200 OK\r\n",
                                         "Content-Type: text/event-stream\r\n", "\r\n", NULL};
    ASSERT_EQ(KAMAK_OK, feed_head(&r, second));
    EXPECT_EQ(2, g.responses);
    EXPECT_EQ(200, kamak__http_resp_status(&r));
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_body(&r, "data: y\n\n", 9));
    EXPECT_STREQ("E:message|y|\n", g.log);
    kamak__http_resp_dispose(&r);
}

UTEST(http_response, malformed_input_is_refused)
{
    static const char *const bad_status[] = {"HTTP/1.1 20 OK", "HTTP/1.1 2000", "HTTP/1.1 abc",
                                             "HTTP/1.1", "HTTP/1.1 099 Low"};
    for (size_t i = 0; i < sizeof bad_status / sizeof bad_status[0]; i++) {
        kamak__http_resp r;
        got g;
        resp_init(&r, &g, false, 0, 0);
        EXPECT_EQ(KAMAK_ERR_PROTOCOL,
                  kamak__http_resp_header(&r, bad_status[i], strlen(bad_status[i])));
        kamak__http_resp_dispose(&r);
    }
    kamak__http_resp r;
    got g;
    resp_init(&r, &g, false, 0, 0);
    EXPECT_EQ(KAMAK_ERR_PROTOCOL, kamak__http_resp_header(&r, "X-A: 1", 6)); /* no status line */
    EXPECT_EQ(KAMAK_ERR_PROTOCOL, kamak__http_resp_header(&r, "\r\n", 2));
    EXPECT_EQ(KAMAK_ERR_PROTOCOL, kamak__http_resp_body(&r, "x", 1)); /* no response yet */
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "HTTP/1.1 200 OK", 15));
    EXPECT_EQ(KAMAK_ERR_PROTOCOL, kamak__http_resp_header(&r, " folded", 7)); /* nothing to fold */
    EXPECT_EQ(KAMAK_ERR_PROTOCOL, kamak__http_resp_header(&r, "HTTP/1.1 200 OK", 15));
    EXPECT_EQ(KAMAK_ERR_PROTOCOL, kamak__http_resp_body(&r, "x", 1)); /* the head is not over */
    EXPECT_EQ(0, kamak__http_resp_status(&r));
    kamak__http_resp_dispose(&r);
}

UTEST(http_response, limits)
{
    kamak__http_resp r;
    got g;
    /* The body passed to on_data. */
    resp_init(&r, &g, false, 0, 4);
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "HTTP/1.1 200 OK", 15));
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "", 0));
    EXPECT_EQ(KAMAK_OK, kamak__http_resp_body(&r, "abcd", 4));
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak__http_resp_body(&r, "e", 1));
    kamak__http_resp_dispose(&r);
    /* One event. */
    resp_init(&r, &g, true, 8, 0);
    static const char *const sse[] = {"HTTP/1.1 200 OK", "Content-Type: text/event-stream", "",
                                      NULL};
    ASSERT_EQ(KAMAK_OK, feed_head(&r, sse));
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak__http_resp_body(&r, "data: 123456789\n", 16));
    kamak__http_resp_dispose(&r);
    /* The number of fields, and their bytes. */
    resp_init(&r, &g, false, 0, 0);
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "HTTP/1.1 200 OK", 15));
    kamak_status st = KAMAK_OK;
    for (unsigned i = 0; st == KAMAK_OK && i <= KAMAK__HTTP_MAX_FIELDS; i++) {
        st = kamak__http_resp_header(&r, "X: 1", 4);
    }
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, st);
    kamak__http_resp_dispose(&r);
    resp_init(&r, &g, false, 0, 0);
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "HTTP/1.1 200 OK", 15));
    char *line = malloc(KAMAK__HTTP_MAX_HEADER_BYTES + 8);
    ASSERT_TRUE(line != NULL);
    memcpy(line, "X: ", 3);
    memset(line + 3, 'v', KAMAK__HTTP_MAX_HEADER_BYTES);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED,
              kamak__http_resp_header(&r, line, KAMAK__HTTP_MAX_HEADER_BYTES + 3));
    EXPECT_EQ(KAMAK_OK, kamak__http_resp_header(&r, line, KAMAK__HTTP_MAX_HEADER_BYTES / 2));
    EXPECT_EQ(
        KAMAK_ERR_LIMIT_EXCEEDED,
        kamak__http_resp_header(&r, line + 2, KAMAK__HTTP_MAX_HEADER_BYTES / 2 + 8)); /* fold */
    free(line);
    kamak__http_resp_dispose(&r);
}

UTEST(http_response, callbacks_stop_it)
{
    kamak__http_resp r;
    got g;
    static const char *const sse[] = {"HTTP/1.1 200 OK", "Content-Type: text/event-stream", "",
                                      NULL};
    /* A callback's status is returned. */
    resp_init(&r, &g, true, 0, 0);
    g.fail = KAMAK_ERR_PARSE;
    EXPECT_EQ(KAMAK_ERR_PARSE, feed_head(&r, sse));
    kamak__http_resp_dispose(&r);
    resp_init(&r, &g, false, 0, 0);
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "HTTP/1.1 200 OK", 15));
    ASSERT_EQ(KAMAK_OK, kamak__http_resp_header(&r, "", 0));
    g.fail = KAMAK_ERR_RPC;
    EXPECT_EQ(KAMAK_ERR_RPC, kamak__http_resp_body(&r, "x", 1));
    kamak__http_resp_dispose(&r);
    /* Stopped (cancelled) from an event: no more events, and CANCELLED. */
    resp_init(&r, &g, true, 0, 0);
    g.stop_after = 1;
    ASSERT_EQ(KAMAK_OK, feed_head(&r, sse));
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak__http_resp_body(&r, "data: a\n\ndata: b\n\n", 18));
    EXPECT_STREQ("E:message|a|\n", g.log);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak__http_resp_body(&r, "data: c\n\n", 9));
    kamak__http_resp_dispose(&r);
}

UTEST(http_response, out_of_memory_sweep)
{
    static const char *const head[] = {
        "HTTP/1.1 200 OK", "A: 1", "B: 2", " 3", "Content-Type: text/event-stream", "", NULL};
    static const char body[] = "id: 9\ndata: hello\n\n";
    bool passed = false;
    for (long n = 0; n < 64 && !passed; n++) {
        test_alloc ta;
        test_alloc_init(&ta, n);
        got g;
        memset(&g, 0, sizeof g);
        kamak__http_resp r;
        kamak_http_transfer_callbacks cb = KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
        cb.on_response = g_on_response;
        cb.on_event = g_on_event;
        cb.user = &g;
        g.r = &r;
        kamak__http_resp_init(&r, &ta.base, &cb, true, 0, 0);
        kamak_status st = feed_head(&r, head);
        if (st == KAMAK_OK) {
            st = kamak__http_resp_body(&r, body, sizeof body - 1);
        }
        EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
        if (st == KAMAK_OK) {
            EXPECT_EQ(0, (int)ta.failures);
            EXPECT_STREQ("E:message|hello|9\n", g.log);
            passed = true;
        }
        kamak__http_resp_dispose(&r);
        EXPECT_EQ(0, (int)ta.live);
    }
    EXPECT_TRUE(passed);
}

/* ---- The agent ------------------------------------------------------------------------ */

#if !KAMAK_HAS_HTTP_CLIENT

UTEST(http_agent, unavailable_without_libcurl)
{
    kamak_http_agent *a = (kamak_http_agent *)&a;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_agent_create(NULL, NULL, &a));
    EXPECT_TRUE(a == NULL);
    kamak_http_transfer *t = (kamak_http_transfer *)&t;
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_transfer_start(NULL, &o, &t));
    EXPECT_TRUE(t == NULL);
    size_t n = 0;
    int w = 0;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_agent_poll_fds(NULL, NULL, 0, &n, &w));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_agent_poll(NULL, 0));
    kamak_http_transfer_cancel(NULL);
    kamak_http_agent_destroy(NULL);
}

#else

#  include <curl/curl.h>

#  if !defined(_WIN32)
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <netinet/tcp.h>
#    include <poll.h>
#    include <sys/socket.h>
#    include <sys/time.h>
#    include <unistd.h>
#  endif

/* ---- A scripted HTTP/1.1 server: one thread per connection --------------------------- */

#  if defined(_WIN32)
typedef SOCKET tsock;
#    define TBAD INVALID_SOCKET
#    define SEND_FLAGS 0
static void tclose(tsock s)
{
    closesocket(s);
}
#  else
typedef int tsock;
#    define TBAD (-1)
#    if defined(MSG_NOSIGNAL)
#      define SEND_FLAGS MSG_NOSIGNAL
#    else
#      define SEND_FLAGS 0
#    endif
static void tclose(tsock s)
{
    close(s);
}
#  endif

#  define MAX_CONNS 128

/* Comments, CRLF, CR and LF line ends, ids, an event type, multi-line data. */
#  define SSE_BODY                                                                                 \
      ":c\r\nid: 1\nevent: delta\ndata: {\"a\":1}\n\nid: 2\r\ndata: x\ndata: y\r\n\r\n"            \
      "event: done\rdata: end\r\r"
#  define SSE_LOG "delta|{\"a\":1}|1\nmessage|x\ny|2\ndone|end|2\n"
#  define JSON_404 "{\"error\":{\"type\":\"not_found\"}}"

typedef struct srv srv;

typedef struct conn {
    srv *s;
    tsock fd;
    kamak__thread th;
} conn;

struct srv {
    tsock listener;
    uint16_t port;
    kamak__thread th;
    atomic_int stop;
    conn conns[MAX_CONNS];
    int nconns; /* accept thread only */
    atomic_int sse_hits;
};

static srv g_srv;

static bool send_all(tsock s, const char *p, size_t n)
{
    while (n != 0) {
        long k = (long)send(s, p, (int)(n > 65536 ? 65536 : n), SEND_FLAGS);
        if (k <= 0) {
            return false;
        }
        p += k;
        n -= (size_t)k;
    }
    return true;
}

static bool send_str(tsock s, const char *p)
{
    return send_all(s, p, strlen(p));
}

static void sleep_ms(uint32_t ms)
{
    kamak__mutex m;
    kamak__cond c;
    kamak__mutex_init(&m);
    kamak__cond_init(&c);
    kamak__mutex_lock(&m);
    kamak__cond_timedwait(&c, &m, ms);
    kamak__mutex_unlock(&m);
    kamak__cond_dispose(&c);
    kamak__mutex_dispose(&m);
}

/* Waits until the client closes the connection (or the server stops). */
static void wait_close(srv *s, tsock fd)
{
    char b[256];
    while (!atomic_load(&s->stop)) {
        long n = (long)recv(fd, b, (int)sizeof b, 0);
        if (n == 0) {
            return;
        }
        if (n < 0) {
#  if defined(_WIN32)
            if (WSAGetLastError() != WSAETIMEDOUT) {
                return;
            }
#  else
            int e = errno;
            bool again = e == EAGAIN || e == EINTR;
#    if EWOULDBLOCK != EAGAIN
            again = again || e == EWOULDBLOCK;
#    endif
            if (!again) {
                return;
            }
#  endif
        }
    }
}

/* Case-insensitive search of "\r\n<name>:" in the request head; copies the trimmed value. */
static void field(const char *head, const char *name, char *out, size_t cap)
{
    out[0] = '\0';
    size_t nl = strlen(name);
    for (const char *p = strstr(head, "\r\n"); p != NULL; p = strstr(p + 2, "\r\n")) {
        const char *f = p + 2;
        bool same = true;
        for (size_t i = 0; same && i < nl; i++) {
            char c = f[i];
            if (c >= 'A' && c <= 'Z') {
                c = (char)(c - 'A' + 'a');
            }
            same = c == name[i];
        }
        if (!same || f[nl] != ':') {
            continue;
        }
        f += nl + 1;
        while (*f == ' ') {
            f++;
        }
        size_t n = strcspn(f, "\r");
        if (n >= cap) {
            n = cap - 1;
        }
        memcpy(out, f, n);
        out[n] = '\0';
        return;
    }
    (void)snprintf(out, cap, "-");
}

static void serve_sse_bytewise(srv *s, tsock fd)
{
    atomic_fetch_add(&s->sse_hits, 1);
    if (!send_str(fd, "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: text/event-stream; "
                      "charset=utf-8\r\n"
                      "Transfer-Encoding: chunked\r\nX-Test: a\r\nX-Test:   b  \r\n\r\n")) {
        return;
    }
    static const char body[] = SSE_BODY;
    for (size_t i = 0; i < sizeof body - 1; i++) {
        char chunk[8] = {'1', '\r', '\n', body[i], '\r', '\n'};
        if (!send_all(fd, chunk, 6)) {
            return;
        }
    }
    (void)send_str(fd, "0\r\n\r\n");
}

static void sse_head(tsock fd)
{
    (void)send_str(fd, "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: text/event-stream\r\n"
                       "Transfer-Encoding: chunked\r\n\r\n");
}

static void chunk(tsock fd, const char *data)
{
    char head[16];
    (void)snprintf(head, sizeof head, "%x\r\n", (unsigned)strlen(data));
    (void)send_str(fd, head);
    (void)send_str(fd, data);
    (void)send_str(fd, "\r\n");
}

static void serve_conn(void *arg)
{
    conn *c = arg;
    srv *s = c->s;
    tsock fd = c->fd;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
#  if defined(SO_NOSIGPIPE)
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#  endif
#  if defined(_WIN32)
    DWORD tv = 100;
#  else
    struct timeval tv = {0, 100000};
#  endif
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
    /* The head, then a Content-Length body, counted and hashed (FNV-1a) as it arrives. */
    char head[8192];
    size_t len = 0;
    char *end = NULL;
    char extra[sizeof head];
    size_t extra_len = 0;
    while (end == NULL && !atomic_load(&s->stop)) {
        if (len + 1 >= sizeof head) {
            tclose(fd);
            return;
        }
        long n = (long)recv(fd, head + len, (int)(sizeof head - 1 - len), 0);
        if (n == 0) {
            tclose(fd);
            return;
        }
        if (n < 0) {
            continue; /* the receive timeout: check stop */
        }
        len += (size_t)n;
        head[len] = '\0';
        end = strstr(head, "\r\n\r\n");
    }
    if (end == NULL) {
        tclose(fd);
        return;
    }
    end += 4;
    extra_len = len - (size_t)(end - head);
    memcpy(extra, end, extra_len);
    *end = '\0';
    char clen[32];
    field(head, "content-length", clen, sizeof clen);
    size_t want = clen[0] != '-' ? (size_t)strtoul(clen, NULL, 10) : 0;
    size_t got_len = 0;
    uint32_t sum = 2166136261u;
    for (size_t i = 0; i < extra_len; i++) {
        sum = (sum ^ (uint8_t)extra[i]) * 16777619u;
    }
    got_len = extra_len;
    while (got_len < want && !atomic_load(&s->stop)) {
        long n = (long)recv(fd, extra, (int)sizeof extra, 0);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            continue;
        }
        for (long i = 0; i < n; i++) {
            sum = (sum ^ (uint8_t)extra[i]) * 16777619u;
        }
        got_len += (size_t)n;
    }
    char method[16] = "";
    char path[128] = "";
    (void)sscanf(head, "%15s %127s", method, path);
    if (strcmp(path, "/sse") == 0) {
        serve_sse_bytewise(s, fd);
    } else if (strcmp(path, "/json404") == 0 || strcmp(path, "/late404") == 0) {
        if (path[1] == 'l') {
            sleep_ms(100);
        }
        char r[256];
        (void)snprintf(
            r, sizeof r,
            "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Type: application/json\r\n"
            "Content-Length: %u\r\n\r\n%s",
            (unsigned)strlen(JSON_404), JSON_404);
        (void)send_str(fd, r);
    } else if (strcmp(path, "/disconnect") == 0) {
        sse_head(fd);
        chunk(fd, "data: one\n\n");
        chunk(fd, "data: incomp");
    } else if (strcmp(path, "/hang") == 0) {
        sse_head(fd);
        wait_close(s, fd);
    } else if (strcmp(path, "/trickle") == 0) {
        sse_head(fd);
        for (int i = 0; i < 10; i++) {
            char ev[32];
            (void)snprintf(ev, sizeof ev, "data: t%d\n\n", i);
            chunk(fd, ev);
            sleep_ms(20);
        }
        wait_close(s, fd);
    } else if (strcmp(path, "/big") == 0) {
        static char block[65536];
        memset(block, 'x', sizeof block);
        (void)send_str(
            fd, "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: application/octet-stream\r\n"
                "Content-Length: 1048576\r\n\r\n");
        for (int i = 0; i < 16 && send_all(fd, block, sizeof block); i++) {
        }
    } else if (strcmp(path, "/redirect") == 0) {
        (void)send_str(fd, "HTTP/1.1 302 Found\r\nConnection: close\r\nLocation: "
                           "/sse\r\nContent-Length: 0\r\n\r\n");
    } else if (strcmp(path, "/echo") == 0) {
        char ctype[64];
        char accept[64];
        char expect[64];
        char ua[64];
        char key[64];
        field(head, "content-type", ctype, sizeof ctype);
        field(head, "accept", accept, sizeof accept);
        field(head, "expect", expect, sizeof expect);
        field(head, "user-agent", ua, sizeof ua);
        field(head, "x-key", key, sizeof key);
        char body[512];
        int bl = snprintf(body, sizeof body,
                          "method=%s len=%u sum=%08x ctype=%s accept=%s expect=%s ua=%.8s key=%s",
                          method, (unsigned)got_len, (unsigned)sum, ctype, accept, expect, ua, key);
        char r[768];
        (void)snprintf(r, sizeof r,
                       "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: "
                       "text/plain\r\nContent-Length: %d\r\n\r\n%s",
                       bl, body);
        (void)send_str(fd, r);
    } else {
        (void)send_str(
            fd, "HTTP/1.1 400 Bad Request\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
    }
    tclose(fd);
}

static void serve(void *arg)
{
    srv *s = arg;
    while (!atomic_load(&s->stop)) {
        tsock fd = accept(s->listener, NULL, NULL);
        if (fd == TBAD) {
            break;
        }
        if (atomic_load(&s->stop) || s->nconns == MAX_CONNS) {
            tclose(fd);
            continue;
        }
        conn *c = &s->conns[s->nconns];
        c->s = s;
        c->fd = fd;
        if (kamak__thread_create(&c->th, serve_conn, c) == KAMAK_OK) {
            s->nconns++;
        } else {
            tclose(fd);
        }
    }
}

static srv *srv_start(void)
{
    srv *s = &g_srv;
    memset(s, 0, sizeof *s);
#  if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return NULL;
    }
#  endif
    s->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s->listener == TBAD) {
        return NULL;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (bind(s->listener, (struct sockaddr *)&a, sizeof a) != 0 || listen(s->listener, 64) != 0 ||
        getsockname(s->listener, (struct sockaddr *)&a, &len) != 0 ||
        kamak__thread_create(&s->th, serve, s) != KAMAK_OK) {
        tclose(s->listener);
        return NULL;
    }
    s->port = ntohs(a.sin_port);
    return s;
}

static void srv_stop(srv *s)
{
    atomic_store(&s->stop, 1);
    tsock w = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP); /* wakes the accept() */
    if (w != TBAD) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(s->port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)connect(w, (struct sockaddr *)&a, sizeof a);
        tclose(w);
    }
    kamak__thread_join(&s->th);
    for (int i = 0; i < s->nconns; i++) {
        kamak__thread_join(&s->conns[i].th);
    }
    tclose(s->listener);
#  if defined(_WIN32)
    WSACleanup();
#  endif
}

/* ---- What a transfer reported ---------------------------------------------------------- */

typedef struct rec {
    kamak_http_transfer_callbacks cb;
    kamak_http_transfer *t;
    int responses;
    int status;
    char headers[512]; /* "name=value\n" of X-Test and Location fields */
    char events[2048]; /* "event|data|id\n" */
    int nevents;
    char data[1024];
    size_t total; /* bytes passed to on_data */
    int dones;
    kamak_status st;
    int http;
    /* What the callbacks do. */
    int cancel_at;           /* cancel itself at this event (0: never) */
    kamak_status fail_event; /* returned at the first event */
    kamak_status fail_head;  /* returned by on_response */
    kamak_http_agent *agent; /* for the actions below */
    bool destroy_at_event;   /* destroy the agent at the first event */
    bool poll_in_callback;   /* records what poll and poll_fds return from on_response */
    kamak_status poll_st;
    kamak_status fds_st;
    const char *chain_url; /* on_done starts a transfer of this URL for chain_rec */
    struct rec *chain_rec;
    kamak_status chain_st;
    bool cancel_in_done; /* on_done cancels its own transfer: nothing happens */
} rec;

static kamak_status r_response(void *user, int status, const kamak_header *h, size_t n)
{
    rec *r = user;
    r->responses++;
    r->status = status;
    for (size_t i = 0; i < n; i++) {
        kamak_str name = h[i].name;
        if ((name.len == 6 && memcmp(name.ptr, "X-Test", 6) == 0) ||
            (name.len == 8 && memcmp(name.ptr, "Location", 8) == 0)) {
            append(r->headers, sizeof r->headers, name.ptr, name.len);
            appends(r->headers, sizeof r->headers, "=");
            append(r->headers, sizeof r->headers, h[i].value.ptr, h[i].value.len);
            appends(r->headers, sizeof r->headers, "\n");
        }
    }
    if (r->poll_in_callback) {
        size_t cnt = 0;
        int w = 0;
        r->poll_st = kamak_http_agent_poll(r->agent, 0);
        r->fds_st = kamak_http_agent_poll_fds(r->agent, NULL, 0, &cnt, &w);
    }
    return r->fail_head;
}

static kamak_status r_data(void *user, const char *bytes, size_t len)
{
    rec *r = user;
    if (r->total < sizeof r->data) {
        append(r->data, sizeof r->data, bytes, len);
    }
    r->total += len;
    return KAMAK_OK;
}

static kamak_status r_event(void *user, kamak_str event, kamak_str data, kamak_str id)
{
    rec *r = user;
    r->nevents++;
    append(r->events, sizeof r->events, event.ptr, event.len);
    appends(r->events, sizeof r->events, "|");
    append(r->events, sizeof r->events, data.ptr, data.len);
    appends(r->events, sizeof r->events, "|");
    append(r->events, sizeof r->events, id.ptr, id.len);
    appends(r->events, sizeof r->events, "\n");
    if (r->nevents == r->cancel_at) {
        kamak_http_transfer_cancel(r->t);
    }
    if (r->destroy_at_event && r->nevents == 1) {
        kamak_http_agent_destroy(r->agent);
    }
    return r->nevents == 1 ? r->fail_event : KAMAK_OK;
}

static void r_done(void *user, kamak_status st, int http)
{
    rec *r = user;
    r->dones++;
    r->st = st;
    r->http = http;
    if (r->cancel_in_done) {
        kamak_http_transfer_cancel(r->t);
    }
    if (r->chain_url != NULL) {
        kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
        o.url = r->chain_url;
        o.sse = true;
        o.callbacks = &r->chain_rec->cb;
        r->chain_st = kamak_http_transfer_start(r->agent, &o, &r->chain_rec->t);
    }
}

static void rec_init(rec *r)
{
    memset(r, 0, sizeof *r);
    r->cb = (kamak_http_transfer_callbacks)KAMAK_HTTP_TRANSFER_CALLBACKS_INIT;
    r->cb.on_response = r_response;
    r->cb.on_data = r_data;
    r->cb.on_event = r_event;
    r->cb.on_done = r_done;
    r->cb.user = r;
    r->st = KAMAK_ERR_INTERNAL; /* not done */
}

static char g_url[16][96];

static const char *url(const srv *s, const char *path)
{
    static int next;
    char *u = g_url[next++ % 16];
    (void)snprintf(u, sizeof g_url[0], "http://127.0.0.1:%u%s", (unsigned)s->port, path);
    return u;
}

static kamak_status start(kamak_http_agent *a, rec *r, const char *u, bool sse)
{
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    o.url = u;
    o.sse = sse;
    o.callbacks = &r->cb;
    return kamak_http_transfer_start(a, &o, &r->t);
}

/* Polls until every one of @p n records is done, or 10 s pass. */
static bool run(kamak_http_agent *a, rec *const *rs, size_t n)
{
    uint64_t until = kamak__os_mono_ms() + 10000;
    for (;;) {
        bool all = true;
        for (size_t i = 0; i < n; i++) {
            all = all && rs[i]->dones != 0;
        }
        if (all) {
            return true;
        }
        if (kamak__os_mono_ms() > until || kamak_http_agent_poll(a, 50) != KAMAK_OK) {
            return false;
        }
    }
}

static bool run1(kamak_http_agent *a, rec *r)
{
    rec *rs[] = {r};
    return run(a, rs, 1);
}

static kamak_http_agent *agent(void)
{
    kamak_http_agent *a = NULL;
    return kamak_http_agent_create(NULL, NULL, &a) == KAMAK_OK ? a : NULL;
}

UTEST(http_agent, events_split_at_every_byte)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    rec r;
    rec_init(&r);
    ASSERT_EQ(KAMAK_OK, start(a, &r, url(s, "/sse"), true));
    ASSERT_TRUE(run1(a, &r));
    EXPECT_EQ(1, r.responses);
    EXPECT_EQ(200, r.status);
    EXPECT_STREQ("X-Test=a\nX-Test=b\n", r.headers);
    EXPECT_STREQ(SSE_LOG, r.events);
    EXPECT_EQ(0u, r.total);
    EXPECT_EQ(1, r.dones);
    EXPECT_EQ(KAMAK_OK, r.st);
    EXPECT_EQ(200, r.http);
    /* Without sse, the same stream is data. */
    rec d;
    rec_init(&d);
    ASSERT_EQ(KAMAK_OK, start(a, &d, url(s, "/sse"), false));
    ASSERT_TRUE(run1(a, &d));
    EXPECT_STREQ(SSE_BODY, d.data);
    EXPECT_EQ(0, d.nevents);
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

UTEST(http_agent, an_error_body_goes_to_on_data)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    rec r;
    rec_init(&r);
    ASSERT_EQ(KAMAK_OK, start(a, &r, url(s, "/json404"), true));
    ASSERT_TRUE(run1(a, &r));
    EXPECT_EQ(404, r.status);
    EXPECT_STREQ(JSON_404, r.data);
    EXPECT_EQ(0, r.nevents);
    EXPECT_EQ(KAMAK_OK, r.st);
    EXPECT_EQ(404, r.http);
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

UTEST(http_agent, redirects_are_reported_not_followed)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    rec r;
    rec_init(&r);
    ASSERT_EQ(KAMAK_OK, start(a, &r, url(s, "/redirect"), true));
    ASSERT_TRUE(run1(a, &r));
    EXPECT_EQ(302, r.http);
    EXPECT_EQ(KAMAK_OK, r.st);
    EXPECT_STREQ("Location=/sse\n", r.headers);
    EXPECT_EQ(0, atomic_load(&s->sse_hits));
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

UTEST(http_agent, a_broken_stream_fails_after_its_events)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    rec r;
    rec_init(&r);
    ASSERT_EQ(KAMAK_OK, start(a, &r, url(s, "/disconnect"), true));
    ASSERT_TRUE(run1(a, &r));
    EXPECT_STREQ("message|one|\n", r.events); /* the incomplete event is dropped */
    EXPECT_EQ(KAMAK_ERR_IO, r.st);
    EXPECT_EQ(200, r.http);
    /* Nothing listens: no response at all. */
    rec n;
    rec_init(&n);
    ASSERT_EQ(KAMAK_OK, start(a, &n, "http://127.0.0.1:1/", true));
    ASSERT_TRUE(run1(a, &n));
    EXPECT_EQ(KAMAK_ERR_IO, n.st);
    EXPECT_EQ(0, n.http);
    EXPECT_EQ(0, n.responses);
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

UTEST(http_agent, cancel_before_during_and_after)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    /* Before the first poll, and while connecting. */
    rec r1;
    rec r2;
    rec_init(&r1);
    rec_init(&r2);
    ASSERT_EQ(KAMAK_OK, start(a, &r1, url(s, "/hang"), true));
    ASSERT_EQ(KAMAK_OK, start(a, &r2, url(s, "/hang"), true));
    kamak_http_transfer_cancel(r1.t);
    kamak_http_transfer_cancel(r1.t); /* twice: nothing more */
    EXPECT_EQ(0, r1.dones);           /* reported from poll */
    ASSERT_EQ(KAMAK_OK, kamak_http_agent_poll(a, 0));
    kamak_http_transfer_cancel(r2.t);
    rec *both[] = {&r1, &r2};
    ASSERT_TRUE(run(a, both, 2));
    EXPECT_EQ(KAMAK_ERR_CANCELLED, r1.st);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, r2.st);
    EXPECT_EQ(0, r1.http);
    EXPECT_EQ(1, r1.dones);
    EXPECT_EQ(1, r2.dones);
    /* From an event: no event after it. */
    rec r3;
    rec_init(&r3);
    r3.cancel_at = 2;
    ASSERT_EQ(KAMAK_OK, start(a, &r3, url(s, "/trickle"), true));
    ASSERT_TRUE(run1(a, &r3));
    EXPECT_EQ(2, r3.nevents);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, r3.st);
    EXPECT_EQ(200, r3.http);
    /* From its own on_done: nothing happens. */
    rec r4;
    rec_init(&r4);
    r4.cancel_in_done = true;
    ASSERT_EQ(KAMAK_OK, start(a, &r4, url(s, "/json404"), true));
    ASSERT_TRUE(run1(a, &r4));
    EXPECT_EQ(KAMAK_OK, r4.st);
    EXPECT_EQ(1, r4.dones);
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

UTEST(http_agent, timeouts)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    /* Idle: events every 20 ms keep it alive; the silence after the tenth ends it. */
    rec r1;
    rec_init(&r1);
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    o.url = url(s, "/trickle");
    o.sse = true;
    o.idle_timeout_ms = 400;
    o.callbacks = &r1.cb;
    uint64_t t0 = kamak__os_mono_ms();
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &o, &r1.t));
    ASSERT_TRUE(run1(a, &r1));
    EXPECT_EQ(10, r1.nevents);
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, r1.st);
    EXPECT_EQ(200, r1.http);
    EXPECT_GE(kamak__os_mono_ms() - t0, (uint64_t)400);
    /* Polled late, with the whole answer waiting in the socket: that is not silence. */
    rec r3;
    rec_init(&r3);
    o.url = url(s, "/late404");
    o.idle_timeout_ms = 300;
    o.callbacks = &r3.cb;
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &o, &r3.t));
    for (int i = 0; i < 10; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_http_agent_poll(a, 0)); /* connect and send */
        sleep_ms(2);
    }
    sleep_ms(500);
    ASSERT_TRUE(run1(a, &r3));
    EXPECT_EQ(KAMAK_OK, r3.st);
    EXPECT_EQ(404, r3.http);
    /* Total. */
    rec r2;
    rec_init(&r2);
    o.url = url(s, "/hang");
    o.idle_timeout_ms = 0;
    o.total_timeout_ms = 200;
    o.callbacks = &r2.cb;
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &o, &r2.t));
    ASSERT_TRUE(run1(a, &r2));
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, r2.st);
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

static uint32_t fnv(const char *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ (uint8_t)p[i]) * 16777619u;
    }
    return h;
}

UTEST(http_agent, request_bodies_and_headers)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    /* A large body, copied, freed by the caller at once. */
    size_t big = (size_t)8 << 20;
    char *body = malloc(big);
    ASSERT_TRUE(body != NULL);
    for (size_t i = 0; i < big; i++) {
        body[i] = (char)(i * 7 + (i >> 9));
    }
    char want[256];
    (void)snprintf(want, sizeof want,
                   "method=POST len=%u sum=%08x ctype=application/json accept=*/* expect=- "
                   "ua=libkamak key=secret",
                   (unsigned)big, (unsigned)fnv(body, big));
    static const kamak_header hs[] = {
        {KAMAK_STR_INIT("Content-Type"), KAMAK_STR_INIT("application/json")},
        {KAMAK_STR_INIT("X-Key"), KAMAK_STR_INIT("secret")},
    };
    rec r1;
    rec_init(&r1);
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    o.url = url(s, "/echo");
    o.headers = hs;
    o.header_count = 2;
    o.body = (kamak_str){body, big};
    o.copy_body = true;
    o.callbacks = &r1.cb;
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &o, &r1.t));
    free(body);
    ASSERT_TRUE(run1(a, &r1));
    EXPECT_EQ(KAMAK_OK, r1.st);
    EXPECT_STREQ(want, r1.data);
    /* A borrowed empty body: no Content-Type unless given; with sse, Accept. */
    rec r2;
    rec_init(&r2);
    kamak_http_transfer_options p = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    p.url = url(s, "/echo");
    p.method = "PUT";
    p.body = (kamak_str){"", 0};
    p.sse = true;
    p.callbacks = &r2.cb;
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &p, &r2.t));
    ASSERT_TRUE(run1(a, &r2));
    EXPECT_STREQ("method=PUT len=0 sum=811c9dc5 ctype=- accept=text/event-stream expect=- "
                 "ua=libkamak key=-",
                 r2.data);
    /* No body: GET, or the method given; a User-Agent given replaces libkamak's. */
    static const kamak_header ua[] = {{KAMAK_STR_INIT("User-Agent"), KAMAK_STR_INIT("mine/1")},
                                      {KAMAK_STR_INIT("Accept"), KAMAK_STR_INIT("*/*")}};
    const char *methods[] = {NULL, "DELETE"};
    for (size_t i = 0; i < 2; i++) {
        rec r;
        rec_init(&r);
        kamak_http_transfer_options q = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
        q.url = url(s, "/echo");
        q.method = methods[i];
        q.headers = ua;
        q.header_count = 2;
        q.sse = true;
        q.callbacks = &r.cb;
        ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &q, &r.t));
        ASSERT_TRUE(run1(a, &r));
        char w[256];
        (void)snprintf(w, sizeof w,
                       "method=%s len=0 sum=811c9dc5 ctype=- accept=*/* expect=- ua=mine/1 key=-",
                       i == 0 ? "GET" : "DELETE");
        EXPECT_STREQ(w, r.data);
    }
    /* HEAD: the head only. */
    rec h;
    rec_init(&h);
    kamak_http_transfer_options q = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    q.url = url(s, "/json404");
    q.method = "HEAD";
    q.callbacks = &h.cb;
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &q, &h.t));
    ASSERT_TRUE(run1(a, &h));
    EXPECT_EQ(404, h.http);
    EXPECT_EQ(0u, h.total);
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

UTEST(http_agent, many_at_once)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    enum { N = 24 };
    static rec rs[N];
    rec *ps[N];
    for (int i = 0; i < N; i++) {
        rec_init(&rs[i]);
        ps[i] = &rs[i];
        ASSERT_EQ(KAMAK_OK, start(a, &rs[i], url(s, i % 3 == 0 ? "/json404" : "/sse"), true));
    }
    ASSERT_TRUE(run(a, ps, N));
    for (int i = 0; i < N; i++) {
        EXPECT_EQ(KAMAK_OK, rs[i].st);
        EXPECT_EQ(1, rs[i].dones);
        if (i % 3 == 0) {
            EXPECT_STREQ(JSON_404, rs[i].data);
        } else {
            EXPECT_STREQ(SSE_LOG, rs[i].events);
        }
    }
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

/* Waits for the agent's sockets the way an external loop would, then polls with 0. */
static bool ext_round(kamak_http_agent *a, unsigned *woken)
{
    kamak_poll_fd fds[64];
    size_t n = 0;
    int wait = 0;
    if (kamak_http_agent_poll_fds(a, fds, 64, &n, &wait) != KAMAK_OK) {
        return false;
    }
    if (wait < 0 || wait > 200) {
        wait = 200;
    }
#  if defined(_WIN32)
    if (n != 0) {
        WSAPOLLFD p[64];
        for (size_t i = 0; i < n; i++) {
            p[i].fd = (SOCKET)fds[i].fd;
            p[i].events = (SHORT)(((fds[i].events & KAMAK_POLL_IN) != 0 ? POLLRDNORM : 0) |
                                  ((fds[i].events & KAMAK_POLL_OUT) != 0 ? POLLWRNORM : 0));
            p[i].revents = 0;
        }
        *woken += WSAPoll(p, (ULONG)n, wait) > 0;
    } else {
        Sleep((DWORD)wait);
    }
#  else
    struct pollfd p[64];
    for (size_t i = 0; i < n; i++) {
        p[i].fd = (int)fds[i].fd;
        p[i].events = (short)(((fds[i].events & KAMAK_POLL_IN) != 0 ? POLLIN : 0) |
                              ((fds[i].events & KAMAK_POLL_OUT) != 0 ? POLLOUT : 0));
        p[i].revents = 0;
    }
    *woken += poll(p, (nfds_t)n, wait) > 0;
#  endif
    return kamak_http_agent_poll(a, 0) == KAMAK_OK;
}

UTEST(http_agent, an_external_loop_drives_it)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    size_t n = 7;
    int wait = 7;
    ASSERT_EQ(KAMAK_OK, kamak_http_agent_poll_fds(a, NULL, 0, &n, &wait));
    EXPECT_EQ(0u, n); /* nothing running */
    EXPECT_EQ(-1, wait);
    rec r1;
    rec r2;
    rec_init(&r1);
    rec_init(&r2);
    ASSERT_EQ(KAMAK_OK, start(a, &r1, url(s, "/sse"), true));
    ASSERT_EQ(KAMAK_OK, start(a, &r2, url(s, "/json404"), true));
    unsigned woken = 0;
    uint64_t until = kamak__os_mono_ms() + 10000;
    while ((r1.dones == 0 || r2.dones == 0) && kamak__os_mono_ms() < until) {
        ASSERT_TRUE(ext_round(a, &woken));
    }
    EXPECT_STREQ(SSE_LOG, r1.events);
    EXPECT_STREQ(JSON_404, r2.data);
    EXPECT_GT(woken, 0u);
    /* Too little room: the count, and BUFFER_TOO_SMALL. */
    rec r3;
    rec_init(&r3);
    ASSERT_EQ(KAMAK_OK, start(a, &r3, url(s, "/hang"), true));
    for (int i = 0; i < 100 && n == 0; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_http_agent_poll(a, 10));
        kamak_status st = kamak_http_agent_poll_fds(a, NULL, 0, &n, &wait);
        EXPECT_TRUE(n == 0 ? st == KAMAK_OK : st == KAMAK_ERR_BUFFER_TOO_SMALL);
    }
    EXPECT_GT(n, 0u);
    kamak_http_agent_destroy(a);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, r3.st);
    srv_stop(s);
}

UTEST(http_agent, callbacks_stop_their_transfer)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    rec r1;
    rec_init(&r1);
    r1.fail_event = KAMAK_ERR_PARSE;
    ASSERT_EQ(KAMAK_OK, start(a, &r1, url(s, "/sse"), true));
    rec r2;
    rec_init(&r2);
    r2.fail_head = KAMAK_ERR_RPC;
    ASSERT_EQ(KAMAK_OK, start(a, &r2, url(s, "/sse"), true));
    rec *both[] = {&r1, &r2};
    ASSERT_TRUE(run(a, both, 2));
    EXPECT_EQ(1, r1.nevents);
    EXPECT_EQ(KAMAK_ERR_PARSE, r1.st);
    EXPECT_EQ(200, r1.http);
    EXPECT_EQ(0, r2.nevents);
    EXPECT_EQ(KAMAK_ERR_RPC, r2.st);
    /* Limits. */
    rec r3;
    rec_init(&r3);
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    o.url = url(s, "/big");
    o.max_body_bytes = 100000;
    o.callbacks = &r3.cb;
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &o, &r3.t));
    rec r4;
    rec_init(&r4);
    o.url = url(s, "/sse");
    o.sse = true;
    o.max_event_bytes = 4;
    o.callbacks = &r4.cb;
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &o, &r4.t));
    rec *limits[] = {&r3, &r4};
    ASSERT_TRUE(run(a, limits, 2));
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, r3.st);
    EXPECT_LE(r3.total, (size_t)100000);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, r4.st);
    kamak_http_agent_destroy(a);
    srv_stop(s);
}

UTEST(http_agent, callbacks_start_and_destroy)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    /* on_done starts the next transfer; poll and poll_fds are refused in a callback. */
    rec first;
    rec second;
    rec_init(&first);
    rec_init(&second);
    first.agent = a;
    first.chain_url = url(s, "/sse");
    first.chain_rec = &second;
    first.poll_in_callback = true;
    ASSERT_EQ(KAMAK_OK, start(a, &first, url(s, "/json404"), true));
    rec *both[] = {&first, &second};
    ASSERT_TRUE(run(a, both, 2));
    EXPECT_EQ(KAMAK_OK, first.chain_st);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, first.poll_st);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, first.fds_st);
    EXPECT_STREQ(SSE_LOG, second.events);
    /* Destroyed from an event: every transfer ends, the poll returns, the agent is gone. */
    rec d1;
    rec d2;
    rec_init(&d1);
    rec_init(&d2);
    d1.agent = a;
    d1.destroy_at_event = true;
    ASSERT_EQ(KAMAK_OK, start(a, &d1, url(s, "/trickle"), true));
    ASSERT_EQ(KAMAK_OK, start(a, &d2, url(s, "/hang"), true));
    uint64_t until = kamak__os_mono_ms() + 10000;
    while (d1.dones == 0 && kamak__os_mono_ms() < until) {
        ASSERT_EQ(KAMAK_OK, kamak_http_agent_poll(a, 50));
    }
    EXPECT_EQ(1, d1.nevents);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, d1.st);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, d2.st);
    EXPECT_EQ(1, d2.dones);
    /* In destroy, on_done cannot start a transfer. */
    a = agent();
    ASSERT_TRUE(a != NULL);
    rec e1;
    rec e2;
    rec_init(&e1);
    rec_init(&e2);
    e1.agent = a;
    e1.chain_url = url(s, "/sse");
    e1.chain_rec = &e2;
    ASSERT_EQ(KAMAK_OK, start(a, &e1, url(s, "/hang"), true));
    ASSERT_EQ(KAMAK_OK, kamak_http_agent_poll(a, 0));
    kamak_http_agent_destroy(a);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, e1.st);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, e1.chain_st);
    EXPECT_EQ(0, e2.dones);
    srv_stop(s);
}

static void configure_proxy_off(void *user, void *easy)
{
    int *calls = user;
    (*calls)++;
    (void)curl_easy_setopt((CURL *)easy, CURLOPT_NOPROXY, "*");
}

#  if !defined(_WIN32)
UTEST(http_agent, a_loopback_url_does_not_use_the_environments_proxy)
{
    srv *s = srv_start();
    ASSERT_TRUE(s != NULL);
    ASSERT_EQ(0, setenv("http_proxy", "http://127.0.0.1:1", 1)); /* nothing listens there */
    kamak_http_agent *a = agent();
    ASSERT_TRUE(a != NULL);
    rec r;
    rec_init(&r);
    ASSERT_EQ(KAMAK_OK, start(a, &r, url(s, "/sse"), true));
    ASSERT_TRUE(run1(a, &r));
    EXPECT_EQ(KAMAK_OK, r.st);
    EXPECT_EQ(200, r.http);
    /* Any other http URL does. */
    rec p;
    rec_init(&p);
    ASSERT_EQ(KAMAK_OK, start(a, &p, "http://10.255.255.1/", true));
    ASSERT_TRUE(run1(a, &p));
    EXPECT_EQ(KAMAK_ERR_IO, p.st);
    kamak_http_agent_destroy(a);
    (void)unsetenv("http_proxy");
    srv_stop(s);
}
#  endif

UTEST(http_agent, options_and_arguments)
{
    kamak_http_agent *a = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_agent_create(NULL, NULL, NULL));
    kamak_http_agent_options ao = KAMAK_HTTP_AGENT_OPTIONS_INIT;
    ao.struct_size = 2;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_agent_create(&ao, NULL, &a));
    ao.struct_size = sizeof ao + 8;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_agent_create(&ao, NULL, &a));
    EXPECT_TRUE(a == NULL);
    int calls = 0;
    ao = (kamak_http_agent_options)KAMAK_HTTP_AGENT_OPTIONS_INIT;
    ao.ca_file = "/nonexistent/ca.pem"; /* unused over http */
    ao.configure = configure_proxy_off;
    ao.user = &calls;
    ASSERT_EQ(KAMAK_OK, kamak_http_agent_create(&ao, NULL, &a));

    rec r;
    rec_init(&r);
    kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
    o.callbacks = &r.cb;
    kamak_http_transfer *t = (kamak_http_transfer *)&t;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, &t)); /* no url */
    EXPECT_TRUE(t == NULL);
    static const char *const bad_urls[] = {"ftp://127.0.0.1/", "file:///etc/passwd", "http://",
                                           "127.0.0.1:1"};
    for (size_t i = 0; i < sizeof bad_urls / sizeof bad_urls[0]; i++) {
        o.url = bad_urls[i];
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    }
    o.url = "HTTP://127.0.0.1:1/";
    o.method = "GE T";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    o.method = "";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    o.method = NULL;
    static const kamak_header bad_name[] = {{KAMAK_STR_INIT("X Key"), KAMAK_STR_INIT("v")}};
    static const kamak_header bad_value[] = {
        {KAMAK_STR_INIT("X-Key"), KAMAK_STR_INIT("a\r\nB: c")}};
    o.headers = bad_name;
    o.header_count = 1;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    o.headers = bad_value;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    o.headers = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    o.header_count = 0;
    o.body = (kamak_str){NULL, 3};
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    o.body = (kamak_str){NULL, 0};
    o.callbacks = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    kamak_http_transfer_callbacks cb = r.cb;
    cb.struct_size = 2;
    o.callbacks = &cb;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, &o, NULL));
    cb.struct_size = sizeof cb + 8;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_transfer_start(a, &o, NULL));
    o.callbacks = &r.cb;
    o.struct_size = sizeof o + 8;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_transfer_start(a, &o, NULL));
    o.struct_size = sizeof o;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(NULL, &o, NULL));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_transfer_start(a, NULL, NULL));
    EXPECT_EQ(0, calls);

    /* A callbacks struct from an older caller: only on_response and on_data. */
    rec old;
    rec_init(&old);
    old.cb.struct_size = (uint32_t)offsetof(kamak_http_transfer_callbacks, on_event);
    o.callbacks = &old.cb;
    o.url = "http://127.0.0.1:1/"; /* refused: on_done is not known, so nothing is reported */
    o.total_timeout_ms = 2000;
    ASSERT_EQ(KAMAK_OK, kamak_http_transfer_start(a, &o, NULL));
    EXPECT_EQ(1, calls);
    for (int i = 0; i < 100 && kamak_http_agent_poll(a, 20) == KAMAK_OK; i++) {
    }
    EXPECT_EQ(0, old.dones);

    size_t n = 0;
    int w = 0;
    kamak_poll_fd fd;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_agent_poll(NULL, 0));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_agent_poll_fds(NULL, &fd, 1, &n, &w));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_agent_poll_fds(a, NULL, 1, &n, &w));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_agent_poll_fds(a, &fd, 1, NULL, &w));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_agent_poll_fds(a, &fd, 1, &n, NULL));
    kamak_http_transfer_cancel(NULL);
    kamak_http_agent_destroy(a);
    kamak_http_agent_destroy(NULL);
}

UTEST(http_agent, out_of_memory_sweep)
{
    static const kamak_header hs[] = {{KAMAK_STR_INIT("X-Key"), KAMAK_STR_INIT("v")}};
    bool passed = false;
    for (long n = 0; n < 64 && !passed; n++) {
        test_alloc ta;
        test_alloc_init(&ta, n);
        kamak_http_agent_options ao = KAMAK_HTTP_AGENT_OPTIONS_INIT;
        ao.ca_file = "/nonexistent/ca.pem";
        kamak_http_agent *a = NULL;
        kamak_status st = kamak_http_agent_create(&ao, &ta.base, &a);
        rec r;
        rec_init(&r);
        if (st == KAMAK_OK) {
            kamak_http_transfer_options o = KAMAK_HTTP_TRANSFER_OPTIONS_INIT;
            o.url = "http://127.0.0.1:1/";
            o.headers = hs;
            o.header_count = 1;
            o.body = KAMAK_STR("body");
            o.copy_body = true;
            o.callbacks = &r.cb;
            st = kamak_http_transfer_start(a, &o, NULL);
            if (st == KAMAK_OK) {
                passed = ta.failures == 0;
            }
            kamak_http_agent_destroy(a);
            EXPECT_EQ(st == KAMAK_OK ? 1 : 0, r.dones);
        }
        EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
        EXPECT_EQ(0, (int)ta.live);
    }
    EXPECT_TRUE(passed);
}

#endif /* KAMAK_HAS_HTTP_CLIENT */
