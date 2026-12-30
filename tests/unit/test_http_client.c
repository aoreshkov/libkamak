/* SPDX-License-Identifier: Apache-2.0 */
/* Streamable HTTP client transport (libcurl) against the built-in server over loopback. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#endif

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kamak/client.h"
#include "kamak/http.h"
#include "kamak/http_client.h"
#include "kamak/server.h"
#include "sys.h"
#include "utest.h"

#if !KAMAK_HAS_HTTP_CLIENT

UTEST(http_client, unavailable_without_libcurl)
{
    kamak_http_client_options o = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    o.url = "http://127.0.0.1:1/mcp";
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_client_transport_create(&o, &tr));
}

#else

#  include <curl/curl.h>

#  include "ext_loop.h"
#  include "http_client_internal.h"
#  include "test_alloc.h"

#  if !defined(_WIN32)
#    include <arpa/inet.h>
#    include <netinet/in.h>
#    include <poll.h>
#    include <sys/socket.h>
#    include <unistd.h>
#  endif

UTEST(http_client, output_transport_needs_its_struct_size)
{
    kamak_http_client_options o = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    o.url = "http://127.0.0.1:1/mcp";
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.struct_size = 0; /* not initialized with KAMAK_CLIENT_TRANSPORT_INIT */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&o, &tr));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&o, NULL));
}

static kamak_status h_echo(kamak_call *call, void *user)
{
    (void)user;
    kamak_status st =
        kamak_call_progress(call, 1, 2, KAMAK_STR("half")); /* makes the response SSE */
    if (st != KAMAK_OK) {
        return st;
    }
    kamak_str v = {NULL, 0};
    if (kamak_json_get_string(kamak_json_obj_get(kamak_call_arguments(call), KAMAK_STR("region")),
                              &v) != KAMAK_OK) {
        v = KAMAK_STR("none");
    }
    return kamak_call_add_text(call, v);
}

static kamak_status h_plain(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, KAMAK_STR("plain")); /* a JSON response */
}

static kamak_status h_confirm(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_input_response(call, KAMAK_STR("confirm")) == NULL) {
        kamak_json_mut *schema = kamak_json_mut_parse(
            kamak_call_builder(call),
            KAMAK_STR("{\"type\":\"object\",\"properties\":{\"ok\":{\"type\":\"boolean\"}}}"),
            NULL);
        kamak_status st =
            kamak_call_request_elicitation(call, KAMAK_STR("confirm"), KAMAK_STR("Sure?"), schema);
        if (st == KAMAK_OK) {
            st = kamak_call_set_state(call, "s1", 2);
        }
        return st == KAMAK_OK ? KAMAK_INPUT_REQUIRED : st;
    }
    return kamak_call_add_text(call, KAMAK_STR("confirmed"));
}

static _Atomic(kamak_call *) g_parked;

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

static kamak_status h_park(kamak_call *call, void *user)
{
    (void)user;
    atomic_store(&g_parked, call);
    return KAMAK_PENDING;
}

static kamak_status h_finish(kamak_call *call, void *user)
{
    (void)user;
    kamak_call *p = atomic_exchange(&g_parked, NULL);
    bool cancelled = false;
    if (p != NULL) {
        /* The client closed the stream: the server notices on its next write or poll. */
        for (int i = 0; i < 200 && !kamak_call_is_cancelled(p); i++) {
            sleep_ms(5);
        }
        cancelled = kamak_call_is_cancelled(p);
        kamak_call_complete(p, KAMAK_OK);
    }
    return kamak_call_add_text(call,
                               cancelled ? KAMAK_STR("cancelled") : KAMAK_STR("not cancelled"));
}

static kamak_server *make_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("srv");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK) {
        return NULL;
    }
    static const struct {
        const char *name;
        kamak_handler_fn fn;
    } tools[] = {{"echo", h_echo},
                 {"plain", h_plain},
                 {"confirm", h_confirm},
                 {"park", h_park},
                 {"finish", h_finish}};
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; st == KAMAK_OK && i < sizeof tools / sizeof tools[0]; i++) {
        kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
        t.name = kamak_str_from_cstr(tools[i].name);
        t.fn = tools[i].fn;
        if (i == 0) {
            t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"region\":{\"type\":"
                                       "\"string\",\"x-mcp-header\":\"Region\"}}}");
        }
        st = kamak_server_add_tool(srv, &t);
    }
    if (st == KAMAK_OK) {
        st = kamak_server_start(srv);
    }
    if (st != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

static void run_server(void *arg)
{
    if (kamak_http_server_run(arg) != KAMAK_OK) {
        return;
    }
}

static kamak_status accept_all(kamak_client_input *in, void *user)
{
    (void)user;
    return kamak_client_input_respond(
        in, KAMAK_STR("{\"action\":\"accept\",\"content\":{\"ok\":true}}"));
}

static int g_progress;

static void on_progress(kamak_client_request *rq, double progress, double total, kamak_str message,
                        void *user)
{
    (void)rq;
    (void)progress;
    (void)total;
    (void)message;
    (void)user;
    g_progress++;
}

static kamak_client *connect_to(const char *url, const kamak_header *headers, size_t count)
{
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.headers = headers;
    ho.header_count = count;
    ho.connect_timeout_ms = 2000;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak_http_client_transport_create(&ho, &tr) != KAMAK_OK) {
        return NULL;
    }
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("http-test");
    o.info.version = KAMAK_STR("1");
    o.on_elicit = accept_all;
    o.request_timeout_ms = 10000;
    kamak_client *c = NULL;
    return kamak_client_create(&o, &tr, &c) == KAMAK_OK ? c : NULL;
}

static bool first_text(const kamak_client_request *rq, const char *want)
{
    const kamak_json *content =
        kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("content"));
    kamak_str t;
    return kamak_json_get_string(
               kamak_json_obj_get(kamak_json_arr_get(content, 0), KAMAK_STR("text")), &t) ==
               KAMAK_OK &&
           kamak_str_eq(t, kamak_str_from_cstr(want));
}

UTEST(http_client, loopback_end_to_end)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options so = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    so.workers = 4;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &so, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp",
                   (unsigned)kamak_http_server_port(hs));
    const kamak_header extra[] = {{KAMAK_STR("X-Test"), KAMAK_STR("1")},
                                  {KAMAK_STR("X-Empty"), KAMAK_STR("")}};
    kamak_client *c = connect_to(url, extra, 2);
    ASSERT_TRUE(c != NULL);

    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_EQ(0, kamak_client_request_http_status(rq)); /* set only for a failed exchange */
    kamak_client_request_free(rq);
    /* The listing teaches the client the Mcp-Param-* headers the server checks. */
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);

    /* Concurrent requests: SSE (progress), JSON, a non-ASCII header value (base64). */
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.on_progress = on_progress;
    g_progress = 0;
    kamak_client_request *a = NULL;
    kamak_client_request *b = NULL;
    kamak_client_request *d = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"),
                                               KAMAK_STR("{\"region\":\"us-west1\"}"), &ro, &a));
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("plain"), KAMAK_STR(""), NULL, &b));
    ASSERT_EQ(KAMAK_OK,
              kamak_client_call_tool(c, KAMAK_STR("echo"),
                                     KAMAK_STR("{\"region\":\" \\u00e9t\\u00e9 \"}"), &ro, &d));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(a));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(b));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(d));
    EXPECT_TRUE(first_text(a, "us-west1"));
    EXPECT_TRUE(first_text(b, "plain"));
    EXPECT_TRUE(first_text(d, " \xc3\xa9t\xc3\xa9 "));
    EXPECT_EQ(2, g_progress);
    kamak_client_request_free(a);
    kamak_client_request_free(b);
    kamak_client_request_free(d);

    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "confirmed"));
    kamak_client_request_free(rq);

    /* An error response arrives as JSON with a 4xx status. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("missing"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_wait(rq));
    kamak_client_request_free(rq);

    /* Cancelling closes the stream; the server sees the request cancelled. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("park"), KAMAK_STR(""), NULL, &rq));
    for (int i = 0; i < 400 && atomic_load(&g_parked) == NULL; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    kamak_client_request_cancel(rq);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_client_request_status(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("finish"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "cancelled"));
    kamak_client_request_free(rq);

    /* A request still in flight at destroy is dropped cleanly. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("park"), KAMAK_STR(""), NULL, &rq));
    for (int i = 0; i < 400 && atomic_load(&g_parked) == NULL; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    kamak_call *p = atomic_exchange(&g_parked, NULL);
    if (p != NULL) {
        kamak_call_complete(p, KAMAK_OK);
    }

    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

UTEST(http_client, an_external_loop_drives_the_client)
{
    kamak_server *srv = make_server();
    ASSERT_TRUE(srv != NULL);
    kamak_http_server_options so = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &so, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp",
                   (unsigned)kamak_http_server_port(hs));
    kamak_client *c = connect_to(url, NULL, 0);
    ASSERT_TRUE(c != NULL);

    /* Nothing in flight: no socket, no deadline. */
    kamak_poll_fd fds[4];
    size_t n = 9;
    int wait = 0;
    ASSERT_EQ(KAMAK_OK, kamak_client_poll_fds(c, fds, 4, &n, &wait));
    EXPECT_EQ((size_t)0, n);
    EXPECT_EQ(-1, wait);

    ext_loop_stats s = {0};
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, ext_loop_until_done(c, rq, &s, 10000));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, ext_loop_until_done(c, rq, &s, 10000));
    kamak_client_request_free(rq);

    /* Two at once: an SSE response with progress, and a JSON one. */
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.on_progress = on_progress;
    g_progress = 0;
    kamak_client_request *a = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"),
                                               KAMAK_STR("{\"region\":\"eu\"}"), &ro, &a));
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("plain"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, ext_loop_until_done(c, a, &s, 10000));
    EXPECT_EQ(KAMAK_OK, ext_loop_until_done(c, rq, &s, 10000));
    EXPECT_TRUE(first_text(a, "eu"));
    EXPECT_TRUE(first_text(rq, "plain"));
    EXPECT_EQ(1, g_progress);
    kamak_client_request_free(a);
    kamak_client_request_free(rq);

    /* A multi round-trip request: the client answers the elicitation in between. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, ext_loop_until_done(c, rq, &s, 10000));
    EXPECT_TRUE(first_text(rq, "confirmed"));
    kamak_client_request_free(rq);

    EXPECT_TRUE(s.max_fds >= 1);
    EXPECT_TRUE(s.woken >= 1);
    EXPECT_FALSE(s.saw_handles);
    /* Woken by sockets, not by spinning: a handful of rounds per request. */
    EXPECT_TRUE(s.rounds < 200);
    kamak_client_destroy(c);
    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

static char g_note[128];
static int g_notes; /* notifications seen */

static void on_note(kamak_client *c, kamak_client_request *rq, kamak_str method,
                    const kamak_json *params, void *user)
{
    (void)c;
    (void)params;
    (void)user;
    (void)snprintf(g_note, sizeof g_note, "%s%.*s", rq != NULL ? "rq:" : "", (int)method.len,
                   method.ptr);
    g_notes++;
}

UTEST(http_client, legacy_session_loopback)
{
    kamak_server_options sopt = KAMAK_SERVER_OPTIONS_INIT;
    sopt.info.name = KAMAK_STR("srv");
    sopt.info.version = KAMAK_STR("1");
    sopt.list_changed = KAMAK_LIST_TOOLS;
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&sopt, &srv));
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("confirm");
    t.fn = h_confirm;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_http_server_options so = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    so.workers = 2;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &so, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp",
                   (unsigned)kamak_http_server_port(hs));

    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.connect_timeout_ms = 2000;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_http_client_transport_create(&ho, &tr));
    static const kamak_str legacy[] = {
        {KAMAK_PROTOCOL_2025_11_25, sizeof KAMAK_PROTOCOL_2025_11_25 - 1}};
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("http-test");
    o.info.version = KAMAK_STR("1");
    o.on_elicit = accept_all;
    o.on_notification = on_note;
    o.request_timeout_ms = 10000;
    o.versions = legacy;
    o.version_count = 1;
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));

    /* initialize, then the call with the session id; the server's elicitation/create
       arrives on the call's stream and the answer goes back in its own POST. */
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "confirmed"));
    EXPECT_STREQ("2025-11-25", kamak_client_protocol_version(c).ptr);
    kamak_client_request_free(rq);
    /* Errors arrive with HTTP 200: the session survives them. */
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_wait(rq));
    EXPECT_EQ(-32601, kamak_client_request_error_code(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("missing"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_RPC, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    /* list_changed arrives on the session's GET stream. */
    g_note[0] = '\0';
    kamak_tool_def t2 = KAMAK_TOOL_DEF_INIT;
    t2.name = KAMAK_STR("plain");
    t2.fn = h_plain;
    for (int i = 0; i < 400 && g_note[0] == '\0'; i++) {
        if (i == 20) {
            ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t2)); /* once the stream is up */
        }
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_STREQ("notifications/tools/list_changed", g_note);
    /* Destroying the client ends the session with a DELETE (and does not hang). */
    kamak_client_destroy(c);

    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

/* ---- A scripted legacy server over raw sockets ---------------------------------------- */

#  if defined(_WIN32)
typedef SOCKET tsock;
#    define TBAD INVALID_SOCKET
static void tclose(tsock s)
{
    closesocket(s);
}
#  else
typedef int tsock;
#    define TBAD (-1)
static void tclose(tsock s)
{
    close(s);
}
#  endif

#  define NOTE                                                                                     \
      "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"                                           \
      "message\",\"params\":{\"level\":\"info\",\"data\":\"x\"}}"

typedef struct fake {
    tsock listener;
    uint16_t port;
    kamak__thread th;
    atomic_int stop;
    int listen_streams;     /* the first GETs: a stream with an event id, then closed */
    bool break_call;        /* tools/call: a stream with an event id, closed before the result */
    int bad_get;            /* the GET (counted from 1) answered with bad_status; 0: none */
    int bad_status;         /* 404 also expires session s1 */
    int retry_ms;           /* the `retry` of the listen streams; 0: 1 */
    bool strict;            /* a POST needs a session: none 400, expired 404 */
    atomic_int expired;     /* session s1 has expired */
    atomic_int inits;       /* initialize requests answered (s1, then s2) */
    atomic_int gets;        /* GETs answered */
    char last_event_id[64]; /* the Last-Event-ID of the latest GET; written before gets grows */
    atomic_int armed;       /* the broken tools/call stream was sent */
    /* More behaviors, set between fake_init() and fake_run(). */
    const char *long_sid;    /* the id of the first session, instead of s1 */
    int polls;               /* tools/call: this many streams with a new event id and no message */
    bool chatty;             /* those streams have a message, and `retry: 0` */
    bool retry_once;         /* only the first listen stream has a `retry` */
    atomic_llong last_get;   /* when the latest GET was answered (monotonic ms) */
    atomic_llong get_gap;    /* the time between the last two */
    bool empty_listen;       /* each GET without Last-Event-ID: a stream that ends at once */
    int asks;                /* the first GET: a stream with this many pings; POSTs of their
                                answers get no response */
    bool keep_open;          /* tools/call: the response on a stream the server leaves open */
    const char *call_stream; /* tools/call: this stream, closed before the result */
    const char *const *resumes; /* what the GETs resuming it get: a stream, or NULL for one with
                                   the result; the last one again and again */
    int resume_count;
    int resume_status;   /* they are refused with this status instead; 0: no */
    int listen_status;   /* every GET without Last-Event-ID gets this status; 0: no */
    atomic_int resumed;  /* those GETs answered */
    atomic_int long_ids; /* requests with long_sid */
    atomic_int answers;  /* answers to pings received */
    atomic_int closed;   /* the client closed the stream left open */
    CURLM *other;        /* configure_fail adds the armed easy handle here */
    int failed_adds;
    char req[16384];
} fake;

static fake g_fake;

/* Reads one request (head and Content-Length body) into buf. */
static bool read_request(tsock s, char *buf, size_t cap)
{
    size_t len = 0;
    buf[0] = '\0';
    char *body = NULL;
    size_t want = 0;
    for (;;) {
        if (body == NULL && (body = strstr(buf, "\r\n\r\n")) != NULL) {
            body += 4;
            const char *cl = strstr(buf, "Content-Length: ");
            want = cl != NULL ? (size_t)strtoul(cl + 16, NULL, 10) : 0;
        }
        if (body != NULL && len - (size_t)(body - buf) >= want) {
            return true;
        }
        if (len + 1 >= cap) {
            return false;
        }
        long n = (long)recv(s, buf + len, (int)(cap - 1 - len), 0);
        if (n <= 0) {
            return false;
        }
        len += (size_t)n;
        buf[len] = '\0';
    }
}

/* Waits until the client closes the connection. */
static bool client_closes(tsock s)
{
    char b[64];
    long n = 0;
    do {
        n = (long)recv(s, b, (int)sizeof b, 0);
    } while (n > 0);
    return n == 0;
}

/* Copies the value of header @p name ("\r\nName: ") of @p req into @p out ("" if absent). */
static void header_value(const char *req, const char *name, char *out, size_t cap)
{
    out[0] = '\0';
    const char *h = strstr(req, name);
    if (h == NULL) {
        return;
    }
    h += strlen(name);
    size_t n = strcspn(h, "\r");
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, h, n);
    out[n] = '\0';
}

static void reply(tsock s, int status, const char *headers, const char *type, const char *body)
{
    char head[2048];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d X\r\n%sContent-Type: %s\r\n", status, headers,
                     type);
    if (strcmp(type, "text/event-stream") != 0) {
        n += snprintf(head + n, sizeof head - (size_t)n, "Content-Length: %lu\r\n",
                      (unsigned long)strlen(body));
    }
    n += snprintf(head + n, sizeof head - (size_t)n, "Connection: close\r\n\r\n");
    (void)send(s, head, n, 0);
    (void)send(s, body, (int)strlen(body), 0);
}

static void serve_fake(void *arg)
{
    fake *f = arg;
    static char asked[16384];
    char body[512];
    char id[32];
    char call_id[32] = "";
    char initial[1024];
    tsock held[128];
    size_t nheld = 0;
    int polled = 0;
    int streams = 0; /* listen streams sent */
    while (!atomic_load(&f->stop)) {
        tsock s = accept(f->listener, NULL, NULL);
        if (s == TBAD) {
            break;
        }
        if (atomic_load(&f->stop) || !read_request(s, f->req, sizeof f->req)) {
            tclose(s);
            continue;
        }
        if (f->long_sid != NULL && strstr(f->req, f->long_sid) != NULL) {
            atomic_fetch_add(&f->long_ids, 1);
        }
        if (f->asks != 0 && strncmp(f->req, "POST ", 5) == 0 &&
            strstr(f->req, "\"method\"") == NULL && nheld < sizeof held / sizeof held[0]) {
            held[nheld++] = s; /* an answer to a ping: never acknowledged */
            atomic_fetch_add(&f->answers, 1);
            continue;
        }
        /* The JSON-RPC id, as written: the server echoes it. */
        id[0] = '\0';
        const char *ip = strstr(f->req, "\"id\":");
        if (ip != NULL) {
            ip += 5;
            size_t n = strcspn(ip, ",}");
            if (n < sizeof id) {
                memcpy(id, ip, n);
                id[n] = '\0';
            }
        }
        char sid[64];
        header_value(f->req, "\r\nMcp-Session-Id: ", sid, sizeof sid);
        bool stale = atomic_load(&f->expired) && strcmp(sid, "s1") == 0;
        if (strncmp(f->req, "GET ", 4) == 0) {
            header_value(f->req, "\r\nLast-Event-ID: ", f->last_event_id, sizeof f->last_event_id);
            if (f->call_stream != NULL && f->last_event_id[0] != '\0') {
                int i = atomic_load(&f->resumed);
                i = i < f->resume_count ? i : f->resume_count - 1;
                (void)snprintf(body, sizeof body,
                               "id: end\ndata: {\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n\n",
                               call_id);
                atomic_fetch_add(&f->resumed, 1);
                if (f->resume_status != 0) {
                    reply(s, f->resume_status, "", "text/plain", "");
                } else {
                    reply(s, 200, "", "text/event-stream",
                          f->resumes[i] != NULL ? f->resumes[i] : body);
                }
                tclose(s);
                continue;
            }
            if (f->polls != 0 && f->last_event_id[0] != '\0') {
                /* The call's stream, continued: no message until the last one. */
                polled++;
                if (polled < f->polls) {
                    (void)snprintf(body, sizeof body,
                                   f->chatty ? "id: p%d\nretry: 0\ndata: " NOTE "\n\n"
                                             : "id: p%d\nretry: 1\ndata:\n\n",
                                   polled);
                } else {
                    (void)snprintf(
                        body, sizeof body,
                        "id: end\ndata: {\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n\n",
                        call_id);
                }
                reply(s, 200, "", "text/event-stream", body);
                tclose(s);
                continue;
            }
            long long now = (long long)kamak__mono_ms();
            atomic_store(&f->get_gap, now - atomic_exchange(&f->last_get, now));
            /* Counted before the reply, so a test that has its answer sees the count. */
            if (atomic_fetch_add(&f->gets, 1) + 1 == f->bad_get) {
                if (f->bad_status == 404) {
                    atomic_store(&f->expired, 1);
                }
                reply(s, f->bad_status, "", "text/plain", "");
            } else if (f->listen_status != 0) {
                reply(s, f->listen_status, "", "text/plain", "");
            } else if (f->empty_listen) {
                reply(s, 200, "", "text/event-stream", "retry: 1\n\n");
            } else if (f->asks != 0 && streams == 0) {
                streams++;
                asked[0] = '\0';
                size_t n = 0;
                for (int i = 0; i < f->asks && n < sizeof asked; i++) {
                    n += (size_t)snprintf(
                        asked + n, sizeof asked - n,
                        "data: {\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"ping\"}\n\n", 1000 + i);
                }
                reply(s, 200, "", "text/event-stream", asked);
            } else if (streams < f->listen_streams) {
                streams++;
                if (f->retry_once && streams > 1) {
                    (void)snprintf(body, sizeof body, "id: abc\ndata: " NOTE "\n\n");
                } else {
                    (void)snprintf(body, sizeof body, "id: abc\nretry: %d\ndata: " NOTE "\n\n",
                                   f->retry_ms != 0 ? f->retry_ms : 1);
                }
                reply(s, 200, "", "text/event-stream", body);
            } else {
                reply(s, 405, "", "text/plain", "");
            }
        } else if (strncmp(f->req, "DELETE ", 7) == 0) {
            reply(s, 200, "", "text/plain", "");
        } else if (strstr(f->req, "\"method\":\"initialize\"") != NULL) {
            (void)snprintf(body, sizeof body,
                           "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":"
                           "\"2025-11-25\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{"
                           "\"name\":\"fake\",\"version\":\"1\"}}}",
                           id);
            (void)snprintf(initial, sizeof initial, "Mcp-Session-Id: %s\r\n",
                           atomic_fetch_add(&f->inits, 1) != 0 ? "s2"
                           : f->long_sid != NULL               ? f->long_sid
                                                               : "s1");
            reply(s, 200, initial, "application/json", body);
        } else if (f->strict && (sid[0] == '\0' || stale)) {
            reply(s, stale ? 404 : 400, "", "text/plain", "");
        } else if (f->break_call && strstr(f->req, "\"method\":\"tools/call\"") != NULL) {
            atomic_store(&f->armed, 1);
            reply(s, 200, "", "text/event-stream", "id: e1\nretry: 1\ndata: " NOTE "\n\n");
        } else if (f->call_stream != NULL && strstr(f->req, "\"method\":\"tools/call\"") != NULL) {
            memcpy(call_id, id, sizeof call_id);
            reply(s, 200, "", "text/event-stream", f->call_stream);
        } else if (f->polls != 0 && strstr(f->req, "\"method\":\"tools/call\"") != NULL) {
            memcpy(call_id, id, sizeof call_id);
            reply(s, 200, "", "text/event-stream", "id: p0\nretry: 1\ndata:\n\n");
        } else if (f->keep_open && strstr(f->req, "\"method\":\"tools/call\"") != NULL) {
            (void)snprintf(body, sizeof body,
                           "data: {\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\n\n", id);
            reply(s, 200, "", "text/event-stream", body);
            if (client_closes(s)) {
                atomic_store(&f->closed, 1);
            }
        } else if (id[0] != '\0') {
            (void)snprintf(body, sizeof body, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}", id);
            reply(s, 200, "", "application/json", body);
        } else {
            reply(s, 202, "", "text/plain", "");
        }
        tclose(s);
    }
    for (size_t i = 0; i < nheld; i++) {
        tclose(held[i]);
    }
}

/* The scripted server, listening; its settings (see struct fake) come before fake_run(). */
static fake *fake_init(void)
{
    fake *f = &g_fake;
    memset(f, 0, sizeof *f);
#  if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return NULL;
    }
#  endif
    f->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (f->listener == TBAD) {
        return NULL;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (bind(f->listener, (struct sockaddr *)&a, sizeof a) != 0 || listen(f->listener, 128) != 0 ||
        getsockname(f->listener, (struct sockaddr *)&a, &len) != 0) {
        tclose(f->listener);
        return NULL;
    }
    f->port = ntohs(a.sin_port);
    return f;
}

static bool fake_run(fake *f)
{
    if (kamak__thread_create(&f->th, serve_fake, f) != KAMAK_OK) {
        tclose(f->listener);
        return false;
    }
    return true;
}

static fake *fake_start_with(int listen_streams, bool break_call, int bad_get, int bad_status,
                             int retry_ms, bool strict)
{
    fake *f = fake_init();
    if (f == NULL) {
        return NULL;
    }
    f->listen_streams = listen_streams;
    f->break_call = break_call;
    f->bad_get = bad_get;
    f->bad_status = bad_status;
    f->retry_ms = retry_ms;
    f->strict = strict;
    return fake_run(f) ? f : NULL;
}

static fake *fake_start(int listen_streams, bool break_call)
{
    return fake_start_with(listen_streams, break_call, 0, 0, 0, false);
}

static void fake_stop(fake *f)
{
    atomic_store(&f->stop, 1);
    /* Wake the accept() so that it sees the stop flag. */
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s != TBAD) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(f->port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)connect(s, (struct sockaddr *)&a, sizeof a);
        tclose(s);
    }
    kamak__thread_join(&f->th);
    tclose(f->listener);
#  if defined(_WIN32)
    WSACleanup();
#  endif
}

/* configure: once the broken stream was sent, the next transfer cannot be added to the
   transport's multi handle (it already belongs to another one), so it fails to start. */
static void configure_fail(void *user, void *easy)
{
    fake *f = user;
    if (atomic_exchange(&f->armed, 0) != 0) {
        (void)curl_multi_add_handle(f->other, easy);
        f->failed_adds++;
    }
}

/* @p alloc: the transport's allocator. NULL if out of memory. */
static kamak_client *fake_client_alloc(fake *f, uint32_t connect_timeout_ms, bool fail_armed,
                                       const kamak_allocator *alloc)
{
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp", (unsigned)f->port);
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.connect_timeout_ms = connect_timeout_ms;
    if (fail_armed) {
        ho.configure = configure_fail;
        ho.user = f;
    }
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak__http_client_transport_create(&ho, alloc, &tr) != KAMAK_OK) {
        return NULL;
    }
    static const kamak_str legacy[] = {
        {KAMAK_PROTOCOL_2025_11_25, sizeof KAMAK_PROTOCOL_2025_11_25 - 1}};
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("http-test");
    o.info.version = KAMAK_STR("1");
    o.request_timeout_ms = 5000;
    o.versions = legacy;
    o.version_count = 1;
    kamak_client *c = NULL;
    return kamak_client_create(&o, &tr, &c) == KAMAK_OK ? c : NULL;
}

static kamak_client *fake_client(fake *f, uint32_t connect_timeout_ms, bool fail_armed)
{
    return fake_client_alloc(f, connect_timeout_ms, fail_armed, kamak_allocator_default());
}

UTEST(http_client, session_stream_resumes_after_last_event_id)
{
    fake *f = fake_start(1, false);
    ASSERT_TRUE(f != NULL);
    /* The largest connect timeout: on Windows it must not wrap to a negative long. */
    kamak_client *c = fake_client(f, UINT32_MAX, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    /* The session's stream ends cleanly after event "abc": the client reconnects from it. */
    for (int i = 0; i < 400 && atomic_load(&f->gets) < 2; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_EQ(2, atomic_load(&f->gets));
    EXPECT_STREQ("abc", f->last_event_id);
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, a_refused_session_stream_resume_opens_a_new_stream)
{
    /* The stream ends after event "abc"; the GET resuming from it gets a 400. */
    fake *f = fake_start_with(1, false, 2, 400, 0, false);
    ASSERT_TRUE(f != NULL);
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    for (int i = 0; i < 400 && atomic_load(&f->gets) < 2; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_STREQ("abc", f->last_event_id);
    /* The next GET opens a new stream: no Last-Event-ID. */
    for (int i = 0; i < 1000 && atomic_load(&f->gets) < 3; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_EQ(3, atomic_load(&f->gets));
    EXPECT_STREQ("", f->last_event_id);
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, session_404_on_the_stream_starts_a_new_session)
{
    /* A stream that ends, then the session expires: the GET that reopens it gets a 404. */
    fake *f = fake_start_with(1, false, 2, 404, 200, true);
    ASSERT_TRUE(f != NULL);
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    EXPECT_EQ(0, atomic_load(&f->expired)); /* the first ping ran on s1 */
    for (int i = 0; i < 400 && atomic_load(&f->gets) < 2; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_EQ(1, atomic_load(&f->expired));
    for (int i = 0; i < 20; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5)); /* the client sees the 404 */
    }
    /* The next request still names s1, gets its 404 and runs on a new session. */
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    EXPECT_EQ(2, atomic_load(&f->inits));
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, failed_session_stream_is_opened_again)
{
    fake *f = fake_start_with(1, false, 1, 500, 0, false); /* a transient failure, then a stream */
    ASSERT_TRUE(f != NULL);
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    for (int i = 0; i < 1000 && atomic_load(&f->gets) < 2; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_GE(atomic_load(&f->gets), 2);
    kamak_client_destroy(c);
    fake_stop(f);
}

/* One request that succeeds. */
static bool ping_ok(kamak_client *c)
{
    kamak_client_request *rq = NULL;
    if (kamak_client_ping(c, NULL, &rq) != KAMAK_OK) {
        return false;
    }
    kamak_status st = kamak_client_wait(rq);
    kamak_client_request_free(rq);
    return st == KAMAK_OK;
}

UTEST(http_client, a_session_stream_that_cannot_start_is_tried_again)
{
    fake *f = fake_start_with(2, false, 0, 0, 400, false);
    ASSERT_TRUE(f != NULL);
    f->other = curl_multi_init();
    ASSERT_TRUE(f->other != NULL);
    kamak_client *c = fake_client(f, 2000, true);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    for (int i = 0; i < 400 && atomic_load(&f->gets) < 1; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    atomic_store(&f->armed, 1); /* the next transfer is the GET that opens it again */
    for (int i = 0; i < 1000 && atomic_load(&f->gets) < 2; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_EQ(1, f->failed_adds);
    EXPECT_EQ(2, atomic_load(&f->gets));
    kamak_client_destroy(c);
    fake_stop(f);
    (void)curl_multi_cleanup(f->other);
}

UTEST(http_client, an_empty_session_stream_is_not_opened_in_a_loop)
{
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->empty_listen = true;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    /* The server asks for a reconnection after 1 ms, but its streams end at once and empty. */
    uint64_t until = kamak__os_mono_ms() + 700;
    while (kamak__os_mono_ms() < until) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 20));
    }
    EXPECT_GE(atomic_load(&f->gets), 1);
    EXPECT_LE(atomic_load(&f->gets), 2);
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, a_server_may_have_the_client_poll_for_a_response)
{
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->polls = 20; /* more than the resumptions allowed without progress */
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_STREQ("p19", f->last_event_id);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    fake_stop(f);
}

/* A stream that goes on in many short pieces is followed, but not as fast as the server likes. */
UTEST(http_client, resumptions_after_a_message_are_paced)
{
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->polls = 7;
    f->chatty = true;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    kamak_client_request *rq = NULL;
    uint64_t start = kamak__mono_ms();
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("t"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_GE(kamak__mono_ms() - start, (uint64_t)550); /* 6 of the 7 follow a message */
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    fake_stop(f);
}

/* The time a server asked for holds until it asks for another one. */
UTEST(http_client, the_retry_time_outlives_a_reconnection)
{
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->listen_streams = 2;
    f->retry_ms = 1500; /* the default is 1000 */
    f->retry_once = true;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    for (int i = 0; i < 2000 && atomic_load(&f->gets) < 3; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_EQ(3, atomic_load(&f->gets));
    EXPECT_GE(atomic_load(&f->get_gap), 1400);
    EXPECT_STREQ("abc", f->last_event_id);
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, a_stream_left_open_after_its_response_is_closed)
{
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->keep_open = true;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    uint64_t start = kamak__os_mono_ms();
    while (atomic_load(&f->closed) == 0 && kamak__os_mono_ms() - start < 5000) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
        sleep_ms(1); /* without a stream, poll has nothing to wait for */
    }
    EXPECT_EQ(1, atomic_load(&f->closed));
    EXPECT_GE(kamak__os_mono_ms() - start, (uint64_t)300); /* it had time to end by itself */
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, unacknowledged_answers_are_bounded)
{
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->asks = 100;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    uint64_t until = kamak__os_mono_ms() + 10000;
    while (kamak__os_mono_ms() < until && atomic_load(&f->answers) < 60) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    until = kamak__os_mono_ms() + 100;
    while (kamak__os_mono_ms() < until) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_GE(atomic_load(&f->answers), 60); /* other POSTs, such as initialized, count too */
    EXPECT_LE(atomic_load(&f->answers), 64);
    EXPECT_TRUE(ping_ok(c)); /* the client still works */
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, a_session_id_of_any_length_is_kept)
{
    static char sid[1001];
    memset(sid, 'x', sizeof sid - 1);
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->long_sid = sid;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    EXPECT_GE(atomic_load(&f->long_ids), 2); /* initialized and ping */
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, a_404_to_a_notification_keeps_the_session_id)
{
    fake *f = fake_start_with(0, false, 0, 0, 0, true);
    ASSERT_TRUE(f != NULL);
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    atomic_store(&f->expired, 1);
    /* Cancelled at once: the request is dropped, and its notifications/cancelled gets a 404. */
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    kamak_client_request_cancel(rq);
    kamak_client_request_free(rq);
    for (int i = 0; i < 20; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    /* Without the id, the next request would get a 400 rather than the 404 that says why. */
    EXPECT_TRUE(ping_ok(c));
    EXPECT_EQ(2, atomic_load(&f->inits));
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, failed_resume_ends_its_exchange)
{
    fake *f = fake_start(0, true);
    ASSERT_TRUE(f != NULL);
    f->other = curl_multi_init();
    ASSERT_TRUE(f->other != NULL);
    kamak_client *c = fake_client(f, 2000, true);
    ASSERT_TRUE(c != NULL);
    /* The call's stream breaks after event "e1"; its resumption cannot start, which ends the
       call at once (not at its timeout). */
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    EXPECT_EQ(1, f->failed_adds);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    fake_stop(f);
    (void)curl_multi_cleanup(f->other);
}

/* ---- The pace of reconnections, and memory running out ----------------------------------- */

/* Polls until no transfer runs any more and @p count has reached @p want, so that the client only
   waits for a timer. Returns the milliseconds until it is due, or -1. */
static int wait_for_timer(kamak_client *c, const atomic_int *count, int want)
{
    uint64_t until = kamak__os_mono_ms() + 10000;
    while (kamak__os_mono_ms() < until) {
        if (kamak_client_poll(c, 5) != KAMAK_OK) {
            return -1;
        }
        kamak_poll_fd fds[8];
        size_t n = 0;
        int wait = 0;
        if (kamak_client_poll_fds(c, fds, 8, &n, &wait) != KAMAK_OK) {
            return -1;
        }
        if (atomic_load(count) >= want && n == 0 && wait > 0) {
            return wait;
        }
    }
    return -1;
}

/* Starts a call on the scripted server; the test ends it. */
static kamak_client_request *call_x(kamak_client *c)
{
    kamak_client_request *rq = NULL;
    return kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &rq) == KAMAK_OK ? rq
                                                                                           : NULL;
}

UTEST(http_client, a_resumption_waits_as_long_as_the_server_asked)
{
    /* The resumed stream asks for a longer time than the first one. */
    static const char *const resumes[] = {"id: b\nretry: 3000\ndata: " NOTE "\n\n"};
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->call_stream = "id: a\nretry: 300\ndata: " NOTE "\n\n";
    f->resumes = resumes;
    f->resume_count = 1;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    uint64_t start = kamak__os_mono_ms();
    kamak_client_request *rq = call_x(c);
    ASSERT_TRUE(rq != NULL);
    int wait = wait_for_timer(c, &f->resumed, 1);
    EXPECT_GE(kamak__os_mono_ms() - start, (uint64_t)300);
    EXPECT_GT(wait, 1000); /* neither the time asked for before nor the default */
    EXPECT_LE(wait, 3000);
    EXPECT_STREQ("a", f->last_event_id);
    /* A request cancelled meanwhile is not resumed. */
    kamak_client_request_cancel(rq);
    kamak_client_request_free(rq);
    EXPECT_TRUE(ping_ok(c));
    EXPECT_EQ(1, atomic_load(&f->resumed));
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, a_resumption_keeps_the_time_asked_for_before)
{
    static const char *const resumes[] = {"id: b\ndata: " NOTE "\n\n"}; /* no `retry` */
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->call_stream = "id: a\nretry: 200\ndata: " NOTE "\n\n";
    f->resumes = resumes;
    f->resume_count = 1;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    kamak_client_request *rq = call_x(c);
    ASSERT_TRUE(rq != NULL);
    int wait = wait_for_timer(c, &f->resumed, 1);
    EXPECT_GT(wait, 0);
    EXPECT_LE(wait, 200); /* not the default */
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, a_resumption_waits_a_second_by_default)
{
    static const char *const resumes[] = {NULL};
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->call_stream = "id: a\ndata: " NOTE "\n\n";
    f->resumes = resumes;
    f->resume_count = 1;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    uint64_t start = kamak__os_mono_ms();
    kamak_client_request *rq = call_x(c);
    ASSERT_TRUE(rq != NULL);
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_GE(kamak__os_mono_ms() - start, (uint64_t)1000);
    EXPECT_EQ(1, atomic_load(&f->resumed));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, resumptions_without_progress_are_bounded)
{
    static const char *const resumes[] = {"retry: 1\n\n"}; /* neither a message nor an id */
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->call_stream = "id: a\nretry: 1\ndata: " NOTE "\n\n";
    f->resumes = resumes;
    f->resume_count = 1;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    kamak_client_request *rq = call_x(c);
    ASSERT_TRUE(rq != NULL);
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    EXPECT_EQ(17, atomic_load(&f->resumed)); /* the first one follows a message */
    EXPECT_STREQ("a", f->last_event_id);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
    fake_stop(f);
}

UTEST(http_client, a_refused_resumption_ends_its_request)
{
    static const int statuses[] = {400, 405, 500};
    static const char *const resumes[] = {NULL};
    for (size_t i = 0; i < sizeof statuses / sizeof statuses[0]; i++) {
        fake *f = fake_init();
        ASSERT_TRUE(f != NULL);
        f->call_stream = "id: a\nretry: 1\ndata: " NOTE "\n\n";
        f->resumes = resumes;
        f->resume_count = 1;
        f->resume_status = statuses[i];
        ASSERT_TRUE(fake_run(f));
        kamak_client *c = fake_client(f, 2000, false);
        ASSERT_TRUE(c != NULL);
        ASSERT_TRUE(ping_ok(c));
        kamak_client_request *rq = call_x(c);
        ASSERT_TRUE(rq != NULL);
        EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
        EXPECT_EQ(1, atomic_load(&f->resumed));
        kamak_client_request_free(rq);
        EXPECT_TRUE(ping_ok(c)); /* the session goes on */
        kamak_client_destroy(c);
        fake_stop(f);
    }
}

UTEST(http_client, a_failing_session_stream_is_tried_less_and_less_often)
{
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->listen_status = 503;
    ASSERT_TRUE(fake_run(f));
    kamak_client *c = fake_client(f, 2000, false);
    ASSERT_TRUE(c != NULL);
    ASSERT_TRUE(ping_ok(c));
    int first = wait_for_timer(c, &f->gets, 1);
    EXPECT_GT(first, 0);
    EXPECT_LE(first, 1000);
    int second = wait_for_timer(c, &f->gets, 2);
    EXPECT_GE(atomic_load(&f->get_gap), 950);
    EXPECT_GT(second, 1000);
    EXPECT_LE(second, 2000);
    kamak_client_destroy(c);
    fake_stop(f);
}

/*
 * Fails each allocation of the transport in turn, from its creation or, with @p warm, from the
 * first one after a successful request: the request succeeds or runs out of memory, at once, and
 * nothing leaks.
 */
static void sweep_oom(int *utest_result, bool warm, bool call)
{
    static const char *const resumes[] = {NULL};
    fake *f = fake_init();
    ASSERT_TRUE(f != NULL);
    f->call_stream = "id: a\nretry: 1\ndata: " NOTE "\n\n";
    f->resumes = resumes;
    f->resume_count = 1;
    ASSERT_TRUE(fake_run(f));
    bool passed = false;
    long n = 0;
    for (; n < 500 && !passed; n++) {
        test_alloc ta;
        test_alloc_init(&ta, warm ? -1 : n);
        kamak_status st = KAMAK_ERR_NO_MEMORY;
        kamak_client *c = fake_client_alloc(f, 2000, false, &ta.base);
        if (c != NULL) {
            if (warm) {
                ASSERT_TRUE(ping_ok(c));
                ta.fail_at = ta.calls + n;
            }
            uint64_t start = kamak__os_mono_ms();
            kamak_client_request *rq = NULL;
            st = call ? kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &rq)
                      : kamak_client_ping(c, NULL, &rq);
            if (st == KAMAK_OK) {
                st = kamak_client_wait(rq);
                kamak_client_request_free(rq);
            }
            EXPECT_LT(kamak__os_mono_ms() - start, (uint64_t)4000); /* no lost request timed out */
            passed = ta.failures == 0;
            kamak_client_destroy(c);
        }
        EXPECT_TRUE(st == KAMAK_OK || (st == KAMAK_ERR_NO_MEMORY && ta.failures != 0));
        EXPECT_EQ(0, (int)ta.live);
    }
    EXPECT_TRUE(passed);
    EXPECT_GT(n, 10);
    fake_stop(f);
}

UTEST(http_client, a_new_session_survives_running_out_of_memory)
{
    sweep_oom(utest_result, false, false);
}

UTEST(http_client, a_resumed_call_survives_running_out_of_memory)
{
    sweep_oom(utest_result, true, true);
}

#  if !defined(_WIN32)
/* ---- A TCP proxy that cuts a response stream after its first event ---------------------- */

typedef struct proxy {
    int listener;
    uint16_t port;
    uint16_t upstream;
    kamak__thread th;
    atomic_int stop;
    atomic_int armed; /* cut the next connection whose response carries an event id */
    atomic_int cuts;
    atomic_int resumes; /* requests with Last-Event-ID */
} proxy;

static bool send_all(int fd, const char *p, size_t n)
{
    while (n != 0) {
        ssize_t k = send(fd, p, n, 0);
        if (k <= 0) {
            return false;
        }
        p += k;
        n -= (size_t)k;
    }
    return true;
}

static bool has_bytes(const char *p, size_t n, const char *what)
{
    size_t k = strlen(what);
    for (size_t i = 0; i + k <= n; i++) {
        if (memcmp(p + i, what, k) == 0) {
            return true;
        }
    }
    return false;
}

/* An event with an id and a message; not the one a stream may begin with, which has only an id. */
static bool has_event_id(const char *p, size_t n)
{
    return has_bytes(p, n, "\nid: ") && has_bytes(p, n, "\"jsonrpc\"");
}

static int connect_upstream(uint16_t port)
{
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s >= 0 && connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        close(s);
        s = -1;
    }
    return s;
}

static void run_proxy(void *arg)
{
    proxy *p = arg;
    enum { MAXC = 8 };
    int down[MAXC];
    int up[MAXC];
    size_t n = 0;
    static char buf[65536];
    while (!atomic_load(&p->stop)) {
        struct pollfd f[1 + 2 * MAXC];
        size_t k = 0;
        f[k++] = (struct pollfd){p->listener, POLLIN, 0};
        for (size_t i = 0; i < n; i++) {
            f[k++] = (struct pollfd){down[i], POLLIN, 0};
            f[k++] = (struct pollfd){up[i], POLLIN, 0};
        }
        if (poll(f, (nfds_t)k, 20) <= 0) {
            continue;
        }
        bool drop[MAXC] = {false};
        for (size_t i = 0; i < n; i++) {
            if ((f[1 + 2 * i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                ssize_t m = recv(down[i], buf, sizeof buf, 0);
                drop[i] = m <= 0 || !send_all(up[i], buf, (size_t)m);
                if (!drop[i] && has_bytes(buf, (size_t)m, "Last-Event-ID:")) {
                    atomic_fetch_add(&p->resumes, 1);
                }
            }
            if (!drop[i] && (f[2 + 2 * i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                ssize_t m = recv(up[i], buf, sizeof buf, 0);
                drop[i] = m <= 0 || !send_all(down[i], buf, (size_t)m);
                if (!drop[i] && has_event_id(buf, (size_t)m) && atomic_exchange(&p->armed, 0)) {
                    drop[i] = true; /* the client sees its stream break after this event */
                    atomic_fetch_add(&p->cuts, 1);
                }
            }
        }
        size_t w = 0;
        for (size_t i = 0; i < n; i++) {
            if (drop[i]) {
                close(down[i]);
                close(up[i]);
            } else {
                down[w] = down[i];
                up[w] = up[i];
                w++;
            }
        }
        n = w;
        if ((f[0].revents & POLLIN) != 0) {
            int d = accept(p->listener, NULL, NULL);
            int u = d >= 0 ? connect_upstream(p->upstream) : -1;
            if (u >= 0 && n < MAXC) {
                down[n] = d;
                up[n] = u;
                n++;
            } else {
                if (d >= 0) {
                    close(d);
                }
                if (u >= 0) {
                    close(u);
                }
            }
        }
    }
    for (size_t i = 0; i < n; i++) {
        close(down[i]);
        close(up[i]);
    }
}

static bool proxy_start(proxy *p, uint16_t upstream)
{
    memset(p, 0, sizeof *p);
    p->upstream = upstream;
    p->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (p->listener < 0 || bind(p->listener, (struct sockaddr *)&a, sizeof a) != 0 ||
        listen(p->listener, 8) != 0 || getsockname(p->listener, (struct sockaddr *)&a, &len) != 0) {
        return false;
    }
    p->port = ntohs(a.sin_port);
    return kamak__thread_create(&p->th, run_proxy, p) == KAMAK_OK;
}

static void proxy_stop(proxy *p)
{
    atomic_store(&p->stop, 1);
    kamak__thread_join(&p->th);
    close(p->listener);
}

/* Progress, a pause (in which the stream breaks), more progress, then the result. */
static kamak_status h_steps(kamak_call *call, void *user)
{
    (void)user;
    kamak_status st = kamak_call_progress(call, 1, 2, KAMAK_STR("first"));
    sleep_ms(300);
    if (st == KAMAK_OK) {
        st = kamak_call_progress(call, 2, 2, KAMAK_STR("second"));
    }
    return st == KAMAK_OK ? kamak_call_add_text(call, KAMAK_STR("steps done")) : st;
}

UTEST(http_client, a_broken_stream_is_resumed_from_the_servers_replay)
{
    kamak_server_options sopt = KAMAK_SERVER_OPTIONS_INIT;
    sopt.info.name = KAMAK_STR("srv");
    sopt.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&sopt, &srv));
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("steps");
    t.fn = h_steps;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_http_endpoint_options ao = KAMAK_HTTP_ENDPOINT_OPTIONS_INIT;
    ao.sse_replay_bytes = 65536;
    kamak_http_server_options so = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    so.workers = 2;
    so.http = &ao;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &so, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));
    proxy px;
    ASSERT_TRUE(proxy_start(&px, kamak_http_server_port(hs)));
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp", (unsigned)px.port);

    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.connect_timeout_ms = 2000;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_http_client_transport_create(&ho, &tr));
    static const kamak_str legacy[] = {
        {KAMAK_PROTOCOL_2025_11_25, sizeof KAMAK_PROTOCOL_2025_11_25 - 1}};
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("http-test");
    o.info.version = KAMAK_STR("1");
    o.request_timeout_ms = 10000;
    o.versions = legacy;
    o.version_count = 1;
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq)); /* initialize the session first */
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);

    /* The stream breaks after the first progress event; the client resumes with
       Last-Event-ID, and the server replays the rest. */
    atomic_store(&px.armed, 1);
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.on_progress = on_progress;
    g_progress = 0;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("steps"), KAMAK_STR(""), &ro, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "steps done"));
    EXPECT_EQ(2, g_progress);
    EXPECT_EQ(1, atomic_load(&px.cuts));
    kamak_client_request_free(rq);

    kamak_client_destroy(c);
    proxy_stop(&px);
    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}

/* Adds or removes the tool "late": a tools/list_changed on the session's stream. */
static bool toggle_tool(kamak_server *srv)
{
    if (kamak_server_remove_tool(srv, KAMAK_STR("late")) == KAMAK_OK) {
        return true;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("late");
    t.fn = h_plain;
    return kamak_server_add_tool(srv, &t) == KAMAK_OK;
}

UTEST(http_client, a_broken_session_stream_is_resumed_from_the_servers_replay)
{
    kamak_server_options sopt = KAMAK_SERVER_OPTIONS_INIT;
    sopt.info.name = KAMAK_STR("srv");
    sopt.info.version = KAMAK_STR("1");
    sopt.list_changed = KAMAK_LIST_TOOLS;
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&sopt, &srv));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_http_endpoint_options ao = KAMAK_HTTP_ENDPOINT_OPTIONS_INIT;
    ao.sse_replay_bytes = 65536;
    kamak_http_server_options so = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    so.workers = 2;
    so.http = &ao;
    kamak_http_server *hs = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_http_server_create(srv, &so, &hs));
    kamak__thread th;
    ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, run_server, hs));
    proxy px;
    ASSERT_TRUE(proxy_start(&px, kamak_http_server_port(hs)));
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp", (unsigned)px.port);

    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.connect_timeout_ms = 2000;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_http_client_transport_create(&ho, &tr));
    static const kamak_str legacy[] = {
        {KAMAK_PROTOCOL_2025_11_25, sizeof KAMAK_PROTOCOL_2025_11_25 - 1}};
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("http-test");
    o.info.version = KAMAK_STR("1");
    o.on_notification = on_note;
    o.request_timeout_ms = 10000;
    o.versions = legacy;
    o.version_count = 1;
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq)); /* the session, then its stream */
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);

    /* The stream breaks after its first event, and the next one is sent while the client
       is away: the client resumes with Last-Event-ID, and the server replays it. */
    g_notes = 0;
    atomic_store(&px.armed, 1);
    for (int i = 0; i < 400 && g_notes == 0; i++) {
        if (i % 100 == 20) {
            ASSERT_TRUE(toggle_tool(srv)); /* once the stream is up */
        }
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_EQ(1, g_notes);
    EXPECT_EQ(1, atomic_load(&px.cuts));
    sleep_ms(50);
    ASSERT_TRUE(toggle_tool(srv));
    for (int i = 0; i < 1000 && g_notes < 2; i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 5));
    }
    EXPECT_EQ(2, g_notes);
    EXPECT_GE(atomic_load(&px.resumes), 1);

    kamak_client_destroy(c);
    proxy_stop(&px);
    kamak_http_server_stop(hs);
    kamak__thread_join(&th);
    kamak_http_server_destroy(hs);
    kamak_server_destroy(srv);
}
#  endif

UTEST(http_client, errors)
{
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_http_client_options o = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&o, &tr)); /* no URL */
    o.url = "http://127.0.0.1:1/mcp";
    o.struct_size = (uint32_t)(sizeof o + 8); /* from a newer libkamak */
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_http_client_transport_create(&o, &tr));
    o.struct_size = (uint32_t)sizeof o;
    o.url = "ftp://127.0.0.1/mcp";
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&o, &tr));
    o.url = "http://127.0.0.1:1/mcp";
    const kamak_header bad[] = {{KAMAK_STR("X-Bad"), KAMAK_STR("a\r\nInjected: 1")}};
    o.headers = bad;
    o.header_count = 1;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&o, &tr));
    const kamak_header bad_name[] = {{KAMAK_STR("X:Bad"), KAMAK_STR("a")}};
    o.headers = bad_name;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&o, &tr));
    const kamak_header not_token[] = {{KAMAK_STR("X(Bad)"), KAMAK_STR("a")}}; /* not a token */
    o.headers = not_token;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&o, &tr));
    const kamak_header empty_name[] = {{KAMAK_STR(""), KAMAK_STR("a")}};
    o.headers = empty_name;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_http_client_transport_create(&o, &tr));

    /* Nothing listens on port 1: the request fails with an I/O error. */
    kamak_client *c = connect_to("http://127.0.0.1:1/mcp", NULL, 0);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

/* ---- A scripted HTTP+SSE (2024-11-05) server ----------------------------------------- */

typedef struct sfake {
    tsock listener;
    uint16_t port;
    kamak__thread th;
    atomic_int stop;
    const char *endpoint;   /* the endpoint event's data; NULL: "/messages?session=<n>" */
    bool no_endpoint;       /* the stream starts with a message event instead */
    bool drop_on_call;      /* tools/call: the stream closes instead of answering */
    tsock stream;           /* the current session's stream */
    int session;            /* streams opened */
    atomic_int gets;        /* GETs of /mcp */
    atomic_int kamak_posts; /* POSTs to /mcp (refused with 405) */
    atomic_int msg_posts;   /* POSTs to the endpoint */
    atomic_int stale;       /* POSTs naming an old session (404) */
    atomic_int session_id;  /* POSTs that carried Mcp-Session-Id */
    char req[16384];
} sfake;

static sfake g_sfake;

static void ssend(tsock s, const char *data)
{
#  if defined(MSG_NOSIGNAL)
    (void)send(s, data, (int)strlen(data), MSG_NOSIGNAL);
#  else
    (void)send(s, data, (int)strlen(data), 0);
#  endif
}

static void sfake_event(sfake *f, const char *event, const char *data)
{
    char buf[1024];
    (void)snprintf(buf, sizeof buf, "event: %s\ndata: %s\n\n", event, data);
    ssend(f->stream, buf);
}

static void sfake_answer(sfake *f, const char *id)
{
    char body[512];
    const char *result = "{}";
    if (strstr(f->req, "\"method\":\"initialize\"") != NULL) {
        result = "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},"
                 "\"serverInfo\":{\"name\":\"old\",\"version\":\"1\"}}";
    } else if (strstr(f->req, "\"method\":\"tools/list\"") != NULL) {
        result = "{\"tools\":[{\"name\":\"x\",\"inputSchema\":{\"type\":\"object\"}}]}";
    } else if (strstr(f->req, "\"method\":\"tools/call\"") != NULL) {
        result = "{\"content\":[{\"type\":\"text\",\"text\":\"done\"}]}";
    }
    (void)snprintf(body, sizeof body, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":%s}", id, result);
    sfake_event(f, "message", body);
}

static void serve_sfake(void *arg)
{
    sfake *f = arg;
    char id[32];
    char path[64];
    while (!atomic_load(&f->stop)) {
        tsock s = accept(f->listener, NULL, NULL);
        if (s == TBAD) {
            break;
        }
#  if defined(SO_NOSIGPIPE)
        int one = 1;
        (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#  endif
        if (atomic_load(&f->stop) || !read_request(s, f->req, sizeof f->req)) {
            tclose(s);
            continue;
        }
        id[0] = '\0';
        const char *ip = strstr(f->req, "\"id\":");
        if (ip != NULL) {
            ip += 5;
            size_t n = strcspn(ip, ",}");
            if (n < sizeof id) {
                memcpy(id, ip, n);
                id[n] = '\0';
            }
        }
        if (strstr(f->req, "\r\nMcp-Session-Id: ") != NULL) {
            atomic_fetch_add(&f->session_id, 1);
        }
        if (strncmp(f->req, "GET /mcp ", 9) == 0) {
            if (f->stream != TBAD) {
                tclose(f->stream); /* a new session */
            }
            f->stream = s;
            f->session++;
            atomic_fetch_add(&f->gets, 1); /* before the endpoint event the client acts on */
            ssend(s, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                     "Cache-Control: no-cache\r\n\r\n");
            if (f->no_endpoint) {
                sfake_event(f, "message", NOTE);
            } else if (f->endpoint != NULL) {
                sfake_event(f, "endpoint", f->endpoint);
            } else {
                (void)snprintf(path, sizeof path, "/messages?session=%d", f->session);
                sfake_event(f, "endpoint", path);
            }
            continue; /* kept open */
        }
        if (strncmp(f->req, "POST /mcp ", 10) == 0) {
            atomic_fetch_add(&f->kamak_posts, 1);
            reply(s, 405, "", "text/plain", "");
            tclose(s);
            continue;
        }
        (void)snprintf(path, sizeof path, "POST /messages?session=%d ", f->session);
        if (strncmp(f->req, path, strlen(path)) != 0 || f->stream == TBAD) {
            atomic_fetch_add(&f->stale, 1);
            reply(s, 404, "", "text/plain", "");
            tclose(s);
            continue;
        }
        atomic_fetch_add(&f->msg_posts, 1);
        reply(s, 202, "", "text/plain", "Accepted");
        tclose(s);
        if (f->drop_on_call && strstr(f->req, "\"method\":\"tools/call\"") != NULL) {
            tclose(f->stream); /* the session ends with a call waiting for its answer */
            f->stream = TBAD;
        } else if (id[0] != '\0') {
            sfake_answer(f, id);
        }
    }
    if (f->stream != TBAD) {
        tclose(f->stream);
    }
}

static sfake *sfake_start(void)
{
    sfake *f = &g_sfake;
    memset(f, 0, sizeof *f);
    f->stream = TBAD;
#  if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return NULL;
    }
#  endif
    f->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (f->listener == TBAD) {
        return NULL;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof a;
    if (bind(f->listener, (struct sockaddr *)&a, sizeof a) != 0 || listen(f->listener, 8) != 0 ||
        getsockname(f->listener, (struct sockaddr *)&a, &len) != 0) {
        tclose(f->listener);
        return NULL;
    }
    f->port = ntohs(a.sin_port);
    return f;
}

static bool sfake_run(sfake *f)
{
    if (kamak__thread_create(&f->th, serve_sfake, f) != KAMAK_OK) {
        tclose(f->listener);
        return false;
    }
    return true;
}

static void sfake_stop(sfake *f)
{
    atomic_store(&f->stop, 1);
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s != TBAD) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(f->port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)connect(s, (struct sockaddr *)&a, sizeof a);
        tclose(s);
    }
    kamak__thread_join(&f->th);
    tclose(f->listener);
#  if defined(_WIN32)
    WSACleanup();
#  endif
}

static int g_deprecated;
static char g_deprecation_detail[256];

static void on_deprecated(void *user, kamak_deprecation feature, kamak_str detail)
{
    (void)user;
    g_deprecated = (int)feature;
    size_t n =
        detail.len < sizeof g_deprecation_detail - 1 ? detail.len : sizeof g_deprecation_detail - 1;
    memcpy(g_deprecation_detail, detail.ptr, n);
    g_deprecation_detail[n] = '\0';
}

/* A client with the default (dual-era) versions: it probes, initializes, then falls back. */
static kamak_client *sfake_client(sfake *f)
{
    char url[64];
    (void)snprintf(url, sizeof url, "http://127.0.0.1:%u/mcp", (unsigned)f->port);
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak_http_client_transport_create(&ho, &tr) != KAMAK_OK) {
        return NULL;
    }
    g_deprecated = 0;
    g_deprecation_detail[0] = '\0';
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("http-test");
    o.info.version = KAMAK_STR("1");
    o.request_timeout_ms = 5000;
    o.on_deprecation = on_deprecated;
    kamak_client *c = NULL;
    return kamak_client_create(&o, &tr, &c) == KAMAK_OK ? c : NULL;
}

UTEST(http_client, falls_back_to_http_sse)
{
    sfake *f = sfake_start();
    ASSERT_TRUE(f != NULL && sfake_run(f));
    kamak_client *c = sfake_client(f);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    ASSERT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    EXPECT_TRUE(
        kamak_str_eq(kamak_client_protocol_version(c), KAMAK_STR(KAMAK_PROTOCOL_2024_11_05)));
    EXPECT_EQ((int)KAMAK_DEPRECATION_HTTP_SSE, g_deprecated);
    EXPECT_TRUE(strstr(g_deprecation_detail, "HTTP+SSE") != NULL);
    EXPECT_STREQ("http-sse", kamak_deprecation_name(KAMAK_DEPRECATION_HTTP_SSE));
    /* The probe and the initialize were refused; one stream carries the session. */
    EXPECT_EQ(2, atomic_load(&f->kamak_posts));
    EXPECT_EQ(1, atomic_load(&f->gets));
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &rq));
    ASSERT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "done"));
    kamak_client_request_free(rq);
    /* initialize, initialized, tools/list, tools/call; no session id, no GET listen stream. */
    EXPECT_EQ(4, atomic_load(&f->msg_posts));
    EXPECT_EQ(1, atomic_load(&f->gets));
    EXPECT_EQ(0, atomic_load(&f->session_id));
    kamak_client_destroy(c);
    sfake_stop(f);
}

UTEST(http_client, http_sse_session_ends_with_its_stream)
{
    sfake *f = sfake_start();
    ASSERT_TRUE(f != NULL);
    f->drop_on_call = true;
    ASSERT_TRUE(sfake_run(f));
    kamak_client *c = sfake_client(f);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    ASSERT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    /* The stream closes while the call waits: the call fails at once, not at its timeout. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("x"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    /* The next request starts a new session over a new stream, then goes through. */
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    EXPECT_EQ(2, atomic_load(&f->gets));
    EXPECT_EQ(0, atomic_load(&f->stale));
    kamak_client_destroy(c);
    sfake_stop(f);
}

UTEST(http_client, http_sse_endpoint_must_be_same_origin)
{
    /* Each differs from http://127.0.0.1:<port>/mcp in one way (NULL: empty). */
    static const struct {
        const char *fmt;
        unsigned port_delta;
    } bad[] = {{"http://127.0.0.2:%u/messages", 0},
               {"https://127.0.0.1:%u/messages", 0},
               {"http://127.0.0.1:%u/messages", 1},
               {"http://user@127.0.0.1:%u/messages", 0},
               {"http://127.0.0.1:%u\\@127.0.0.3/", 0},
               {"//127.0.0.3:%u/messages", 0},
               {"/messages?x=%u b", 0},
               {NULL, 0}};
    char ep[96];
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        sfake *f = sfake_start();
        ASSERT_TRUE(f != NULL);
        ep[0] = '\0';
        if (bad[i].fmt != NULL) {
            (void)snprintf(ep, sizeof ep, bad[i].fmt, (unsigned)f->port + bad[i].port_delta);
        }
        f->endpoint = ep;
        ASSERT_TRUE(sfake_run(f));
        kamak_client *c = sfake_client(f);
        ASSERT_TRUE(c != NULL);
        kamak_client_request *rq = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
        EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
        kamak_client_request_free(rq);
        EXPECT_EQ(1, atomic_load(&f->gets));
        EXPECT_EQ(0, atomic_load(&f->msg_posts) + atomic_load(&f->stale));
        EXPECT_EQ(0, g_deprecated);
        kamak_client_destroy(c);
        sfake_stop(f);
    }
}

UTEST(http_client, http_sse_needs_the_endpoint_first)
{
    sfake *f = sfake_start();
    ASSERT_TRUE(f != NULL);
    f->no_endpoint = true;
    ASSERT_TRUE(sfake_run(f));
    kamak_client *c = sfake_client(f);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    EXPECT_EQ(1, atomic_load(&f->gets));
    EXPECT_EQ(0, atomic_load(&f->msg_posts));
    kamak_client_destroy(c);
    sfake_stop(f);
}

UTEST(http_client, http_sse_absolute_endpoint)
{
    sfake *f = sfake_start();
    ASSERT_TRUE(f != NULL);
    char ep[96];
    (void)snprintf(ep, sizeof ep, "HTTP://127.0.0.1:%u/messages?session=1#frag", (unsigned)f->port);
    f->endpoint = ep;
    ASSERT_TRUE(sfake_run(f));
    kamak_client *c = sfake_client(f);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    EXPECT_EQ(3, atomic_load(&f->msg_posts)); /* initialize, initialized, ping */
    kamak_client_destroy(c);
    sfake_stop(f);
}

#endif
