/* SPDX-License-Identifier: Apache-2.0 */
/* Server engine tests through an in-memory sink (no transport). */
/* These tests cover deprecated features (logging, sampling, roots) too. */
#define KAMAK_NO_DEPRECATION_WARNINGS

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kamak/server.h"
#include "test_alloc.h"
#include "utest.h"

#define TRY(expr)                                                                                  \
    do {                                                                                           \
        kamak_status try_st_ = (expr);                                                             \
        if (try_st_ != KAMAK_OK) {                                                                 \
            return try_st_;                                                                        \
        }                                                                                          \
    } while (0)

/* ---- In-memory sink ------------------------------------------------------- */

enum { MAX_MSGS = 64 };

typedef struct capture {
    char *msgs[MAX_MSGS];
    unsigned flags[MAX_MSGS];
    size_t count;
    size_t done;
} capture;

static kamak_status cap_send(void *ctx, kamak_str message, unsigned flags)
{
    capture *c = ctx;
    if (c->count == MAX_MSGS) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    char *copy = malloc(message.len + 1);
    if (copy == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(copy, message.ptr, message.len);
    copy[message.len] = '\0';
    c->flags[c->count] = flags;
    c->msgs[c->count++] = copy;
    return KAMAK_OK;
}

static void cap_done(void *ctx)
{
    ((capture *)ctx)->done++;
}

static void cap_reset(capture *c)
{
    for (size_t i = 0; i < c->count; i++) {
        free(c->msgs[i]);
    }
    memset(c, 0, sizeof *c);
}

static const char *cap_last(const capture *c)
{
    return c->count == 0 ? "" : c->msgs[c->count - 1];
}

#define META                                                                                       \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{}}"
#define META_ELICIT                                                                                \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":{}}}"

static kamak_status dispatch_p(kamak_server *srv, kamak_conn *conn, capture *c, const char *json,
                               const char *principal)
{
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = kamak_str_from_cstr(json);
    in.conn = conn;
    if (principal != NULL) {
        in.principal = kamak_str_from_cstr(principal);
    }
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, c};
    return kamak_server_dispatch(srv, &in, &sink);
}

static kamak_status dispatch(kamak_server *srv, capture *c, const char *json)
{
    return dispatch_p(srv, NULL, c, json, NULL);
}

/* Extracts the "requestState" string of the last message into out. */
static bool last_state(const capture *c, char *out, size_t cap)
{
    const char *p = strstr(cap_last(c), "\"requestState\":\"");
    if (p == NULL) {
        return false;
    }
    p += strlen("\"requestState\":\"");
    const char *end = strchr(p, '"');
    if (end == NULL || (size_t)(end - p) >= cap) {
        return false;
    }
    memcpy(out, p, (size_t)(end - p));
    out[end - p] = '\0';
    return true;
}

static kamak_server *new_server(const kamak_server_options *opts)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    if (opts != NULL) {
        o = *opts;
    }
    if (o.info.name.len == 0) {
        o.info.name = KAMAK_STR("t");
        o.info.version = KAMAK_STR("1");
    }
    kamak_server *srv = NULL;
    return kamak_server_create(&o, &srv) == KAMAK_OK ? srv : NULL;
}

/* ---- Handlers -------------------------------------------------------------- */

static kamak_status h_text(kamak_call *call, void *user)
{
    return kamak_call_add_text(call, kamak_str_from_cstr(user != NULL ? user : "ok"));
}

static kamak_status h_status(kamak_call *call, void *user)
{
    (void)call;
    return *(kamak_status *)user;
}

static kamak_status h_fail(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_fail(call, -32042, KAMAK_STR("custom failure"), NULL);
}

static kamak_call *g_pending;
static kamak_status h_pending(kamak_call *call, void *user)
{
    (void)user;
    g_pending = call;
    return KAMAK_PENDING;
}

/* Always asks for more input; stores the round number as state. */
static kamak_status h_ask(kamak_call *call, void *user)
{
    (void)user;
    const void *data = NULL;
    size_t len = 0;
    if (kamak_call_round(call) > 0) {
        if (!kamak_call_state(call, &data, &len) || len != 4 || memcmp(data, "rnd", 3) != 0 ||
            ((const char *)data)[3] != (char)('0' + kamak_call_round(call) - 1)) {
            return kamak_call_fail(call, -32603, KAMAK_STR("state mismatch"), NULL);
        }
        if (kamak_call_input_response(call, KAMAK_STR("q")) == NULL) {
            return kamak_call_fail(call, -32602, KAMAK_STR("no response"), NULL);
        }
    }
    char st[4] = {'r', 'n', 'd', (char)('0' + kamak_call_round(call))};
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *schema = kamak_json_mut_object(b);
    kamak_status s = kamak_json_mut_obj_put(b, schema, KAMAK_STR("type"),
                                            kamak_json_mut_string(b, KAMAK_STR("object")));
    if (s == KAMAK_OK) {
        s = kamak_call_request_elicitation(call, KAMAK_STR("q"), KAMAK_STR("more?"), schema);
    }
    if (s == KAMAK_OK) {
        s = kamak_call_set_state(call, st, sizeof st);
    }
    return s == KAMAK_OK ? KAMAK_INPUT_REQUIRED : s;
}

static kamak_status h_progress(kamak_call *call, void *user)
{
    kamak_status *results = user;
    results[0] = kamak_call_progress(call, 1, 10, KAMAK_STR(""));
    results[1] = kamak_call_progress(call, 1, 10, KAMAK_STR("")); /* not increasing */
    results[2] = kamak_call_progress(call, 2, -1, KAMAK_STR("two"));
    results[3] = kamak_call_log_text(call, KAMAK_LOG_INFO, KAMAK_STR("l"), KAMAK_STR("info"));
    results[4] = kamak_call_log_text(call, KAMAK_LOG_ERROR, KAMAK_STR("l"), KAMAK_STR("error"));
    results[5] = kamak_call_log_enabled(call, KAMAK_LOG_WARNING) ? KAMAK_OK : KAMAK_ERR_NOT_FOUND;
    return kamak_call_add_text(call, KAMAK_STR("done"));
}

static kamak_status h_no_structured(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, KAMAK_STR("forgot structuredContent"));
}

static kamak_status add_tool(kamak_server *srv, const char *name, kamak_handler_fn fn, void *user)
{
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = kamak_str_from_cstr(name);
    t.fn = fn;
    t.user = user;
    return kamak_server_add_tool(srv, &t);
}

#define CALL(id, name, extra)                                                                      \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"tools/call\",\"params\":{" META              \
    ",\"name\":\"" name "\"" extra "}}"

/* ---- Tests ------------------------------------------------------------------------ */

/* A heap copy of the first `n` bytes of *src with struct_size set to `n`, as a
 * caller built against an older header passes it: under ASan, any read past
 * `n` fails the test. */
static void *short_copy(const void *src, size_t n)
{
    void *p = malloc(n);
    if (p != NULL) {
        memcpy(p, src, n);
        uint32_t size = (uint32_t)n;
        memcpy(p, &size, sizeof size);
    }
    return p;
}

UTEST(server, reads_only_the_callers_struct_size)
{
    kamak_server_options full = KAMAK_SERVER_OPTIONS_INIT;
    full.info.name = KAMAK_STR("t");
    full.info.version = KAMAK_STR("1");
    kamak_server_options *o = short_copy(&full, offsetof(kamak_server_options, instructions));
    ASSERT_TRUE(o != NULL);
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(o, &srv));
    free(o);
    o = short_copy(&full, sizeof(uint32_t)); /* no info: refused without reading on */
    ASSERT_TRUE(o != NULL);
    kamak_server *bad = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(o, &bad));
    free(o);
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));

    kamak_inbound in_full = KAMAK_INBOUND_INIT;
    in_full.message = KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\","
                                "\"params\":{" META "}}");
    kamak_inbound *in = short_copy(&in_full, offsetof(kamak_inbound, principal));
    ASSERT_TRUE(in != NULL);
    capture c = {0};
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &c};
    EXPECT_EQ(KAMAK_OK, kamak_server_dispatch(srv, in, &sink));
    free(in);
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\"") != NULL);

    /* Structs from a newer libkamak are refused as such. */
    in_full.struct_size = (uint32_t)(sizeof in_full + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_dispatch(srv, &in_full, &sink));
    cap_reset(&c);
    kamak_server_destroy(srv);
    full.struct_size = (uint32_t)(sizeof full + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_create(&full, &srv));
    EXPECT_TRUE(srv == NULL);
    srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.struct_size = (uint32_t)(sizeof t + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_add_tool(srv, &t));
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.struct_size = (uint32_t)(sizeof r + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_add_resource(srv, &r));
    kamak_resource_template_def rt = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    rt.struct_size = (uint32_t)(sizeof rt + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_add_resource_template(srv, &rt));
    kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
    p.struct_size = (uint32_t)(sizeof p + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_add_prompt(srv, &p));
    kamak_server_destroy(srv);
}

UTEST(server, lifecycle_and_registration_errors)
{
    kamak_server *srv = NULL;
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(&o, &srv)); /* info missing */
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(NULL, &srv));
    kamak_str bad_version = KAMAK_STR("2024-11-05"); /* only the client implements it */
    EXPECT_EQ(KAMAK_PROTOCOL_ERA_SESSION, kamak_protocol_version_era(bad_version));
    EXPECT_EQ(KAMAK_PROTOCOL_ERA_STATELESS,
              kamak_protocol_version_era(KAMAK_STR(KAMAK_PROTOCOL_2026_07_28)));
    EXPECT_EQ(KAMAK_PROTOCOL_ERA_UNKNOWN, kamak_protocol_version_era(KAMAK_STR("2020-01-01")));
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.versions = &bad_version;
    o.version_count = 1;
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_create(&o, &srv));

    srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    ASSERT_NE(KAMAK_OK, dispatch(srv, &c, "{}")); /* not started */
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "ok_tool-1.x", h_text, NULL));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_tool(srv, "ok_tool-1.x", h_text, NULL));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, add_tool(srv, "bad name", h_text, NULL));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, add_tool(srv, "", h_text, NULL));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, add_tool(srv, "nofn", NULL, NULL));
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("schema");
    t.fn = h_text;
    t.input_schema = KAMAK_STR("{\"type\":\"string\"}");
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_tool(srv, &t));
    t.input_schema = KAMAK_STR("{not json");
    ASSERT_NE(KAMAK_OK, kamak_server_add_tool(srv, &t));

    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("no-scheme");
    r.name = KAMAK_STR("r");
    r.fn = h_text;
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_resource(srv, &r));
    kamak_resource_template_def rt = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = KAMAK_STR("x://{a*}");
    rt.name = KAMAK_STR("rt");
    rt.fn = h_text;
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_add_resource_template(srv, &rt));

    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_start(srv));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_set_completion(srv, h_text, NULL));
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = KAMAK_STR("{}");
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_dispatch(srv, &in, NULL));
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &c};
    sink.struct_size = 0;
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_dispatch(srv, &in, &sink));
    sink.struct_size = (uint32_t)sizeof sink + 8; /* from a newer libkamak */
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_dispatch(srv, &in, &sink));
    sink.struct_size = (uint32_t)offsetof(kamak_sink, send); /* nothing set that is read */
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_dispatch(srv, &in, &sink));
    sink.struct_size = (uint32_t)sizeof sink;
    in.struct_size = 0;
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_dispatch(srv, &in, &sink));
    kamak_server_destroy(srv);
    kamak_server_destroy(NULL);
}

UTEST(server, capabilities_follow_registrations)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "only", h_text, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(
        KAMAK_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\",\"params\":{" META
                 "}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"capabilities\":{\"tools\":{}}") != NULL);
    cap_reset(&c);
    /* A feature that is not offered is an unknown method. */
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"prompts/list\",\"params\":{" META
                       "}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "-32601") != NULL);
    ASSERT_EQ((size_t)1, c.done);
    ASSERT_EQ((unsigned)(KAMAK_SINK_FINAL | KAMAK_SINK_NOT_FOUND), c.flags[0]);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, pagination_walks_every_item_once)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.page_size = 2;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    const char *names[] = {"t0", "t1", "t2", "t3", "t4"};
    for (size_t i = 0; i < 5; i++) {
        ASSERT_EQ(KAMAK_OK, add_tool(srv, names[i], h_text, NULL));
    }
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    char cursor[64] = "";
    size_t seen = 0;
    for (int page = 0; page < 10; page++) {
        char req[512];
        if (cursor[0] == '\0') {
            snprintf(req, sizeof req,
                     "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                     "}}");
        } else {
            snprintf(req, sizeof req,
                     "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                     ",\"cursor\":\"%s\"}}",
                     cursor);
        }
        ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, req));
        const char *m = cap_last(&c);
        for (size_t i = 0; i < 5; i++) {
            char needle[32];
            snprintf(needle, sizeof needle, "\"name\":\"%s\"", names[i]);
            if (strstr(m, needle) != NULL) {
                seen |= (size_t)1 << i;
            }
        }
        const char *nc = strstr(m, "\"nextCursor\":\"");
        if (nc == NULL) {
            ASSERT_EQ(2, page); /* 2 + 2 + 1 */
            break;
        }
        nc += strlen("\"nextCursor\":\"");
        size_t n = (size_t)(strchr(nc, '"') - nc);
        ASSERT_LT(n, sizeof cursor);
        memcpy(cursor, nc, n);
        cursor[n] = '\0';
        cap_reset(&c);
    }
    ASSERT_EQ((size_t)0x1f, seen);
    cap_reset(&c);
    /* A cursor past the end is invalid. */
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                       ",\"cursor\":\"bWNwMQAAAGQ\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid cursor") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, handler_errors)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    kamak_status internal = KAMAK_ERR_INTERNAL;
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "internal", h_status, &internal));
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "fail", h_fail, NULL));
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("typed");
    t.fn = h_no_structured;
    t.output_schema = KAMAK_STR("{\"type\":\"object\"}");
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(1, "internal", "")));
    ASSERT_STREQ(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":-32603,\"message\":\"Internal error\"}}",
        cap_last(&c));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL("s", "fail", "")));
    ASSERT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":\"s\",\"error\":{\"code\":-32042,\"message\":"
                 "\"custom failure\"}}",
                 cap_last(&c));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(3, "typed", "")));
    ASSERT_TRUE(strstr(cap_last(&c), "-32603") != NULL);
    cap_reset(&c);
    /* Results and errors from the client are ignored: no reply. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, "{\"jsonrpc\":\"2.0\",\"id\":9,\"result\":{}}"));
    ASSERT_EQ((size_t)0, c.count);
    ASSERT_EQ((size_t)1, c.done);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, deferred_completion_and_cancellation)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "later", h_pending, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    capture c = {0};

    /* Completed later with a result. */
    g_pending = NULL;
    ASSERT_EQ(KAMAK_PENDING, dispatch_p(srv, conn, &c, CALL(1, "later", ""), NULL));
    ASSERT_TRUE(g_pending != NULL);
    ASSERT_EQ((size_t)1, kamak_conn_inflight(conn));
    ASSERT_EQ((size_t)0, c.done);
    ASSERT_EQ(KAMAK_OK, kamak_call_add_text(g_pending, KAMAK_STR("late")));
    kamak_call_complete(g_pending, KAMAK_OK);
    ASSERT_EQ((size_t)0, kamak_conn_inflight(conn));
    ASSERT_EQ((size_t)1, c.done);
    ASSERT_TRUE(strstr(cap_last(&c), "\"text\":\"late\"") != NULL);
    cap_reset(&c);

    /* Cancelled by the client: nothing more is sent for it. */
    capture n = {0};
    ASSERT_EQ(KAMAK_PENDING, dispatch_p(srv, conn, &c, CALL(2, "later", ""), NULL));
    ASSERT_FALSE(kamak_call_is_cancelled(g_pending));
    ASSERT_EQ(KAMAK_OK, dispatch_p(srv, conn, &n,
                                   "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                                   "cancelled\",\"params\":{\"requestId\":3}}",
                                   NULL));
    ASSERT_FALSE(kamak_call_is_cancelled(g_pending)); /* other id */
    ASSERT_EQ(KAMAK_OK, dispatch_p(srv, conn, &n,
                                   "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                                   "cancelled\",\"params\":{\"requestId\":2,\"reason\":\"bye\"}}",
                                   NULL));
    ASSERT_TRUE(kamak_call_is_cancelled(g_pending));
    ASSERT_EQ((size_t)0, n.count);
    ASSERT_EQ(KAMAK_OK, kamak_call_add_text(g_pending, KAMAK_STR("ignored")));
    kamak_call_complete(g_pending, KAMAK_OK);
    ASSERT_EQ((size_t)0, c.count);
    ASSERT_EQ((size_t)1, c.done);
    cap_reset(&c);
    cap_reset(&n);

    /* Destroying the connection cancels; the call outlives it safely. */
    ASSERT_EQ(KAMAK_PENDING, dispatch_p(srv, conn, &c, CALL(4, "later", ""), NULL));
    kamak_call *orphan = g_pending;
    kamak_conn_destroy(conn);
    ASSERT_TRUE(kamak_call_is_cancelled(orphan));
    kamak_call_complete(orphan, KAMAK_OK);
    ASSERT_EQ((size_t)0, c.count);
    ASSERT_EQ((size_t)1, c.done);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, progress_and_log_threshold)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.logging = true;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    kamak_status r[6];
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "p", h_progress, r));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/"
                       "call\",\"params\":{\"name\":\"p\",\"_meta\":{"
                       "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
                       "\"io.modelcontextprotocol/clientCapabilities\":{},\"progressToken\":7,"
                       "\"io.modelcontextprotocol/logLevel\":\"warning\"}}}"));
    ASSERT_EQ(KAMAK_OK, r[0]);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, r[1]);
    ASSERT_EQ(KAMAK_OK, r[2]);
    ASSERT_EQ(KAMAK_OK, r[3]);
    ASSERT_EQ(KAMAK_OK, r[4]);
    ASSERT_EQ(KAMAK_OK, r[5]);
    ASSERT_EQ((size_t)4, c.count); /* progress 1, progress 2, error log, result */
    ASSERT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                 "progress\",\"params\":{\"progressToken\":7,\"progress\":1.0,\"total\":10.0}}",
                 c.msgs[0]);
    ASSERT_STREQ(
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
        "progress\",\"params\":{\"progressToken\":7,\"progress\":2.0,\"message\":\"two\"}}",
        c.msgs[1]);
    ASSERT_TRUE(strstr(c.msgs[2], "\"level\":\"error\"") != NULL);
    ASSERT_EQ(0u, c.flags[0] & KAMAK_SINK_FINAL);
    ASSERT_EQ((unsigned)KAMAK_SINK_FINAL, c.flags[3] & KAMAK_SINK_FINAL);
    cap_reset(&c);

    /* Without a token or a level: no notifications at all. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(2, "p", "")));
    ASSERT_EQ((size_t)1, c.count);
    ASSERT_EQ(KAMAK_ERR_NOT_FOUND, r[5]);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* ---- Multi round-trip requests ---------------------------------------------------------- */

static uint64_t g_now = 1000000;
static uint64_t fake_now(void *user)
{
    (void)user;
    return g_now;
}

static kamak_server *mrtr_server(const kamak_state_key *keys, size_t nkeys, uint32_t max_rounds)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.state_keys = keys;
    o.state_key_count = nkeys;
    o.state_ttl_ms = 1000;
    o.now_ms_fn = fake_now;
    if (max_rounds != 0) {
        o.max_input_rounds = max_rounds;
    }
    kamak_server *srv = new_server(&o);
    if (srv == NULL || add_tool(srv, "ask", h_ask, NULL) != KAMAK_OK ||
        kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

#define ASK(id)                                                                                    \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"tools/call\",\"params\":{" META_ELICIT       \
    ",\"name\":\"ask\"}}"

static kamak_status ask_retry(kamak_server *srv, capture *c, const char *state,
                              const char *principal)
{
    char req[2048];
    snprintf(req, sizeof req,
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{" META_ELICIT
             ",\"name\":\"ask\",\"inputResponses\":{\"q\":{\"action\":\"accept\"}},"
             "\"requestState\":\"%s\"}}",
             state);
    return dispatch_p(srv, NULL, c, req, principal);
}

UTEST(server, mrtr_expiry_principal_and_rounds)
{
    kamak_state_key k1 = {1, {0}};
    memset(k1.key, 0x11, sizeof k1.key);
    kamak_server *srv = mrtr_server(&k1, 1, 2);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    char state[1024];

    ASSERT_EQ(KAMAK_OK, dispatch_p(srv, NULL, &c, ASK(1), "alice"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"resultType\":\"input_required\"") != NULL);
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);

    /* Bound to the principal. */
    ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, state, "bob"));
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, state, NULL));
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    cap_reset(&c);

    /* Round 1, then round 2, then the limit. */
    ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, state, "alice"));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, state, "alice"));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, state, "alice"));
    ASSERT_TRUE(strstr(cap_last(&c), "Too many input rounds") != NULL);
    cap_reset(&c);

    /* Expiry. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, ASK(1)));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    g_now += 1001;
    ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, state, NULL));
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, mrtr_key_rotation)
{
    kamak_state_key k1 = {1, {0}};
    kamak_state_key k2 = {2, {0}};
    memset(k1.key, 0x11, sizeof k1.key);
    memset(k2.key, 0x22, sizeof k2.key);
    kamak_state_key ring[2] = {k2, k1};
    kamak_server *old_srv = mrtr_server(&k1, 1, 0);
    kamak_server *new_srv = mrtr_server(ring, 2, 0);
    kamak_server *other = mrtr_server(&k2, 1, 0);
    ASSERT_TRUE(old_srv != NULL && new_srv != NULL && other != NULL);
    capture c = {0};
    char state[1024];
    ASSERT_EQ(KAMAK_OK, dispatch(old_srv, &c, ASK(1)));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, ask_retry(other, &c, state, NULL)); /* key 1 retired */
    ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, ask_retry(new_srv, &c, state, NULL)); /* still in the ring */
    ASSERT_TRUE(strstr(cap_last(&c), "input_required") != NULL);
    ASSERT_TRUE(last_state(&c, state, sizeof state)); /* resealed under key 2 */
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, ask_retry(other, &c, state, NULL));
    ASSERT_TRUE(strstr(cap_last(&c), "input_required") != NULL);
    cap_reset(&c);
    /* Flipping any single character breaks it. */
    size_t n = strlen(state);
    for (size_t i = 0; i < n; i += 7) {
        char saved = state[i];
        state[i] = saved == 'A' ? 'B' : 'A';
        ASSERT_EQ(KAMAK_OK, ask_retry(new_srv, &c, state, NULL));
        ASSERT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
        cap_reset(&c);
        state[i] = saved;
    }
    kamak_server_destroy(old_srv);
    kamak_server_destroy(new_srv);
    kamak_server_destroy(other);
}

/* ---- Allocation failure ---------------------------------------------------------------- */

UTEST(server, oom_sweep)
{
    static const char *const requests[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\",\"params\":{" META "}}",
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{" META "}}",
        CALL(3, "hello", ",\"arguments\":{\"x\":[1,2,{\"y\":null}]}"),
        CALL(4, "nope", ""),
        ASK(5),
        "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/list\"}",
        CALL("a\\\"\\\\\\u0001\\n\xc3\xa9", "hello", ""),
        "not json",
    };
    long completed = 0;
    for (long fail = 0; fail < 100000; fail++) {
        test_alloc ta;
        test_alloc_init(&ta, fail);
        kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
        o.allocator = &ta.base;
        o.instructions = KAMAK_STR("hi");
        kamak_server *srv = NULL;
        bool ok = false;
        o.info.name = KAMAK_STR("t");
        o.info.version = KAMAK_STR("1");
        if (kamak_server_create(&o, &srv) == KAMAK_OK) {
            ok = add_tool(srv, "hello", h_text, (void *)(uintptr_t)"world") == KAMAK_OK &&
                 add_tool(srv, "ask", h_ask, NULL) == KAMAK_OK &&
                 kamak_server_start(srv) == KAMAK_OK;
            if (ok) {
                for (size_t i = 0; i < sizeof requests / sizeof requests[0]; i++) {
                    capture c = {0};
                    kamak_status st = dispatch(srv, &c, requests[i]);
                    if (st == KAMAK_ERR_NO_MEMORY) {
                        ASSERT_EQ((size_t)0, c.done);
                        ASSERT_EQ((size_t)0, c.count);
                    } else {
                        ASSERT_EQ(KAMAK_OK, st);
                        ASSERT_EQ((size_t)1, c.done);
                        ASSERT_EQ((size_t)1, c.count); /* always answered */
                        if (i == 6 && strstr(c.msgs[0], "\"id\":") != NULL) {
                            ASSERT_TRUE(strstr(c.msgs[0], "\"id\":\"a\\\"\\\\\\u0001") != NULL);
                        }
                    }
                    cap_reset(&c);
                }
            }
            kamak_server_destroy(srv);
        }
        ASSERT_EQ(0, ta.live);
        if (ta.failures == 0) {
            completed = fail;
            break;
        }
    }
    ASSERT_GT(completed, 10);
}

/* ---- Completion from other threads (exercised by the tsan preset) ----------------------- */

#if !defined(_WIN32)
#  include <pthread.h>

enum { THREADS = 8 };
static kamak_call *g_calls[THREADS];
static size_t g_call_count;

static kamak_status h_collect(kamak_call *call, void *user)
{
    (void)user;
    g_calls[g_call_count++] = call;
    return KAMAK_PENDING;
}

typedef struct locked_capture {
    pthread_mutex_t lock;
    capture c;
} locked_capture;

static kamak_status locked_send(void *ctx, kamak_str message, unsigned flags)
{
    locked_capture *lc = ctx;
    pthread_mutex_lock(&lc->lock);
    kamak_status st = cap_send(&lc->c, message, flags);
    pthread_mutex_unlock(&lc->lock);
    return st;
}

static void locked_done(void *ctx)
{
    locked_capture *lc = ctx;
    pthread_mutex_lock(&lc->lock);
    lc->c.done++;
    pthread_mutex_unlock(&lc->lock);
}

static void *complete_thread(void *arg)
{
    kamak_call *call = arg;
    if (kamak_call_add_text(call, KAMAK_STR("from a thread")) != KAMAK_OK) {
        kamak_call_complete(call, KAMAK_ERR_INTERNAL);
        return NULL;
    }
    kamak_call_complete(call, KAMAK_OK);
    return NULL;
}

UTEST(server, complete_and_cancel_from_threads)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "bg", h_collect, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    locked_capture lc;
    memset(&lc, 0, sizeof lc);
    pthread_mutex_init(&lc.lock, NULL);
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), locked_send, locked_done, &lc};
    g_call_count = 0;
    for (int i = 0; i < THREADS; i++) {
        char req[256];
        snprintf(req, sizeof req, CALL(% d, "bg", ""), i);
        kamak_inbound in = KAMAK_INBOUND_INIT;
        in.message = kamak_str_from_cstr(req);
        in.conn = conn;
        ASSERT_EQ(KAMAK_PENDING, kamak_server_dispatch(srv, &in, &sink));
    }
    ASSERT_EQ((size_t)THREADS, g_call_count);
    pthread_t th[THREADS];
    for (int i = 0; i < THREADS; i++) {
        ASSERT_EQ(0, pthread_create(&th[i], NULL, complete_thread, g_calls[i]));
    }
    kamak_conn_cancel_all(conn); /* races with the completions */
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
    }
    ASSERT_EQ((size_t)THREADS, lc.c.done);
    ASSERT_LE(lc.c.count, (size_t)THREADS);
    ASSERT_EQ((size_t)0, kamak_conn_inflight(conn));
    kamak_conn_destroy(conn);
    cap_reset(&lc.c);
    pthread_mutex_destroy(&lc.lock);
    kamak_server_destroy(srv);
}
#endif

/* ---- Result-building APIs per kind ------------------------------------------------------- */

static kamak_status h_resource(kamak_call *call, void *user)
{
    kamak_status *misuse = user;
    misuse[0] = kamak_call_add_text(call, KAMAK_STR("wrong kind"));
    misuse[1] = kamak_call_set_cache(call, (kamak_cache_hint){-1, KAMAK_CACHE_PUBLIC});
    misuse[2] = kamak_call_set_result_field(call, KAMAK_STR("contents"),
                                            kamak_json_mut_null(kamak_call_builder(call)));
    TRY(kamak_call_add_resource_blob(call, KAMAK_STR("x://r"),
                                     KAMAK_STR("application/octet-stream"), "\x00\x01\xfe", 3));
    TRY(kamak_call_set_cache(call, (kamak_cache_hint){60000, KAMAK_CACHE_PUBLIC}));
    return kamak_call_set_result_field(call, KAMAK_STR("extra"),
                                       kamak_json_mut_bool(kamak_call_builder(call), true));
}

static kamak_status h_prompt(kamak_call *call, void *user)
{
    kamak_status *misuse = user;
    kamak_json_builder *b = kamak_call_builder(call);
    misuse[3] = kamak_call_add_message(call, (kamak_role)7, NULL);
    misuse[4] = kamak_call_add_completion(call, KAMAK_STR("wrong kind"));
    TRY(kamak_call_set_description(call, KAMAK_STR("desc")));
    kamak_json_mut *img = kamak_json_mut_object(b);
    TRY(kamak_json_mut_obj_put(b, img, KAMAK_STR("type"),
                               kamak_json_mut_string(b, KAMAK_STR("image"))));
    TRY(kamak_json_mut_obj_put(b, img, KAMAK_STR("data"),
                               kamak_json_mut_string(b, KAMAK_STR("AA=="))));
    TRY(kamak_json_mut_obj_put(b, img, KAMAK_STR("mimeType"),
                               kamak_json_mut_string(b, KAMAK_STR("image/png"))));
    TRY(kamak_call_add_message(call, KAMAK_ROLE_ASSISTANT, img));
    return kamak_call_add_message_text(call, KAMAK_ROLE_USER, KAMAK_STR("hi"));
}

static kamak_status h_complete(kamak_call *call, void *user)
{
    kamak_status *misuse = user;
    misuse[5] = kamak_call_set_description(call, KAMAK_STR("wrong kind"));
    for (int i = 0; i < 105; i++) {
        char v[8];
        snprintf(v, sizeof v, "v%d", i);
        TRY(kamak_call_add_completion(call, kamak_str_from_cstr(v)));
    }
    return kamak_call_set_completion_total(call, 500, false);
}

static kamak_status h_sampling(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_round(call) > 0) {
        return kamak_call_add_text(call, KAMAK_STR("sampled"));
    }
    kamak_json_builder *b = kamak_call_builder(call);
    TRY(kamak_call_request_input(call, KAMAK_STR("roots"), KAMAK_STR("roots/list"), NULL));
    kamak_json_mut *params = kamak_json_mut_object(b);
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("maxTokens"), kamak_json_mut_int64(b, 10)));
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("messages"), kamak_json_mut_array(b)));
    TRY(kamak_call_request_input(call, KAMAK_STR("s"), KAMAK_STR("sampling/createMessage"),
                                 params));
    if (kamak_call_request_input(call, KAMAK_STR("s"), KAMAK_STR("roots/list"), NULL) !=
            KAMAK_ERR_DUPLICATE_KEY &&
        kamak_call_request_input(call, KAMAK_STR("s"), KAMAK_STR("roots/list"), NULL) !=
            KAMAK_ERR_INVALID_ARGUMENT) {
        return KAMAK_ERR_INTERNAL;
    }
    if (kamak_call_request_input(call, KAMAK_STR("z"), KAMAK_STR("ping"), NULL) == KAMAK_OK) {
        return KAMAK_ERR_INTERNAL;
    }
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status h_require(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_require(call, KAMAK_CLIENT_CAP_SAMPLING | KAMAK_CLIENT_CAP_ELICITATION_URL) !=
        KAMAK_OK) {
        return KAMAK_ERR_UNSUPPORTED;
    }
    return kamak_call_add_text(call, KAMAK_STR("unreachable"));
}

UTEST(server, result_building_apis)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    kamak_status misuse[6];
    for (int i = 0; i < 6; i++) {
        misuse[i] = KAMAK_OK;
    }
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("x://r");
    r.name = KAMAK_STR("r");
    r.size = 3;
    r.annotations = KAMAK_STR("{\"priority\":0.5}");
    r.icons = KAMAK_STR("[{\"src\":\"https://example.com/i.png\"}]");
    r.meta = KAMAK_STR("{\"k\":1}");
    r.fn = h_resource;
    r.user = misuse;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_resource(srv, &r));
    kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
    p.name = KAMAK_STR("p");
    p.fn = h_prompt;
    p.user = misuse;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_prompt(srv, &p));
    ASSERT_EQ(KAMAK_OK, kamak_server_set_completion(srv, h_complete, misuse));
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "sample", h_sampling, NULL));
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "require", h_require, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};

    ASSERT_EQ(
        KAMAK_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/list\",\"params\":{" META
                 "}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"size\":3") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"annotations\":{\"priority\":0.5}") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"icons\":[{\"src\":\"https://example.com/i.png\"}]") !=
                NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"_meta\":{\"k\":1}") != NULL);
    cap_reset(&c);

    ASSERT_EQ(
        KAMAK_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/read\",\"params\":{" META
                 ",\"uri\":\"x://r\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"blob\":\"AAH+\"") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"ttlMs\":60000,\"cacheScope\":\"public\"") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"extra\":true") != NULL);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, misuse[0]);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, misuse[1]);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, misuse[2]);
    cap_reset(&c);

    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"prompts/get\",\"params\":{" META
                       ",\"name\":\"p\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"description\":\"desc\"") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "{\"role\":\"assistant\",\"content\":{\"type\":\"image\"") !=
                NULL);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, misuse[3]);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, misuse[4]);
    cap_reset(&c);

    ASSERT_EQ(
        KAMAK_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"completion/complete\",\"params\":{" META
            ",\"ref\":{\"type\":\"ref/"
            "prompt\",\"name\":\"p\"},\"argument\":{\"name\":\"a\",\"value\":\"\"}}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"v99\"]") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"v100\"") == NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"total\":500") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"hasMore\":true") != NULL);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, misuse[5]);
    cap_reset(&c);
    /* Completion for an unknown prompt or a resource that is not a template. */
    ASSERT_EQ(
        KAMAK_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"completion/complete\",\"params\":{" META
            ",\"ref\":{\"type\":\"ref/"
            "prompt\",\"name\":\"nope\"},\"argument\":{\"name\":\"a\",\"value\":\"\"}}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "-32602") != NULL);
    cap_reset(&c);
    ASSERT_EQ(
        KAMAK_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"completion/complete\",\"params\":{" META
            ",\"ref\":{\"type\":\"ref/bogus\"},\"argument\":{\"name\":\"a\",\"value\":\"\"}}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "-32602") != NULL);
    cap_reset(&c);

    /* Sampling and roots need their capabilities... */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(7, "sample", "")));
    ASSERT_TRUE(strstr(cap_last(&c), "-32021") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"roots\":{}") != NULL);
    cap_reset(&c);
    /* ...and with them both requests go out. */
    ASSERT_EQ(
        KAMAK_OK,
        dispatch(
            srv, &c,
            "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/"
            "call\",\"params\":{\"name\":\"sample\",\"_meta\":{"
            "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
            "\"io.modelcontextprotocol/clientCapabilities\":{\"sampling\":{},\"roots\":{}}}}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"roots\":{\"method\":\"roots/list\"") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"method\":\"sampling/createMessage\"") != NULL);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(9, "require", "")));
    ASSERT_TRUE(strstr(cap_last(&c), "-32021") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"sampling\":{}") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"url\":{}") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

static kamak_status h_res_text(kamak_call *call, void *user)
{
    return kamak_call_add_resource_text(call, KAMAK_STR("x://a"), KAMAK_STR(""),
                                        kamak_str_from_cstr((const char *)user));
}

UTEST(server, descriptor_validation)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.fn = h_text;
    t.name = KAMAK_STR("hdr_ok");
    t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{"
                               "\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\"},"
                               "\"n\":{\"type\":\"integer\",\"x-mcp-header\":\"X-N\"}}}");
    t.annotations.title = KAMAK_STR("T");
    t.annotations.read_only = KAMAK_HINT_TRUE;
    t.annotations.destructive = KAMAK_HINT_FALSE;
    t.annotations.idempotent = KAMAK_HINT_TRUE;
    t.annotations.open_world = KAMAK_HINT_FALSE;
    t.icons = KAMAK_STR("[{\"src\":\"data:image/png;base64,AA==\",\"mimeType\":\"image/png\"}]");
    t.meta = KAMAK_STR("{\"m\":true}");
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));

    static const char *const bad_schemas[] = {
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\",\"x-mcp-header\":\"\"}}}",
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\",\"x-mcp-header\":\"has "
        "space\"}}}",
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"object\",\"x-mcp-header\":\"A\"}}}",
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"string\",\"x-mcp-header\":\"A\"},"
        "\"b\":{\"type\":\"string\",\"x-mcp-header\":\"a\"}}}",
        "{\"type\":\"object\",\"properties\":[]}",
        "[]",
    };
    for (size_t i = 0; i < sizeof bad_schemas / sizeof bad_schemas[0]; i++) {
        kamak_tool_def b = KAMAK_TOOL_DEF_INIT;
        b.fn = h_text;
        b.name = KAMAK_STR("bad");
        b.input_schema = kamak_str_from_cstr(bad_schemas[i]);
        EXPECT_NE(KAMAK_OK, kamak_server_add_tool(srv, &b));
    }
    kamak_tool_def bi = KAMAK_TOOL_DEF_INIT;
    bi.fn = h_text;
    bi.name = KAMAK_STR("bad_icons");
    bi.icons = KAMAK_STR("[{\"mimeType\":\"image/png\"}]");
    ASSERT_NE(KAMAK_OK, kamak_server_add_tool(srv, &bi));
    bi.icons = KAMAK_STR("{}");
    ASSERT_NE(KAMAK_OK, kamak_server_add_tool(srv, &bi));
    bi.icons = KAMAK_STR("");
    bi.meta = KAMAK_STR("[]");
    ASSERT_NE(KAMAK_OK, kamak_server_add_tool(srv, &bi));
    bi.meta = KAMAK_STR("");
    bi.output_schema = KAMAK_STR("[]"); /* must be a JSON object... */
    ASSERT_NE(KAMAK_OK, kamak_server_add_tool(srv, &bi));
    bi.output_schema = KAMAK_STR("{\"type\":\"array\"}"); /* ...but any schema (2026-07-28) */
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &bi));

    kamak_prompt_arg dup[2] = {{KAMAK_STR_INIT("a"), {NULL, 0}, {NULL, 0}, false},
                               {KAMAK_STR_INIT("a"), {NULL, 0}, {NULL, 0}, false}};
    kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
    p.name = KAMAK_STR("p");
    p.fn = h_text;
    p.args = dup;
    p.arg_count = 2;
    ASSERT_NE(KAMAK_OK, kamak_server_add_prompt(srv, &p));
    p.arg_count = 1;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_prompt(srv, &p));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, kamak_server_add_prompt(srv, &p));

    kamak_resource_template_def rt = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = KAMAK_STR("x://{a}");
    rt.name = KAMAK_STR("rt");
    rt.fn = h_res_text;
    rt.user = (void *)(uintptr_t)"template";
    ASSERT_EQ(KAMAK_OK, kamak_server_add_resource_template(srv, &rt));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, kamak_server_add_resource_template(srv, &rt));
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("x://a");
    r.name = KAMAK_STR("a");
    r.fn = h_res_text;
    r.user = (void *)(uintptr_t)"static";
    ASSERT_EQ(KAMAK_OK, kamak_server_add_resource(srv, &r));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, kamak_server_add_resource(srv, &r));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));

    capture c = {0};
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                       "}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"annotations\":{\"title\":\"T\",\"readOnlyHint\":true,"
                                     "\"destructiveHint\":false,\"idempotentHint\":true,"
                                     "\"openWorldHint\":false}") != NULL);
    ASSERT_TRUE(strstr(cap_last(&c), "\"_meta\":{\"m\":true}") != NULL);
    cap_reset(&c);
    /* A static resource wins over a template that also matches. */
    ASSERT_EQ(
        KAMAK_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/read\",\"params\":{" META
                 ",\"uri\":\"x://a\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"text\":\"static\"") != NULL);
    cap_reset(&c);
    ASSERT_EQ(
        KAMAK_OK,
        dispatch(srv, &c,
                 "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/read\",\"params\":{" META
                 ",\"uri\":\"x://b\"}}"));
    ASSERT_TRUE(strstr(cap_last(&c), "\"text\":\"template\"") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* ---- Option validation, state limits, legacy errors, allocator use ---------------------- */

UTEST(server, json_limits_struct_size_is_checked_at_create)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    kamak_json_limits lim = {.max_depth = 64}; /* struct_size left at 0 */
    o.limits = &lim;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(&o, &srv));
    EXPECT_TRUE(srv == NULL);
    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.struct_size = (uint32_t)(sizeof lim + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_create(&o, &srv));
    EXPECT_TRUE(srv == NULL);

    /* An older, shorter kamak_json_limits: only its own fields are read. */
    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.struct_size = (uint32_t)offsetof(kamak_json_limits, max_input_bytes);
    lim.max_depth = 4;       /* enough for the request below, not for six levels */
    lim.max_input_bytes = 1; /* beyond struct_size: ignored */
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    /* Copied by create: later changes to the caller's struct are not seen. */
    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.max_input_bytes = 1;
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c,
                                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\","
                                 "\"params\":{" META "}}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\"") != NULL);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, "[[[[[[1]]]]]]"));
    EXPECT_TRUE(strstr(cap_last(&c), "-32600") != NULL); /* the depth limit, not -32700 */
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* Sets a good state, then fails to replace it with one past max_state_bytes (8). */
static kamak_status h_state_keep(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_round(call) > 0) {
        const void *data = NULL;
        size_t len = 0;
        if (!kamak_call_state(call, &data, &len) || len != 4 || memcmp(data, "good", 4) != 0) {
            return kamak_call_fail(call, -32603, KAMAK_STR("state lost"), NULL);
        }
        return kamak_call_add_text(call, KAMAK_STR("kept"));
    }
    if (kamak_call_set_state(call, "good", 4) != KAMAK_OK ||
        kamak_call_set_state(call, "too long!", 9) != KAMAK_ERR_LIMIT_EXCEEDED) {
        return kamak_call_fail(call, -32603, KAMAK_STR("set_state"), NULL);
    }
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *schema = kamak_json_mut_object(b);
    kamak_status s = kamak_json_mut_obj_put(b, schema, KAMAK_STR("type"),
                                            kamak_json_mut_string(b, KAMAK_STR("object")));
    if (s == KAMAK_OK) {
        s = kamak_call_request_elicitation(call, KAMAK_STR("q"), KAMAK_STR("more?"), schema);
    }
    return s == KAMAK_OK ? KAMAK_INPUT_REQUIRED : s;
}

static kamak_server *state_server(size_t max_state_bytes, const char *name, kamak_handler_fn fn)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.max_state_bytes = max_state_bytes;
    kamak_server *srv = new_server(&o);
    if (srv == NULL || add_tool(srv, name, fn, NULL) != KAMAK_OK ||
        kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

UTEST(server, failed_state_replacement_keeps_the_earlier_state)
{
    kamak_server *srv = state_server(8, "ask", h_state_keep);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    char state[1024];
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, ASK(1)));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, state, NULL));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"kept\"") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, state_limit_near_size_max_does_not_wrap)
{
    kamak_server *srv = state_server(SIZE_MAX, "ask", h_ask);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    char state[1024];
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, ASK(1)));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, state, NULL));
    EXPECT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") == NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "\"resultType\":\"input_required\"") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

static kamak_status legacy_send(kamak_server *srv, kamak_session *s, capture *c, const char *json)
{
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = kamak_str_from_cstr(json);
    in.session = s;
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, c};
    return kamak_server_dispatch(srv, &in, &sink);
}

UTEST(server, legacy_missing_capability_is_invalid_params)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "require", h_require, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_session *s = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c,
                                    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                    "\"params\":{\"protocolVersion\":\"2025-11-25\","
                                    "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                                    "\"version\":\"1\"}}}"));
    ASSERT_TRUE(kamak_session_is_active(s));
    ASSERT_EQ(
        KAMAK_OK,
        legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c,
                                    "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                                    "\"params\":{\"name\":\"require\"}}"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(strstr(c.msgs[0], "\"code\":-32602") != NULL);
    EXPECT_TRUE(strstr(c.msgs[0], "\"requiredCapabilities\"") != NULL);
    EXPECT_EQ(0u, c.flags[0] & KAMAK_SINK_REJECTED); /* HTTP 200, as legacy errors travel */
    cap_reset(&c);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, legacy_session_keeps_the_capabilities_it_was_told)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "only", h_text, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_session *s = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
    capture c = {0};
    /* Answered before initialize too. */
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"ping\"}"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(strstr(c.msgs[0], "\"result\":{}") != NULL);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c,
                                    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                    "\"params\":{\"protocolVersion\":\"2025-11-25\","
                                    "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                                    "\"version\":\"1\"}}}"));
    ASSERT_TRUE(strstr(c.msgs[0], "\"tools\":{") != NULL);
    cap_reset(&c);
    /* The last tool goes: the session still has the capability, with an empty list. */
    ASSERT_EQ(KAMAK_OK, kamak_server_remove_tool(srv, KAMAK_STR("only")));
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(strstr(c.msgs[0], "\"tools\":[]") != NULL);
    cap_reset(&c);
    /* A session initialized now is not told about tools. */
    kamak_session *s2 = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s2));
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s2, &c,
                                    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                    "\"params\":{\"protocolVersion\":\"2025-11-25\","
                                    "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                                    "\"version\":\"1\"}}}"));
    EXPECT_TRUE(strstr(c.msgs[0], "\"tools\"") == NULL);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s2, &c, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}"));
    EXPECT_TRUE(strstr(c.msgs[0], "-32601") != NULL);
    cap_reset(&c);
    kamak_session_destroy(s2);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

/* ---- Batches (2025-03-26) --------------------------------------------------- */

#define INIT_AS(version)                                                                           \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":"     \
    "\"" version "\",\"capabilities\":{\"elicitation\":{}},\"clientInfo\":{\"name\":\"c\","        \
    "\"version\":\"1\"}}}"
#define PING(id) "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"ping\"}"
#define PONG(id) "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"result\":{}}"
#define RUN(id, tool)                                                                              \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"tools/call\",\"params\":{\"name\":\"" tool   \
    "\"}}"
#define CANCEL(id)                                                                                 \
    "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":" #id   \
    "}}"

/* Appends text to buf, a string of *len bytes; false if it does not fit. */
static bool append(char *buf, size_t cap, size_t *len, const char *text)
{
    size_t n = strlen(text);
    if (n >= cap - *len) {
        return false;
    }
    memcpy(buf + *len, text, n + 1);
    *len += n;
    return true;
}

/* A session of the given revision on a server with a few tools; NULL on failure. */
static kamak_session *batch_session(kamak_server *srv, const char *init)
{
    kamak_session *s = NULL;
    if (kamak_session_create(srv, &s) != KAMAK_OK) {
        return NULL;
    }
    capture c = {0};
    (void)legacy_send(srv, s, &c, init);
    cap_reset(&c);
    return s;
}

static kamak_server *batch_server(void)
{
    static kamak_status progress[6];
    kamak_server *srv = new_server(NULL);
    if (srv == NULL || add_tool(srv, "text", h_text, NULL) != KAMAK_OK ||
        add_tool(srv, "pending", h_pending, NULL) != KAMAK_OK ||
        add_tool(srv, "ask", h_ask, NULL) != KAMAK_OK ||
        add_tool(srv, "progress", h_progress, progress) != KAMAK_OK ||
        kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

UTEST(server, batch_is_answered_with_one_array)
{
    kamak_server *srv = batch_server();
    ASSERT_TRUE(srv != NULL);
    kamak_session *s = batch_session(srv, INIT_AS("2025-03-26"));
    ASSERT_TRUE(kamak_session_is_active(s));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s, &c,
                          "[" PING(2) ",{\"jsonrpc\":\"2.0\",\"method\":\"notifications/"
                                      "initialized\"}," RUN(3, "text") ",7," PING("x") "]"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ(KAMAK_SINK_FINAL, c.flags[0]);
    EXPECT_STREQ("[" PONG(2) ",{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"content\":[{\"type\":"
                             "\"text\",\"text\":\"ok\"}]}},{\"jsonrpc\":\"2.0\",\"error\":{"
                             "\"code\":-32600,\"message\":\"Invalid Request: message must be a "
                             "JSON object\"}}," PONG("x") "]",
                 c.msgs[0]);
    cap_reset(&c);
    /* One request: an array still. */
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, "[" PING(4) "]"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_STREQ("[" PONG(4) "]", c.msgs[0]);
    cap_reset(&c);
    /* An error in it is not an error of the batch: no HTTP error status. */
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, "[[]]"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_EQ(KAMAK_SINK_FINAL, c.flags[0]);
    EXPECT_TRUE(strncmp(c.msgs[0], "[{", 2) == 0);
    EXPECT_TRUE(strstr(c.msgs[0], "-32600") != NULL);
    cap_reset(&c);
    /* Nothing to answer. */
    ASSERT_EQ(
        KAMAK_OK,
        legacy_send(srv, s, &c, "[" CANCEL(9) ",{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}]"));
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)1, c.done);
    cap_reset(&c);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, batch_is_refused_where_there_are_none)
{
    kamak_server *srv = batch_server();
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    /* Other revisions, and a session that is not initialized. */
    static const char *const inits[] = {INIT_AS("2025-06-18"), INIT_AS("2025-11-25"), PING(1)};
    for (size_t i = 0; i < sizeof inits / sizeof inits[0]; i++) {
        kamak_session *s = batch_session(srv, inits[i]);
        ASSERT_TRUE(s != NULL);
        ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, "[" INIT_AS("2025-03-26") "]"));
        EXPECT_EQ(i < 2, kamak_session_is_active(s));
        ASSERT_EQ((size_t)1, c.count);
        EXPECT_TRUE(strstr(c.msgs[0], "batch requests are not supported") != NULL);
        EXPECT_EQ(KAMAK_SINK_FINAL | KAMAK_SINK_REJECTED, c.flags[0]);
        cap_reset(&c);
        kamak_session_destroy(s);
    }
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, "[" PING(1) "]"));
    EXPECT_TRUE(strstr(cap_last(&c), "batch requests are not supported") != NULL);
    cap_reset(&c);

    kamak_session *s = batch_session(srv, INIT_AS("2025-03-26"));
    ASSERT_TRUE(s != NULL);
    /* initialize must not be in a batch; the session is initialized already. */
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, "[" INIT_AS("2025-03-26") "]"));
    EXPECT_TRUE(strstr(cap_last(&c), "-32600") != NULL);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, "[]"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(c.msgs[0][0] == '{');
    EXPECT_TRUE(strstr(c.msgs[0], "the batch is empty") != NULL);
    EXPECT_EQ(KAMAK_SINK_FINAL | KAMAK_SINK_REJECTED, c.flags[0]);
    cap_reset(&c);
    /* 100 messages are taken, 101 are not. */
    for (size_t n = 100; n <= 101; n++) {
        static char big[8192];
        size_t len = 0;
        for (size_t i = 0; i < n; i++) {
            ASSERT_TRUE(append(big, sizeof big, &len, i == 0 ? "[" : ","));
            ASSERT_TRUE(append(big, sizeof big, &len, PING(5)));
        }
        ASSERT_TRUE(append(big, sizeof big, &len, "]"));
        ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, big));
        ASSERT_EQ((size_t)1, c.count);
        EXPECT_EQ(n == 101, strstr(c.msgs[0], "too many messages in the batch") != NULL);
        EXPECT_EQ(n == 100, strstr(c.msgs[0], PONG(5)) != NULL);
        cap_reset(&c);
    }
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, batch_waits_for_its_last_request)
{
    kamak_server *srv = batch_server();
    ASSERT_TRUE(srv != NULL);
    kamak_session *s = batch_session(srv, INIT_AS("2025-03-26"));
    ASSERT_TRUE(s != NULL);
    capture c = {0};
    ASSERT_EQ(KAMAK_PENDING, legacy_send(srv, s, &c, "[" RUN(2, "pending") "," PING(3) "]"));
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)0, c.done);
    kamak_call_complete(g_pending, KAMAK_OK);
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_STREQ("[" PONG(3) ",{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"content\":[]}}]",
                 c.msgs[0]);
    cap_reset(&c);
    /* A request cancelled meanwhile is left out, also when nothing else is left. */
    ASSERT_EQ(KAMAK_PENDING, legacy_send(srv, s, &c, "[" RUN(4, "pending") "," PING(5) "]"));
    capture other = {0};
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &other, CANCEL(4)));
    kamak_call_complete(g_pending, KAMAK_OK);
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_STREQ("[" PONG(5) "]", c.msgs[0]);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_PENDING, legacy_send(srv, s, &c, "[" RUN(6, "pending") "," CANCEL(6) "]"));
    kamak_call_complete(g_pending, KAMAK_OK);
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)1, c.done);
    cap_reset(&c);

    /* Notifications and input requests go out at once, before the array. */
    ASSERT_EQ(KAMAK_PENDING,
              legacy_send(srv, s, &c,
                          "[{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{"
                          "\"name\":\"progress\",\"_meta\":{\"progressToken\":\"p\"}}}," RUN(
                              8, "ask") "]"));
    ASSERT_GE(c.count, (size_t)2);
    for (size_t i = 0; i < c.count; i++) {
        EXPECT_EQ(0u, c.flags[i]);
        EXPECT_TRUE(c.msgs[i][0] == '{');
    }
    EXPECT_TRUE(strstr(c.msgs[0], "notifications/progress") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "elicitation/create") != NULL);
    size_t before = c.count;
    /* The answer may come in a batch too. */
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &other,
                                    "[{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":-1,"
                                    "\"message\":\"refused\"}}]"));
    EXPECT_EQ((size_t)0, other.count);
    ASSERT_EQ(before + 1, c.count);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ(KAMAK_SINK_FINAL, c.flags[before]);
    EXPECT_TRUE(strncmp(c.msgs[before], "[{\"jsonrpc\":\"2.0\",\"id\":7,\"result\"", 32) == 0);
    EXPECT_TRUE(strstr(c.msgs[before], "{\"jsonrpc\":\"2.0\",\"id\":8,\"error\"") != NULL);
    cap_reset(&c);
    cap_reset(&other);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, batch_oom_sweep)
{
    long completed = 0;
    for (long fail = 0; fail < 100000; fail++) {
        test_alloc ta;
        test_alloc_init(&ta, fail);
        kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
        o.allocator = &ta.base;
        o.info.name = KAMAK_STR("t");
        o.info.version = KAMAK_STR("1");
        kamak_server *srv = NULL;
        if (kamak_server_create(&o, &srv) == KAMAK_OK) {
            kamak_session *s = NULL;
            if (add_tool(srv, "text", h_text, NULL) == KAMAK_OK &&
                kamak_server_start(srv) == KAMAK_OK) {
                s = batch_session(srv, INIT_AS("2025-03-26"));
            }
            if (s != NULL && kamak_session_is_active(s)) {
                capture c = {0};
                kamak_status st =
                    legacy_send(srv, s, &c, "[" PING(2) "," RUN(3, "text") "," PING(4) "]");
                if (st == KAMAK_ERR_NO_MEMORY) {
                    ASSERT_EQ((size_t)0, c.count + c.done);
                } else {
                    /* Every response gets out, in the array or on its own. */
                    ASSERT_EQ(KAMAK_OK, st);
                    ASSERT_EQ((size_t)1, c.done);
                    size_t answers = 0;
                    for (size_t i = 0; i < c.count; i++) {
                        for (const char *p = c.msgs[i]; (p = strstr(p, "\"jsonrpc\"")) != NULL;
                             p++) {
                            answers++;
                        }
                    }
                    /* One error without an id if the batch as a whole was not read. */
                    bool named = strstr(cap_last(&c), "\"id\":") != NULL;
                    ASSERT_EQ(named ? (size_t)3 : (size_t)1, answers);
                }
                cap_reset(&c);
            }
            kamak_session_destroy(s);
            kamak_server_destroy(srv);
        }
        ASSERT_EQ(0, ta.live);
        if (ta.failures == 0) {
            completed = fail;
            break;
        }
    }
    ASSERT_GT(completed, 10);
}

#if !defined(_WIN32)
UTEST(server, batch_completes_from_threads)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "bg", h_collect, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_session *s = batch_session(srv, INIT_AS("2025-03-26"));
    ASSERT_TRUE(s != NULL);
    char body[1024];
    size_t len = 0;
    for (int i = 0; i < THREADS; i++) {
        char run[128];
        (void)snprintf(run, sizeof run,
                       "%c{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/call\","
                       "\"params\":{\"name\":\"bg\"}}",
                       i == 0 ? '[' : ',', i + 2);
        ASSERT_TRUE(append(body, sizeof body, &len, run));
    }
    ASSERT_TRUE(append(body, sizeof body, &len, "]"));
    locked_capture lc;
    memset(&lc, 0, sizeof lc);
    pthread_mutex_init(&lc.lock, NULL);
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = kamak_str_from_cstr(body);
    in.session = s;
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), locked_send, locked_done, &lc};
    g_call_count = 0;
    ASSERT_EQ(KAMAK_PENDING, kamak_server_dispatch(srv, &in, &sink));
    ASSERT_EQ((size_t)THREADS, g_call_count);
    pthread_t th[THREADS];
    for (int i = 0; i < THREADS; i++) {
        ASSERT_EQ(0, pthread_create(&th[i], NULL, complete_thread, g_calls[i]));
    }
    for (int i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
    }
    ASSERT_EQ((size_t)1, lc.c.done);
    ASSERT_EQ((size_t)1, lc.c.count);
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_OK,
              kamak_json_parse(lc.c.msgs[0], strlen(lc.c.msgs[0]), NULL, NULL, &doc, NULL));
    EXPECT_EQ((size_t)THREADS, kamak_json_size(kamak_json_doc_root(doc)));
    kamak_json_doc_free(doc);
    cap_reset(&lc.c);
    pthread_mutex_destroy(&lc.lock);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}
#endif

/* Records the subscribe_check calls; refuses everything outside "x://pub". */
typedef struct sub_seen {
    int calls;
    char principal[16];
    char scopes[16];
} sub_seen;

static void copy_str(char *dst, size_t cap, kamak_str s)
{
    size_t n = s.len < cap - 1 ? s.len : cap - 1;
    if (n != 0) {
        memcpy(dst, s.ptr, n);
    }
    dst[n] = '\0';
}

static bool sub_check(void *user, kamak_str uri, kamak_str principal, kamak_str scopes)
{
    sub_seen *w = user;
    w->calls++;
    copy_str(w->principal, sizeof w->principal, principal);
    copy_str(w->scopes, sizeof w->scopes, scopes);
    return kamak_str_eq(uri, KAMAK_STR("x://pub"));
}

static kamak_status send_as(kamak_server *srv, kamak_session *s, kamak_conn *conn, capture *c,
                            const char *json)
{
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = kamak_str_from_cstr(json);
    in.session = s;
    in.conn = conn;
    in.principal = KAMAK_STR("alice");
    in.scopes = KAMAK_STR("read");
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, c};
    return kamak_server_dispatch(srv, &in, &sink);
}

UTEST(server, subscribe_check_decides_which_uris_are_watched)
{
    sub_seen w;
    memset(&w, 0, sizeof w);
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.resource_updates = true;
    o.list_changed = KAMAK_LIST_TOOLS;
    o.subscribe_check = sub_check;
    o.subscribe_user = &w;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));

    /* resources/subscribe in a session of 2025-11-25. */
    kamak_session *s = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
    capture notes = {0};
    kamak_sink note_sink = {(uint32_t)sizeof(kamak_sink), cap_send, NULL, &notes};
    kamak_session_set_sink(s, &note_sink);
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, send_as(srv, s, NULL, &c,
                                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                "\"params\":{\"protocolVersion\":\"2025-11-25\","
                                "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                                "\"version\":\"1\"}}}"));
    ASSERT_EQ(KAMAK_OK, send_as(srv, s, NULL, &c,
                                "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, send_as(srv, s, NULL, &c,
                                "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/subscribe\","
                                "\"params\":{\"uri\":\"x://secret\"}}"));
    ASSERT_EQ((size_t)1, c.count);
    /* The same answer as an unknown resource. */
    EXPECT_TRUE(strstr(c.msgs[0], "\"code\":-32602") != NULL);
    EXPECT_TRUE(strstr(c.msgs[0], "\"message\":\"Resource not found\"") != NULL);
    EXPECT_TRUE(strstr(c.msgs[0], "\"data\":{\"uri\":\"x://secret\"}") != NULL);
    EXPECT_EQ(1, w.calls);
    EXPECT_STREQ("alice", w.principal);
    EXPECT_STREQ("read", w.scopes);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, send_as(srv, s, NULL, &c,
                                "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/subscribe\","
                                "\"params\":{\"uri\":\"x://pub\"}}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\":{}") != NULL);
    EXPECT_EQ(2, w.calls);
    cap_reset(&c);
    /* Unsubscribing is never refused, and does not ask. */
    ASSERT_EQ(KAMAK_OK,
              send_as(srv, s, NULL, &c,
                      "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"resources/unsubscribe\","
                      "\"params\":{\"uri\":\"x://secret\"}}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\":{}") != NULL);
    EXPECT_EQ(2, w.calls);
    cap_reset(&c);

    /* subscriptions/listen: a refused URI is left out of the acknowledged filter. */
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    capture l = {0};
    ASSERT_EQ(KAMAK_PENDING,
              send_as(srv, NULL, conn, &l,
                      "{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":\"subscriptions/listen\","
                      "\"params\":{" META ",\"notifications\":{\"resourceSubscriptions\":"
                      "[\"x://secret\",\"x://pub\"]}}}"));
    ASSERT_EQ((size_t)1, l.count);
    EXPECT_TRUE(strstr(l.msgs[0], "\"resourceSubscriptions\":[\"x://pub\"]") != NULL);
    EXPECT_EQ(4, w.calls);

    /* Only the accepted URI is watched, by the session and by the stream. */
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("x://secret")));
    EXPECT_EQ((size_t)0, notes.count);
    EXPECT_EQ((size_t)1, l.count);
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("x://pub")));
    EXPECT_EQ((size_t)1, notes.count);
    EXPECT_EQ((size_t)2, l.count);

    kamak_conn_end_subscriptions(conn);
    kamak_conn_destroy(conn);
    cap_reset(&l);
    kamak_session_destroy(s);
    cap_reset(&notes);
    kamak_server_destroy(srv);
}

/* Frees through malloc, and notes a freed block that holds an "Unknown tool: " message. */
static int g_message_freed;
static void *msg_alloc(void *ctx, size_t size)
{
    (void)ctx;
    return calloc(size < 16 ? 16 : size, 1); /* msg_free may compare 14 bytes */
}
static void *msg_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size)
{
    (void)ctx;
    (void)old_size;
    return realloc(ptr, new_size < 16 ? 16 : new_size);
}
static void msg_free(void *ctx, void *ptr)
{
    (void)ctx;
    if (strncmp((const char *)ptr, "Unknown tool: ", 14) == 0) {
        g_message_freed++;
    }
    free(ptr);
}

UTEST(server, error_messages_use_the_server_allocator)
{
    kamak_allocator alloc = {msg_alloc, msg_realloc, msg_free, NULL};
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.allocator = &alloc;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "text", h_text, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    g_message_freed = 0;
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(1, "nope", "")));
    EXPECT_TRUE(strstr(cap_last(&c), "Unknown tool: nope") != NULL);
    EXPECT_EQ(1, g_message_freed);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* ---- OpenTelemetry trace context and _meta -------------------------------------- */

typedef struct trace_seen {
    bool found;
    char traceparent[128];
    char tracestate[128];
    char baggage[128];
    bool has_meta;
    bool has_extension;
} trace_seen;

static kamak_status h_trace(kamak_call *call, void *user)
{
    trace_seen *seen = user;
    memset(seen, 0, sizeof *seen);
    kamak_trace_context t;
    seen->found = kamak_call_trace_context(call, &t);
    copy_str(seen->traceparent, sizeof seen->traceparent, t.traceparent);
    copy_str(seen->tracestate, sizeof seen->tracestate, t.tracestate);
    copy_str(seen->baggage, sizeof seen->baggage, t.baggage);
    const kamak_json *meta = kamak_call_meta(call);
    seen->has_meta = meta != NULL;
    seen->has_extension = kamak_json_obj_get(meta, KAMAK_STR("com.example/flag")) != NULL;
    return kamak_call_add_text(call, KAMAK_STR("ok"));
}

#define TP "00-0af7651916cd43dd8448eb211c80319c-00f067aa0ba902b7-01"
#define TRACE_CALL(id, extra)                                                                      \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id                                                             \
    ",\"method\":\"tools/call\",\"params\":{\"name\":\"trace\","                                   \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":{}" extra "}}}"

UTEST(server, trace_context_and_meta_reach_the_handler)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    trace_seen seen;
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "trace", h_trace, &seen));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};

    /* All three, plus an extension key. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c,
                                 TRACE_CALL(1, ",\"traceparent\":\"" TP "\",\"tracestate\":"
                                               "\"rojo=00f067aa0ba902b7,congo=t61rcWkgMzE\","
                                               "\"baggage\":\"userId=alice, isProduction=false\","
                                               "\"com.example/flag\":true")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"ok\"") != NULL);
    EXPECT_TRUE(seen.found);
    EXPECT_STREQ(TP, seen.traceparent);
    EXPECT_STREQ("rojo=00f067aa0ba902b7,congo=t61rcWkgMzE", seen.tracestate);
    EXPECT_STREQ("userId=alice, isProduction=false", seen.baggage);
    EXPECT_TRUE(seen.has_meta);
    EXPECT_TRUE(seen.has_extension);
    cap_reset(&c);

    /* An all-zero trace-id: the traceparent and its tracestate are dropped, the
     * baggage stays, and the request still succeeds. */
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       TRACE_CALL(2, ",\"traceparent\":\"00-"
                                     "00000000000000000000000000000000-00f067aa0ba902b7-"
                                     "01\",\"tracestate\":\"rojo=1\",\"baggage\":\"k=v\"")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"ok\"") != NULL);
    EXPECT_FALSE(seen.found);
    EXPECT_STREQ("", seen.traceparent);
    EXPECT_STREQ("", seen.tracestate);
    EXPECT_STREQ("k=v", seen.baggage);
    cap_reset(&c);

    /* A good traceparent keeps going without a bad tracestate or baggage. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c,
                                 TRACE_CALL(3, ",\"traceparent\":\"" TP "\",\"tracestate\":"
                                               "\"Bad Key=1\",\"baggage\":\"no-equals\"")));
    EXPECT_TRUE(seen.found);
    EXPECT_STREQ(TP, seen.traceparent);
    EXPECT_STREQ("", seen.tracestate);
    EXPECT_STREQ("", seen.baggage);
    cap_reset(&c);

    /* Not strings; a future version with an extra field is accepted. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, TRACE_CALL(4, ",\"traceparent\":7,\"baggage\":{}")));
    EXPECT_FALSE(seen.found);
    EXPECT_STREQ("", seen.baggage);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       TRACE_CALL(5, ",\"traceparent\":\"cc-0af7651916cd43dd8448eb211c80319c-"
                                     "00f067aa0ba902b7-01-what-comes-next\"")));
    EXPECT_TRUE(seen.found);
    cap_reset(&c);

    /* No trace keys. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, TRACE_CALL(6, "")));
    EXPECT_FALSE(seen.found);
    EXPECT_TRUE(seen.has_meta);
    EXPECT_FALSE(seen.has_extension);
    cap_reset(&c);

    kamak_trace_context t;
    EXPECT_FALSE(kamak_call_trace_context(NULL, &t));
    EXPECT_EQ(0u, t.traceparent.len);
    EXPECT_FALSE(kamak_call_trace_context(NULL, NULL));
    EXPECT_TRUE(kamak_call_meta(NULL) == NULL);
    kamak_server_destroy(srv);
}

/* ---- Deprecation hook ------------------------------------------------------------- */

typedef struct dep_log {
    unsigned count[8];
    unsigned total;
    char last[256];
} dep_log;

static void on_dep(void *user, kamak_deprecation feature, kamak_str detail)
{
    dep_log *d = user;
    if ((unsigned)feature < 8) {
        d->count[feature]++;
    }
    d->total++;
    copy_str(d->last, sizeof d->last, detail);
}

static kamak_status h_deprecated_inputs(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_round(call) > 0) {
        return kamak_call_add_text(call, KAMAK_STR("done"));
    }
    kamak_json_builder *b = kamak_call_builder(call);
    TRY(kamak_call_request_input(call, KAMAK_STR("r"), KAMAK_STR("roots/list"), NULL));
    kamak_json_mut *params = kamak_json_mut_object(b);
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("maxTokens"), kamak_json_mut_int64(b, 10)));
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("messages"), kamak_json_mut_array(b)));
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("includeContext"),
                               kamak_json_mut_string(b, KAMAK_STR("thisServer"))));
    TRY(kamak_call_request_input(call, KAMAK_STR("s"), KAMAK_STR("sampling/createMessage"),
                                 params));
    return KAMAK_INPUT_REQUIRED;
}

static kamak_status h_sample_none(kamak_call *call, void *user)
{
    (void)user;
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *params = kamak_json_mut_object(b);
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("maxTokens"), kamak_json_mut_int64(b, 10)));
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("messages"), kamak_json_mut_array(b)));
    TRY(kamak_json_mut_obj_put(b, params, KAMAK_STR("includeContext"),
                               kamak_json_mut_string(b, KAMAK_STR("none"))));
    TRY(kamak_call_request_input(call, KAMAK_STR("s"), KAMAK_STR("sampling/createMessage"),
                                 params));
    return KAMAK_INPUT_REQUIRED;
}

#define DEP_CALL(id, name)                                                                         \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"tools/call\",\"params\":{\"name\":\"" name   \
    "\",\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                    \
    "\"io.modelcontextprotocol/clientCapabilities\":{\"sampling\":{},\"roots\":{}}}}}"

UTEST(server, deprecation_hook_reports_each_feature_once)
{
    EXPECT_STREQ("roots", kamak_deprecation_name(KAMAK_DEPRECATION_ROOTS));
    EXPECT_STREQ("dynamic-client-registration",
                 kamak_deprecation_name(KAMAK_DEPRECATION_DYNAMIC_CLIENT_REGISTRATION));
    EXPECT_TRUE(kamak_deprecation_name((kamak_deprecation)0) == NULL);
    EXPECT_TRUE(kamak_deprecation_name((kamak_deprecation)99) == NULL);

    /* Without logging nothing is reported at create. */
    dep_log d;
    memset(&d, 0, sizeof d);
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.on_deprecation = on_dep;
    o.deprecation_user = &d;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    EXPECT_EQ(0u, d.total);
    kamak_server_destroy(srv);

    o.logging = true;
    srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_LOGGING]);
    EXPECT_TRUE(strstr(d.last, "logging") != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "inputs", h_deprecated_inputs, NULL));
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "none", h_sample_none, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};

    /* includeContext "none" is not deprecated. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, DEP_CALL(1, "none")));
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_SAMPLING]);
    EXPECT_EQ(0u, d.count[KAMAK_DEPRECATION_SAMPLING_INCLUDE_CONTEXT]);
    cap_reset(&c);
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, DEP_CALL(2, "inputs")));
        EXPECT_TRUE(strstr(cap_last(&c), "input_required") != NULL);
        cap_reset(&c);
    }
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_ROOTS]);
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_SAMPLING]);
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_SAMPLING_INCLUDE_CONTEXT]);
    EXPECT_EQ(1u, d.count[KAMAK_DEPRECATION_LOGGING]);
    EXPECT_EQ(4u, d.total);
    kamak_server_destroy(srv);
}

UTEST(server, malformed_responses_get_no_reply)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    static const char *const responses[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":3}",
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"error\":{\"code\":\"x\",\"message\":\"m\"}}",
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{},\"error\":{}}",
        "{\"jsonrpc\":\"1.0\",\"id\":5,\"result\":{}}",
        "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,\"message\":\"m\"}}",
    };
    capture c = {0};
    for (size_t i = 0; i < sizeof responses / sizeof responses[0]; i++) {
        cap_reset(&c);
        EXPECT_EQ(KAMAK_OK, dispatch(srv, &c, responses[i]));
        EXPECT_EQ(0u, c.count);
        EXPECT_EQ(1u, c.done);
    }
    /* A malformed request is still answered. */
    cap_reset(&c);
    EXPECT_EQ(KAMAK_OK, dispatch(srv, &c, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":3}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"id\":5") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "-32600") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* ---- Tool argument validation (validate_tool_arguments) -------------------------------- */

#define SEARCH_SCHEMA                                                                              \
    "{\"type\":\"object\",\"properties\":{"                                                        \
    "\"query\":{\"type\":\"string\",\"minLength\":1,\"x-mcp-header\":\"Query\"},"                  \
    "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":50}},"                              \
    "\"required\":[\"query\"],\"additionalProperties\":false}"

static kamak_status h_count(kamak_call *call, void *user)
{
    (*(int *)user)++;
    return kamak_call_add_text(call, KAMAK_STR("ran"));
}

static kamak_status add_schema_tool(kamak_server *srv, const char *name, const char *schema,
                                    const char *output_schema, int *runs)
{
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = kamak_str_from_cstr(name);
    t.input_schema = kamak_str_from_cstr(schema);
    t.output_schema = kamak_str_from_cstr(output_schema);
    t.fn = h_count;
    t.user = runs;
    return kamak_server_add_tool(srv, &t);
}

static kamak_server *validating_server(const kamak_schema_options *so)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.validate_tool_arguments = true;
    o.tool_schema_options = so;
    return new_server(&o);
}

UTEST(server, tool_arguments_are_validated_before_the_handler)
{
    kamak_server *srv = validating_server(NULL);
    ASSERT_TRUE(srv != NULL);
    int runs = 0;
    ASSERT_EQ(KAMAK_OK, add_schema_tool(srv, "search", SEARCH_SCHEMA, "", &runs));
    ASSERT_EQ(KAMAK_OK,
              add_schema_tool(srv, "typed", SEARCH_SCHEMA, "{\"type\":\"object\"}", &runs));
    ASSERT_EQ(KAMAK_OK, add_schema_tool(srv, "free", "", "", &runs));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};

    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c, CALL(1, "search", ",\"arguments\":{\"query\":\"q\",\"limit\":5}")));
    EXPECT_EQ(1, runs);
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"ran\"") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "isError") == NULL);
    cap_reset(&c);

    /* Every violation is listed, and the handler does not run. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c,
                                 CALL(2, "search",
                                      ",\"arguments\":{\"query\":\"\",\"limit\":0,\"x\":true}")));
    EXPECT_EQ(1, runs);
    EXPECT_STREQ(
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"content\":[{\"type\":\"text\","
        "\"text\":\"Invalid arguments for tool search:\\n"
        "arguments/query: 0 characters, at least 1 allowed\\n"
        "arguments/limit: 0 is less than the minimum 1\\n"
        "arguments/x: unexpected property\"}],\"isError\":true,\"resultType\":\"complete\","
        "\"_meta\":{\"io.modelcontextprotocol/serverInfo\":{\"name\":\"t\","
        "\"version\":\"1\"}}}}",
        cap_last(&c));
    cap_reset(&c);

    /* Missing arguments are checked as an empty object. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(3, "search", "")));
    EXPECT_EQ(1, runs);
    EXPECT_TRUE(strstr(cap_last(&c), "arguments: missing required property") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "\"isError\":true") != NULL);
    cap_reset(&c);

    /* A tool with an output schema still answers a tool error, not an internal error. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(4, "typed", ",\"arguments\":{\"limit\":\"9\"}")));
    EXPECT_EQ(1, runs);
    EXPECT_TRUE(strstr(cap_last(&c), "\"isError\":true") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "arguments/limit: expected integer, got string") != NULL);
    cap_reset(&c);

    /* Without an input schema, any object is accepted. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(5, "free", ",\"arguments\":{\"a\":[1]}")));
    EXPECT_EQ(2, runs);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, tool_argument_problems_are_capped)
{
    kamak_server *srv = validating_server(NULL);
    ASSERT_TRUE(srv != NULL);
    int runs = 0;
    ASSERT_EQ(KAMAK_OK, add_schema_tool(srv, "closed",
                                        "{\"type\":\"object\",\"maxProperties\":0,"
                                        "\"additionalProperties\":false}",
                                        "", &runs));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    /* 20 unexpected properties and maxProperties: 21 violations, 16 listed. */
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       CALL(1, "closed",
                            ",\"arguments\":{\"a\":1,\"b\":1,\"c\":1,\"d\":1,\"e\":1,\"f\":1,"
                            "\"g\":1,\"h\":1,\"i\":1,\"j\":1,\"k\":1,\"l\":1,\"m\":1,\"n\":1,"
                            "\"o\":1,\"p\":1,\"q\":1,\"r\":1,\"s\":1,\"t\":1}")));
    EXPECT_EQ(0, runs);
    const char *msg = cap_last(&c);
    EXPECT_TRUE(strstr(msg, "\\nand 5 more\"") != NULL);
    size_t lines = 0;
    for (const char *p = msg; (p = strstr(p, "\\narguments")) != NULL; p++) {
        lines++;
    }
    EXPECT_EQ((size_t)16, lines);
    cap_reset(&c);
    kamak_server_destroy(srv);

    /* A validation limit is a tool error too. */
    kamak_schema_options so = KAMAK_SCHEMA_OPTIONS_INIT;
    so.max_steps = 1;
    srv = validating_server(&so);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_schema_tool(srv, "search", SEARCH_SCHEMA, "", &runs));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(2, "search", ",\"arguments\":{\"query\":\"q\"}")));
    EXPECT_EQ(0, runs);
    EXPECT_TRUE(strstr(cap_last(&c), "Invalid arguments for tool search:\\narguments: too deeply "
                                     "nested or too complex to check\"") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "\"isError\":true") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, tool_schemas_are_compiled_at_registration)
{
    int runs = 0;
    const char *pattern = "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\","
                          "\"pattern\":\"^[a-z]+$\",\"maxLength\":3}}}";
    /* Without the option, schemas are passed through and arguments reach the handler. */
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_schema_tool(srv, "p", pattern, "", &runs));
    ASSERT_EQ(KAMAK_OK,
              add_schema_tool(srv, "r", "{\"type\":\"object\",\"$ref\":\"#/$defs/x\"}", "", &runs));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(1, "p", ",\"arguments\":{\"id\":\"TOOLONG\"}")));
    EXPECT_EQ(1, runs);
    cap_reset(&c);
    kamak_server_destroy(srv);

    /* With it, a schema that does not compile fails the registration. */
    srv = validating_server(NULL);
    ASSERT_TRUE(srv != NULL);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, add_schema_tool(srv, "p", pattern, "", &runs));
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND,
              add_schema_tool(srv, "r", "{\"type\":\"object\",\"$ref\":\"#/$defs/x\"}", "", &runs));
    EXPECT_EQ(KAMAK_ERR_PARSE,
              add_schema_tool(srv, "m", "{\"type\":\"object\",\"minProperties\":-1}", "", &runs));
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, kamak_server_remove_tool(srv, KAMAK_STR("p")));
    kamak_server_destroy(srv);

    /* Unknown keywords can be ignored instead; the rest of the schema is still checked. */
    kamak_schema_options so = KAMAK_SCHEMA_OPTIONS_INIT;
    so.unknown_keywords = KAMAK_SCHEMA_UNKNOWN_IGNORE;
    srv = validating_server(&so);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_schema_tool(srv, "p", pattern, "", &runs));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(2, "p", ",\"arguments\":{\"id\":\"TOOLONG\"}")));
    EXPECT_EQ(1, runs);
    EXPECT_TRUE(strstr(cap_last(&c), "arguments/id: 7 characters, at most 3 allowed") != NULL);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(3, "p", ",\"arguments\":{\"id\":\"ABC\"}")));
    EXPECT_EQ(2, runs);
    cap_reset(&c);
    kamak_server_destroy(srv);

    /* The schema options are checked at create. */
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.validate_tool_arguments = true;
    o.tool_schema_options = &so;
    so.max_depth = 5000;
    srv = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(&o, &srv));
    EXPECT_TRUE(srv == NULL);
    so.max_depth = 0;
    so.struct_size = (uint32_t)sizeof so + 8;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_create(&o, &srv));
    so.struct_size = 2;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(&o, &srv));
    /* Ignored without validate_tool_arguments. */
    o.validate_tool_arguments = false;
    EXPECT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    kamak_server_destroy(srv);
}

UTEST(server, legacy_tool_arguments_are_validated_too)
{
    kamak_server *srv = validating_server(NULL);
    ASSERT_TRUE(srv != NULL);
    int runs = 0;
    ASSERT_EQ(KAMAK_OK, add_schema_tool(srv, "search", SEARCH_SCHEMA, "", &runs));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_session *s = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c,
                                    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                                    "\"params\":{\"protocolVersion\":\"2025-11-25\","
                                    "\"capabilities\":{},\"clientInfo\":{\"name\":\"c\","
                                    "\"version\":\"1\"}}}"));
    ASSERT_EQ(
        KAMAK_OK,
        legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s, &c,
                          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                          "\"params\":{\"name\":\"search\",\"arguments\":{\"query\":7}}}"));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"content\":[{\"type\":\"text\","
                 "\"text\":\"Invalid arguments for tool search:\\n"
                 "arguments/query: expected string, got integer\"}],\"isError\":true}}",
                 c.msgs[0]);
    EXPECT_EQ(0, runs);
    cap_reset(&c);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, tool_argument_validation_oom_sweep)
{
    static const char *const requests[] = {
        CALL(1, "search", ",\"arguments\":{\"query\":\"q\"}"),
        CALL(2, "search", ",\"arguments\":{\"query\":\"\",\"limit\":99,\"z\":1}"),
        CALL(3, "search", ""),
    };
    long completed = 0;
    for (long fail = 0; fail < 100000; fail++) {
        test_alloc ta;
        test_alloc_init(&ta, fail);
        kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
        o.allocator = &ta.base;
        o.info.name = KAMAK_STR("t");
        o.info.version = KAMAK_STR("1");
        o.validate_tool_arguments = true;
        kamak_server *srv = NULL;
        int runs = 0;
        if (kamak_server_create(&o, &srv) == KAMAK_OK) {
            if (add_schema_tool(srv, "search", SEARCH_SCHEMA, "", &runs) == KAMAK_OK &&
                kamak_server_start(srv) == KAMAK_OK) {
                for (size_t i = 0; i < sizeof requests / sizeof requests[0]; i++) {
                    capture c = {0};
                    kamak_status st = dispatch(srv, &c, requests[i]);
                    if (st == KAMAK_ERR_NO_MEMORY) {
                        ASSERT_EQ((size_t)0, c.count);
                    } else {
                        ASSERT_EQ(KAMAK_OK, st);
                        ASSERT_EQ((size_t)1, c.done);
                        ASSERT_LE(c.count, (size_t)1);
                        if (c.count == 1 && i > 0 && strstr(c.msgs[0], "\"result\"") != NULL) {
                            /* a rejected call never reaches the handler */
                            ASSERT_TRUE(strstr(c.msgs[0], "\"isError\":true") != NULL);
                        }
                    }
                    cap_reset(&c);
                }
                ASSERT_LE(runs, 1);
            }
            kamak_server_destroy(srv);
        }
        ASSERT_EQ(0, ta.live);
        if (ta.failures == 0) {
            completed = fail;
            break;
        }
    }
    ASSERT_GT(completed, 10);
}

/* ---- What the state is bound to, and input rounds in legacy sessions ----------------------- */

#define ASK_ARGS(args, extra)                                                                      \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{" META_ELICIT             \
    ",\"name\":\"ask\",\"arguments\":" args extra "}}"

/* Retries with the given arguments; true if the server takes the state. */
static bool state_accepted(kamak_server *srv, const char *state, const char *args)
{
    char req[2048];
    (void)snprintf(req, sizeof req,
                   ASK_ARGS("%s", ",\"inputResponses\":{\"q\":{\"action\":\"accept\"}},"
                                  "\"requestState\":\"%s\""),
                   args, state);
    capture c = {0};
    bool ok = dispatch(srv, &c, req) == KAMAK_OK &&
              strstr(cap_last(&c), "\"resultType\":\"input_required\"") != NULL;
    if (!ok && strstr(cap_last(&c), "Invalid or expired requestState") == NULL) {
        (void)fprintf(stderr, "unexpected answer: %s\n", cap_last(&c));
        abort();
    }
    cap_reset(&c);
    return ok;
}

/* A state answers only the request it was issued for: any change to any argument refuses it. */
UTEST(server, mrtr_state_is_bound_to_every_argument)
{
    kamak_state_key k1 = {1, {0}};
    memset(k1.key, 0x11, sizeof k1.key);
    kamak_server *srv = mrtr_server(&k1, 1, 0);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    char state[1024];
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c,
                                 ASK_ARGS("{\"b\":true,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"x\","
                                          "\"a\":[1,[false,\"y\"]],\"key\":1,\"key2\":2}",
                                          "")));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);

    EXPECT_TRUE(state_accepted(srv, state,
                               "{\"b\":true,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"x\","
                               "\"a\":[1,[false,\"y\"]],\"key\":1,\"key2\":2}"));
    /* The order of the members and how a number is written do not matter. */
    EXPECT_TRUE(state_accepted(srv, state,
                               "{\"key2\":2,\"key\":1,\"a\":[1,[false,\"y\"]],\"s\":\"x\","
                               "\"i\":3,\"d\":15e-1,\"n\":null,\"b\":true}"));
    static const char *const changed[] = {
        /* a boolean, null, a fraction, an integer, a string */
        "{\"b\":false,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"x\",\"a\":[1,[false,\"y\"]],"
        "\"key\":1,\"key2\":2}",
        "{\"b\":true,\"n\":false,\"d\":1.5,\"i\":3,\"s\":\"x\",\"a\":[1,[false,\"y\"]],"
        "\"key\":1,\"key2\":2}",
        "{\"b\":true,\"n\":null,\"d\":1.25,\"i\":3,\"s\":\"x\",\"a\":[1,[false,\"y\"]],"
        "\"key\":1,\"key2\":2}",
        "{\"b\":true,\"n\":null,\"d\":1.5,\"i\":4,\"s\":\"x\",\"a\":[1,[false,\"y\"]],"
        "\"key\":1,\"key2\":2}",
        "{\"b\":true,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"z\",\"a\":[1,[false,\"y\"]],"
        "\"key\":1,\"key2\":2}",
        /* inside the arrays: a value, the order, the nesting */
        "{\"b\":true,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"x\",\"a\":[1,[true,\"y\"]],"
        "\"key\":1,\"key2\":2}",
        "{\"b\":true,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"x\",\"a\":[[false,\"y\"],1],"
        "\"key\":1,\"key2\":2}",
        "{\"b\":true,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"x\",\"a\":[1,false,\"y\"],"
        "\"key\":1,\"key2\":2}",
        /* keys where one is a prefix of the other: swapped values */
        "{\"b\":true,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"x\",\"a\":[1,[false,\"y\"]],"
        "\"key\":2,\"key2\":1}",
        /* a member missing, and one added */
        "{\"b\":true,\"d\":1.5,\"i\":3,\"s\":\"x\",\"a\":[1,[false,\"y\"]],\"key\":1,\"key2\":2}",
        "{\"b\":true,\"n\":null,\"d\":1.5,\"i\":3,\"s\":\"x\",\"a\":[1,[false,\"y\"]],"
        "\"key\":1,\"key2\":2,\"more\":{}}",
    };
    for (size_t i = 0; i < sizeof changed / sizeof changed[0]; i++) {
        EXPECT_FALSE_MSG(state_accepted(srv, state, changed[i]), changed[i]);
    }
    cap_reset(&c);
    /* Integers past int64, which a double cannot tell apart. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, ASK_ARGS("{\"id\":9223372036854775809}", "")));
    ASSERT_TRUE(last_state(&c, state, sizeof state));
    cap_reset(&c);
    EXPECT_TRUE(state_accepted(srv, state, "{\"id\":9223372036854775809}"));
    EXPECT_FALSE(state_accepted(srv, state, "{\"id\":9223372036854775810}"));
    EXPECT_FALSE(state_accepted(srv, "", "{}"));
    EXPECT_FALSE(state_accepted(srv, "AAAA", "{}"));
    kamak_server_destroy(srv);
}

/* Asks with no input request: only a new state, *(int *)user times, then the round number. */
static kamak_status h_state_only(kamak_call *call, void *user)
{
    unsigned round = kamak_call_round(call);
    if (round < (unsigned)*(int *)user) {
        char st[1] = {(char)('a' + round)};
        TRY(kamak_call_set_state(call, st, sizeof st));
        return KAMAK_INPUT_REQUIRED;
    }
    const void *data = NULL;
    size_t len = 0;
    char text[32];
    (void)snprintf(text, sizeof text, "round %u", round);
    if (round != 0 && (!kamak_call_state(call, &data, &len) || len != 1 ||
                       *(const char *)data != (char)('a' + round - 1))) {
        (void)snprintf(text, sizeof text, "state lost");
    }
    return kamak_call_add_text(call, kamak_str_from_cstr(text));
}

/* The id of the last message captured, an integer. */
static long long last_id(const capture *c)
{
    const char *p = strstr(cap_last(c), "\"id\":");
    return p != NULL ? strtoll(p + 5, NULL, 10) : -1;
}

/* Answers the input request captured last with `members` ("result" or "error"). */
static kamak_status answer_input(kamak_server *srv, kamak_session *s, capture *c,
                                 const char *members)
{
    char msg[512];
    (void)snprintf(msg, sizeof msg, "{\"jsonrpc\":\"2.0\",\"id\":%lld,%s}", last_id(c), members);
    return legacy_send(srv, s, c, msg);
}

UTEST(server, legacy_input_rounds)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.max_input_rounds = 2;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    int two = 2;
    int forever = 100;
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "ask", h_ask, NULL));
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "two", h_state_only, &two));
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "forever", h_state_only, &forever));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_session *s = batch_session(srv, INIT_AS("2025-11-25"));
    ASSERT_TRUE(s != NULL);

    /* A state without input requests: the next rounds run at once, up to the limit. */
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, RUN(2, "two")));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(strstr(c.msgs[0], "\"text\":\"round 2\"") != NULL);
    EXPECT_EQ((size_t)1, c.done);
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, RUN(3, "forever")));
    ASSERT_EQ((size_t)1, c.count);
    EXPECT_TRUE(strstr(c.msgs[0], "Too many input rounds") != NULL);
    cap_reset(&c);

    /* Two rounds of real input requests, then the limit. */
    ASSERT_EQ(KAMAK_PENDING, legacy_send(srv, s, &c, RUN(4, "ask")));
    for (int round = 0; round < 2; round++) {
        ASSERT_EQ((size_t)(round + 1), c.count);
        ASSERT_TRUE(strstr(cap_last(&c), "\"method\":\"elicitation/create\"") != NULL);
        ASSERT_EQ(KAMAK_OK, answer_input(srv, s, &c, "\"result\":{\"action\":\"accept\"}"));
    }
    ASSERT_EQ((size_t)3, c.count);
    EXPECT_TRUE(strstr(cap_last(&c), "\"id\":4") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "Too many input rounds") != NULL);
    cap_reset(&c);

    /* The client's error is the call's; a malformed one is an internal error. */
    ASSERT_EQ(KAMAK_PENDING, legacy_send(srv, s, &c, RUN(5, "ask")));
    ASSERT_EQ(KAMAK_OK,
              answer_input(srv, s, &c, "\"error\":{\"code\":-32001,\"message\":\"user left\"}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"code\":-32001") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "user left") != NULL);
    cap_reset(&c);
    /* Answers nothing waits for are ignored. */
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"id\":999,\"result\":{}}"));
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s, &c, "{\"jsonrpc\":\"2.0\",\"id\":\"x\",\"result\":{}}"));
    EXPECT_EQ((size_t)0, c.count);
    cap_reset(&c);

    /* The session ends while two calls wait for input: neither is answered, both are done. */
    capture other = {0};
    ASSERT_EQ(KAMAK_PENDING, legacy_send(srv, s, &c, RUN(6, "ask")));
    ASSERT_EQ(KAMAK_PENDING, legacy_send(srv, s, &other, RUN(7, "ask")));
    kamak_session_destroy(s);
    EXPECT_EQ((size_t)1, c.count);
    EXPECT_EQ((size_t)1, other.count);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ((size_t)1, other.done);
    cap_reset(&c);
    cap_reset(&other);
    kamak_server_destroy(srv);
}

/* Everything a legacy session asks for, with each allocation failing in turn. */
UTEST(server, legacy_session_oom_sweep)
{
    test_alloc ta;
    test_alloc_init(&ta, -1);
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.allocator = &ta.base;
    o.resource_updates = true;
    o.max_state_bytes = 8; /* what h_state_keep expects */
    o.list_changed = KAMAK_LIST_TOOLS;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    int two = 2;
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "confirm", h_state_keep, NULL));
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "two", h_state_only, &two));
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("test://a");
    r.name = KAMAK_STR("a");
    r.fn = h_text;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_resource(srv, &r));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    long baseline = ta.live;
    bool completed = false;
    for (long k = 0; k < 5000 && !completed; k++) {
        long failures = ta.failures;
        ta.fail_at = ta.calls + k;
        capture c = {0};
        capture notes = {0};
        kamak_session *s = NULL;
        if (kamak_session_create(srv, &s) == KAMAK_OK) {
            size_t sent = 0;
            static const char *const msgs[] = {
                INIT_AS("2025-11-25"),
                "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}",
                "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/subscribe\","
                "\"params\":{\"uri\":\"test://a\"}}",
                "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/list\"}",
                RUN(4, "two"),
            };
            for (size_t i = 0; i < sizeof msgs / sizeof msgs[0]; i++) {
                sent += legacy_send(srv, s, &c, msgs[i]) == KAMAK_OK;
            }
            kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &notes};
            kamak_session_set_sink(s, &sink);
            kamak_status told = kamak_server_notify_resource_updated(srv, KAMAK_STR("test://a"));
            EXPECT_TRUE(told == KAMAK_OK || told == KAMAK_ERR_NO_MEMORY);
            EXPECT_EQ(sent, c.done);
            cap_reset(&c);
            if (legacy_send(srv, s, &c, RUN(5, "confirm")) == KAMAK_PENDING) {
                (void)answer_input(srv, s, &c, "\"result\":{\"action\":\"accept\"}");
            }
            bool all = ta.failures == failures;
            if (all) {
                EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"kept\"") != NULL);
                EXPECT_EQ((size_t)1, notes.count);
                completed = true;
            }
            kamak_session_destroy(s);
        }
        cap_reset(&c);
        cap_reset(&notes);
        ta.fail_at = -1;
        EXPECT_EQ(baseline, ta.live);
    }
    EXPECT_TRUE(completed);
    kamak_server_destroy(srv);
    EXPECT_EQ(0, ta.live);
}

/* A capture that is out of memory for every message but the final ones. */
typedef struct poor_sink {
    capture c;
    size_t refused;
} poor_sink;

static kamak_status poor_send(void *ctx, kamak_str message, unsigned flags)
{
    poor_sink *p = ctx;
    if ((flags & KAMAK_SINK_FINAL) == 0) {
        p->refused++;
        return KAMAK_ERR_NO_MEMORY;
    }
    return cap_send(&p->c, message, flags);
}

static void poor_done(void *ctx)
{
    cap_done(&((poor_sink *)ctx)->c);
}

#define INITIALIZED "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}"

/* A session exists only for the client that got the result of its initialize. */
UTEST(server, initialize_is_answered_as_it_ended)
{
    test_alloc ta;
    test_alloc_init(&ta, -1);
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.allocator = &ta.base;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    bool completed = false;
    for (long k = 0; k < 1000 && !completed; k++) {
        kamak_session *s = NULL;
        ta.fail_at = -1;
        ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
        capture c = {0};
        long failures = ta.failures;
        ta.fail_at = ta.calls + k;
        (void)legacy_send(srv, s, &c, INIT_AS("2025-11-25"));
        completed = ta.failures == failures;
        bool result = strstr(cap_last(&c), "\"result\"") != NULL;
        EXPECT_EQ(result, kamak_session_is_active(s));
        EXPECT_TRUE(result || !completed);
        cap_reset(&c);
        kamak_session_destroy(s);
    }
    EXPECT_TRUE(completed);
    kamak_server_destroy(srv);
    EXPECT_EQ(0, ta.live);
}

UTEST(server, notifications_wait_for_the_end_of_the_handshake)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.list_changed = KAMAK_LIST_TOOLS;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "text", h_text, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    static const char *const next[] = {INITIALIZED, RUN(3, "text")}; /* either ends it */
    for (size_t i = 0; i < 2; i++) {
        capture c = {0};
        capture notes = {0};
        kamak_session *s = batch_session(srv, INIT_AS("2025-11-25"));
        ASSERT_TRUE(s != NULL);
        kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &notes};
        kamak_session_set_sink(s, &sink);
        EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
        ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, PING(2)));
        EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
        EXPECT_EQ((size_t)0, notes.count);
        ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, next[i]));
        EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
        EXPECT_EQ((size_t)1, notes.count);
        kamak_session_destroy(s);
        cap_reset(&c);
        cap_reset(&notes);
    }
    kamak_server_destroy(srv);
}

/* What a sink has no memory for ends what waits for it, or is reported. */
UTEST(server, messages_lost_for_memory)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.list_changed = KAMAK_LIST_TOOLS;
    o.resource_updates = true;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "ask", h_ask, NULL));
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("test://a");
    r.name = KAMAK_STR("a");
    r.fn = h_text;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_resource(srv, &r));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_session *s[2];
    for (size_t i = 0; i < 2; i++) {
        capture c = {0};
        s[i] = batch_session(srv, INIT_AS("2025-11-25"));
        ASSERT_TRUE(s[i] != NULL);
        ASSERT_EQ(KAMAK_OK, legacy_send(srv, s[i], &c, INITIALIZED));
        ASSERT_EQ(KAMAK_OK, legacy_send(srv, s[i], &c,
                                        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":"
                                        "\"resources/subscribe\",\"params\":{\"uri\":"
                                        "\"test://a\"}}"));
        cap_reset(&c);
    }

    /* An input request: the call fails. */
    poor_sink poor;
    memset(&poor, 0, sizeof poor);
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = KAMAK_STR(RUN(4, "ask"));
    in.session = s[0];
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), poor_send, poor_done, &poor};
    kamak_status st = kamak_server_dispatch(srv, &in, &sink);
    EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_PENDING);
    EXPECT_EQ((size_t)1, poor.refused);
    ASSERT_EQ((size_t)1, poor.c.count);
    EXPECT_TRUE(strstr(poor.c.msgs[0], "\"id\":4,\"error\":{\"code\":-32603") != NULL);
    EXPECT_EQ((size_t)1, poor.c.done);
    cap_reset(&poor.c);

    /* The acknowledgement of a subscription: it is not opened. */
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    poor.refused = 0;
    in.message = KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":\"s1\",\"method\":"
                           "\"subscriptions/listen\",\"params\":{" META
                           ",\"notifications\":{\"toolsListChanged\":true}}}");
    in.session = NULL;
    in.conn = conn;
    st = kamak_server_dispatch(srv, &in, &sink);
    EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_PENDING);
    EXPECT_EQ((size_t)1, poor.refused);
    ASSERT_EQ((size_t)1, poor.c.count);
    EXPECT_TRUE(strstr(poor.c.msgs[0], "\"id\":\"s1\",\"error\":{\"code\":-32603") != NULL);
    EXPECT_EQ((size_t)1, poor.c.done);
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
    EXPECT_EQ((size_t)1, poor.refused); /* nothing more came */
    kamak_conn_end_subscriptions(conn);
    kamak_conn_destroy(conn);
    EXPECT_EQ((size_t)1, poor.c.done);
    cap_reset(&poor.c);

    /* A session's notification: the other session still gets it, whichever is first. */
    for (size_t i = 0; i < 2; i++) {
        capture good = {0};
        kamak_sink good_sink = {(uint32_t)sizeof(kamak_sink), cap_send, NULL, &good};
        kamak_sink poor_one = {(uint32_t)sizeof(kamak_sink), poor_send, NULL, &poor};
        poor.refused = 0;
        kamak_session_set_sink(s[i], &poor_one);
        kamak_session_set_sink(s[1 - i], &good_sink);
        EXPECT_EQ(KAMAK_ERR_NO_MEMORY, kamak_server_notify_list_changed(srv, KAMAK_LIST_TOOLS));
        EXPECT_EQ(KAMAK_ERR_NO_MEMORY,
                  kamak_server_notify_resource_updated(srv, KAMAK_STR("test://a")));
        EXPECT_EQ((size_t)2, poor.refused);
        EXPECT_EQ((size_t)2, good.count);
        kamak_session_set_sink(s[0], NULL);
        kamak_session_set_sink(s[1], NULL);
        cap_reset(&good);
    }
    kamak_session_destroy(s[0]);
    kamak_session_destroy(s[1]);
    kamak_server_destroy(srv);
}

/* Passes on NULL from the builder, whose error the setters report. */
static kamak_status h_missing_values(kamak_call *call, void *user)
{
    kamak_status *st = user;
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_str bad = KAMAK_STR("\xff");
    for (size_t i = 0; i < 2; i++) { /* a plain NULL, then one the builder failed to make */
        kamak_json_mut *v = i == 0 ? NULL : kamak_json_mut_string(b, bad);
        *st++ = kamak_call_set_structured(call, v);
        *st++ = kamak_call_set_result_field(call, KAMAK_STR("x"), v);
        *st++ = kamak_call_request_elicitation(call, KAMAK_STR("q"), KAMAK_STR("m"), v);
        *st++ = kamak_call_request_input(call, KAMAK_STR("q"),
                                         KAMAK_STR(KAMAK_METHOD_ELICITATION_CREATE), v);
    }
    return KAMAK_ERR_INTERNAL;
}

UTEST(server, a_missing_value_is_reported_with_its_cause)
{
    kamak_status st[8];
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "ask", h_missing_values, st));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, ASK_ARGS("{}", "")));
    for (size_t i = 0; i < 8; i++) {
        EXPECT_EQ(i < 4 ? KAMAK_ERR_INVALID_ARGUMENT : KAMAK_ERR_INVALID_UTF8, st[i]);
    }
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* ---- Listing, removing and malformed parameters --------------------------------------------- */

static kamak_server *full_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.list_changed = KAMAK_LIST_TOOLS | KAMAK_LIST_RESOURCES | KAMAK_LIST_PROMPTS;
    o.resource_updates = true;
    kamak_server *srv = new_server(&o);
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("test://a");
    r.name = KAMAK_STR("a");
    r.fn = h_text;
    kamak_resource_template_def t = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    t.uri_template = KAMAK_STR("file:///{name}");
    t.name = KAMAK_STR("files");
    t.fn = h_text;
    static const kamak_prompt_arg args[] = {{.name = KAMAK_STR_INIT("who"), .required = true}};
    kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
    p.name = KAMAK_STR("greet");
    p.args = args;
    p.arg_count = 1;
    p.fn = h_text;
    if (srv == NULL || add_tool(srv, "text", h_text, NULL) != KAMAK_OK ||
        kamak_server_add_resource(srv, &r) != KAMAK_OK ||
        kamak_server_add_resource_template(srv, &t) != KAMAK_OK ||
        kamak_server_add_prompt(srv, &p) != KAMAK_OK ||
        kamak_server_set_completion(srv, h_text, NULL) != KAMAK_OK ||
        kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

#define LEGACY(method, params)                                                                     \
    "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"" method "\",\"params\":" params "}"

UTEST(server, legacy_lists_and_list_changes)
{
    kamak_server *srv = full_server();
    ASSERT_TRUE(srv != NULL);
    kamak_session *s = batch_session(srv, INIT_AS("2025-11-25"));
    ASSERT_TRUE(s != NULL);
    capture notes = {0};
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &notes};
    kamak_session_set_sink(s, &sink);
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, LEGACY("resources/list", "{}")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"uri\":\"test://a\"") != NULL);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, LEGACY("resources/templates/list", "{}")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"uriTemplate\":\"file:///{name}\"") != NULL);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, LEGACY("prompts/list", "{}")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"name\":\"greet\"") != NULL);
    cap_reset(&c);

    /* Each kind can be removed while the server runs; clients are told which list changed. */
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, kamak_server_remove_resource(srv, KAMAK_STR("test://b")));
    EXPECT_EQ((size_t)0, notes.count);
    EXPECT_EQ(KAMAK_OK, kamak_server_remove_resource(srv, KAMAK_STR("test://a")));
    ASSERT_EQ((size_t)1, notes.count);
    EXPECT_TRUE(strstr(cap_last(&notes), "notifications/resources/list_changed") != NULL);
    EXPECT_EQ(KAMAK_OK, kamak_server_remove_resource_template(srv, KAMAK_STR("file:///{name}")));
    ASSERT_EQ((size_t)2, notes.count);
    EXPECT_TRUE(strstr(cap_last(&notes), "notifications/resources/list_changed") != NULL);
    EXPECT_EQ(KAMAK_OK, kamak_server_remove_prompt(srv, KAMAK_STR("greet")));
    ASSERT_EQ((size_t)3, notes.count);
    EXPECT_TRUE(strstr(cap_last(&notes), "notifications/prompts/list_changed") != NULL);
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, kamak_server_remove_prompt(srv, KAMAK_STR("greet")));
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, LEGACY("resources/list", "{}")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"resources\":[]") != NULL);
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s, &c, LEGACY("resources/read", "{\"uri\":\"test://a\"}")));
    EXPECT_TRUE(strstr(cap_last(&c), "Resource not found") != NULL);
    cap_reset(&c);
    cap_reset(&notes);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, legacy_resource_subscriptions_are_limited)
{
    kamak_server *srv = full_server();
    ASSERT_TRUE(srv != NULL);
    kamak_session *s = batch_session(srv, INIT_AS("2025-11-25"));
    ASSERT_TRUE(s != NULL);
    capture c = {0};
    char msg[160];
    for (int i = 0; i < 1024; i++) {
        (void)snprintf(msg, sizeof msg, LEGACY("resources/subscribe", "{\"uri\":\"file:///%d\"}"),
                       i);
        ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, msg));
        ASSERT_TRUE(strstr(cap_last(&c), "\"result\"") != NULL);
        cap_reset(&c);
    }
    static const char one_more[] = LEGACY("resources/subscribe", "{\"uri\":\"file:///more\"}");
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, one_more));
    EXPECT_TRUE(strstr(cap_last(&c), "Too many resource subscriptions") != NULL);
    /* One it has already is no new one; after an unsubscribe there is room again. */
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s, &c, LEGACY("resources/subscribe", "{\"uri\":\"file:///7\"}")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\"") != NULL);
    ASSERT_EQ(KAMAK_OK,
              legacy_send(srv, s, &c, LEGACY("resources/unsubscribe", "{\"uri\":\"file:///7\"}")));
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, one_more));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\"") != NULL);
    cap_reset(&c);

    /* Only the resources still subscribed to are announced. */
    capture notes = {0};
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &notes};
    kamak_session_set_sink(s, &sink);
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("file:///7")));
    EXPECT_EQ((size_t)0, notes.count);
    EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("file:///1023")));
    EXPECT_EQ((size_t)1, notes.count);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_notify_resource_updated(srv, KAMAK_STR("")));
    cap_reset(&notes);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

#define MODERN(method, members)                                                                    \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" method "\",\"params\":{" META members "}}"
#define META_WITH(members)                                                                         \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{\"_meta\":{"              \
    "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                                  \
    "\"io.modelcontextprotocol/clientCapabilities\":{}," members "}}}"

UTEST(server, malformed_params_are_invalid_params)
{
    static const struct {
        const char *request, *why;
    } cases[] = {
        {MODERN("tools/call", ""), "'name' must be a string"},
        {MODERN("tools/call", ",\"name\":7"), "'name' must be a string"},
        {MODERN("tools/call", ",\"name\":\"text\",\"arguments\":[]"), "'arguments' must be an"},
        {MODERN("tools/call", ",\"name\":\"text\",\"inputResponses\":[]"),
         "inputResponses must be an object"},
        {MODERN("tools/call", ",\"name\":\"text\",\"requestState\":7"),
         "Invalid or expired requestState"},
        {MODERN("resources/read", ""), "'uri' must be a string"},
        {MODERN("resources/read", ",\"uri\":\"test://none\""), "Resource not found"},
        {MODERN("prompts/get", ",\"name\":null"), "'name' must be a string"},
        {MODERN("prompts/get", ",\"name\":\"greet\",\"arguments\":[]"), "object of strings"},
        {MODERN("prompts/get", ",\"name\":\"greet\",\"arguments\":{\"who\":1}"),
         "object of strings"},
        {MODERN("prompts/get", ",\"name\":\"greet\",\"arguments\":{}"),
         "Missing required argument: who"},
        {MODERN("prompts/get", ",\"name\":\"none\""), "Unknown prompt: none"},
        {MODERN("completion/complete", ",\"ref\":{\"type\":\"ref/resource\",\"uri\":\"x://{y}\"},"
                                       "\"argument\":{\"name\":\"y\",\"value\":\"\"}"),
         "Unknown resource template: x://{y}"},
        {MODERN("completion/complete", ",\"ref\":{\"type\":\"ref/other\"},"
                                       "\"argument\":{\"name\":\"y\",\"value\":\"\"}"),
         "Invalid params for completion/complete"},
        {MODERN("tools/list", ",\"cursor\":7"), "Invalid cursor"},
        {MODERN("tools/list", ",\"cursor\":\"bWNwMQAAAAA\""), "Invalid cursor"}, /* offset 0 */
        {META_WITH("\"progressToken\":1.5"), "progressToken must be a string or an integer"},
        {META_WITH("\"progressToken\":{}"), "progressToken must be a string or an integer"},
        {META_WITH("\"io.modelcontextprotocol/clientInfo\":{\"name\":\"c\"}"), "clientInfo"},
    };
    kamak_server *srv = full_server();
    ASSERT_TRUE(srv != NULL);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        capture c = {0};
        ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, cases[i].request));
        EXPECT_EQ((size_t)1, c.count);
        EXPECT_EQ((size_t)1, c.done);
        EXPECT_TRUE_MSG(strstr(cap_last(&c), "\"code\":-32602") != NULL, cases[i].request);
        EXPECT_TRUE_MSG(strstr(cap_last(&c), cases[i].why) != NULL, cases[i].request);
        cap_reset(&c);
    }
    /* The same server answers a correct request, so the errors above are the parameters'. */
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, META_WITH("\"progressToken\":\"p\"")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"result\"") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* ---- What a handler can ask about its call --------------------------------------------------- */

typedef struct seen {
    bool ran, sampling, tools, roots, admin, empty_scope;
    char scopes[32];
    size_t caps;
} seen;

static kamak_status h_look(kamak_call *call, void *user)
{
    seen *s = user;
    s->ran = true;
    s->sampling = kamak_call_client_has(call, KAMAK_CLIENT_CAP_SAMPLING);
    s->tools =
        kamak_call_client_has(call, KAMAK_CLIENT_CAP_SAMPLING | KAMAK_CLIENT_CAP_SAMPLING_TOOLS);
    s->roots = kamak_call_client_has(call, KAMAK_CLIENT_CAP_ROOTS | KAMAK_CLIENT_CAP_SAMPLING);
    s->caps = kamak_json_size(kamak_call_client_capabilities(call));
    s->admin = kamak_call_has_scope(call, KAMAK_STR("admin"));
    s->empty_scope = kamak_call_has_scope(call, KAMAK_STR(""));
    kamak_str sc = kamak_call_scopes(call);
    (void)snprintf(s->scopes, sizeof s->scopes, "%.*s", (int)sc.len, sc.ptr != NULL ? sc.ptr : "");
    return kamak_call_add_text(call, KAMAK_STR("ok"));
}

UTEST(server, handlers_see_capabilities_and_scopes)
{
    seen s = {0};
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "look", h_look, &s));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
                           "\"name\":\"look\",\"_meta\":{"
                           "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
                           "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":{},"
                           "\"sampling\":{\"tools\":{}}}}}}");
    in.scopes = KAMAK_STR("read administrator");
    capture c = {0};
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &c};
    ASSERT_EQ(KAMAK_OK, kamak_server_dispatch(srv, &in, &sink));
    EXPECT_TRUE(s.ran);
    EXPECT_TRUE(s.sampling);
    EXPECT_TRUE(s.tools);
    EXPECT_FALSE(s.roots); /* every capability asked for, not any */
    EXPECT_EQ((size_t)2, s.caps);
    EXPECT_FALSE(s.admin); /* a whole scope, not a prefix of one */
    EXPECT_FALSE(s.empty_scope);
    EXPECT_STREQ("read administrator", s.scopes);
    in.scopes = KAMAK_STR("read admin");
    ASSERT_EQ(KAMAK_OK, kamak_server_dispatch(srv, &in, &sink));
    EXPECT_TRUE(s.admin);
    in.scopes = (kamak_str){NULL, 3};
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_dispatch(srv, &in, &sink));
    EXPECT_TRUE(kamak_call_client_capabilities(NULL) == NULL);
    EXPECT_FALSE(kamak_call_client_has(NULL, 0));
    EXPECT_EQ((size_t)0, kamak_call_scopes(NULL).len);
    EXPECT_FALSE(kamak_call_has_scope(NULL, KAMAK_STR("read")));
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* Descriptors the engine would otherwise have to send to clients broken, or could not run. */
UTEST(server, bad_registrations_are_refused)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    static const char *const uris[] = {"", "no-scheme", "1x://a", "x y://a", "://a"};
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.name = KAMAK_STR("r");
    r.fn = h_text;
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++) {
        r.uri = kamak_str_from_cstr(uris[i]);
        EXPECT_EQ_MSG(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_resource(srv, &r), uris[i]);
    }
    r.uri = KAMAK_STR("a+b-c.d:x");
    r.has_cache = true;
    r.cache.ttl_ms = -1;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_resource(srv, &r));
    r.cache.ttl_ms = 1;
    r.title = (kamak_str){"\xff", 1};
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_resource(srv, &r));
    r.title = KAMAK_STR("");
    r.name = KAMAK_STR("");
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_resource(srv, &r));
    r.name = KAMAK_STR("r");
    EXPECT_EQ(KAMAK_OK, kamak_server_add_resource(srv, &r));

    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("t");
    t.fn = h_text;
    t.annotations.read_only = (kamak_hint)9;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_tool(srv, &t));
    kamak_resource_template_def rt = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    rt.name = KAMAK_STR("rt");
    rt.uri_template = KAMAK_STR("x://{a}");
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_resource_template(srv, &rt));
    static const kamak_prompt_arg unnamed[] = {{.required = true}};
    kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
    p.name = KAMAK_STR("p");
    p.fn = h_text;
    p.args = unnamed;
    p.arg_count = 1;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_prompt(srv, &p));
    p.args = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_prompt(srv, &p));
    kamak_server_destroy(srv);

    /* Server options: versions and state keys must be unambiguous. */
    static const kamak_str twice[] = {KAMAK_STR_INIT("2026-07-28"), KAMAK_STR_INIT("2026-07-28")};
    static const kamak_state_key keys[2] = {{.id = 3}, {.id = 3}};
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.versions = twice;
    o.version_count = 2;
    srv = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(&o, &srv));
    o.versions = NULL;
    o.version_count = 0;
    o.state_keys = keys;
    o.state_key_count = 2;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(&o, &srv));
    EXPECT_TRUE(srv == NULL);
}

/* One request for client input, and what became of it. */
typedef struct input_case {
    const char *method, *params; /* params NULL: none */
    kamak_status want;
    const char *missing; /* the requiredCapabilities the client is told, or NULL */
} input_case;

static kamak_status g_input_got;

static kamak_status h_request_input(kamak_call *call, void *user)
{
    const input_case *ic = user;
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *params =
        ic->params != NULL ? kamak_json_mut_parse(b, kamak_str_from_cstr(ic->params), NULL) : NULL;
    g_input_got =
        kamak_call_request_input(call, KAMAK_STR("k"), kamak_str_from_cstr(ic->method), params);
    if (g_input_got == KAMAK_OK) {
        /* One per key, and no more than max_input_requests. */
        kamak_json_mut *again = kamak_json_mut_parse(b, kamak_str_from_cstr(ic->params), NULL);
        if (kamak_call_request_input(call, KAMAK_STR("k"), kamak_str_from_cstr(ic->method),
                                     again) != KAMAK_ERR_DUPLICATE_KEY ||
            kamak_call_request_input(call, KAMAK_STR("k2"), kamak_str_from_cstr(ic->method),
                                     again) != KAMAK_ERR_LIMIT_EXCEEDED) {
            g_input_got = KAMAK_ERR_INTERNAL;
        }
        return KAMAK_INPUT_REQUIRED;
    }
    return g_input_got == KAMAK_ERR_UNSUPPORTED ? KAMAK_ERR_UNSUPPORTED
                                                : kamak_call_add_text(call, KAMAK_STR("refused"));
}

/* The client declares form elicitation and plain sampling; anything more is not sent to it. */
UTEST(server, input_requests_need_the_clients_capabilities)
{
    static input_case cases[] = {
        {"elicitation/create", "{\"mode\":\"form\",\"message\":\"m\"}", KAMAK_OK, NULL},
        {"elicitation/create", "{\"message\":\"m\"}", KAMAK_OK, NULL},
        {"sampling/createMessage", "{\"messages\":[]}", KAMAK_OK, NULL},
        {"elicitation/create", "{\"mode\":\"url\",\"url\":\"https://a.example\"}",
         KAMAK_ERR_UNSUPPORTED, "{\"elicitation\":{\"url\":{}}}"},
        {"sampling/createMessage", "{\"messages\":[],\"tools\":[]}", KAMAK_ERR_UNSUPPORTED,
         "{\"sampling\":{\"tools\":{}}}"},
        {"roots/list", NULL, KAMAK_ERR_UNSUPPORTED, "{\"roots\":{}}"},
        {"elicitation/create", "{\"mode\":\"voice\"}", KAMAK_ERR_INVALID_ARGUMENT, NULL},
        {"elicitation/create", "{\"mode\":1}", KAMAK_ERR_INVALID_ARGUMENT, NULL},
        {"elicitation/create", NULL, KAMAK_ERR_INVALID_ARGUMENT, NULL},
        {"sampling/createMessage", "[]", KAMAK_ERR_INVALID_ARGUMENT, NULL},
        {"tools/list", "{}", KAMAK_ERR_INVALID_ARGUMENT, NULL},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
        o.max_input_requests = 1;
        kamak_server *srv = new_server(&o);
        ASSERT_TRUE(srv != NULL);
        ASSERT_EQ(KAMAK_OK, add_tool(srv, "in", h_request_input, &cases[i]));
        ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
        capture c = {0};
        g_input_got = KAMAK_ERR_INTERNAL;
        ASSERT_EQ(KAMAK_OK,
                  dispatch_p(srv, NULL, &c,
                             "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
                             "\"name\":\"in\",\"_meta\":{"
                             "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
                             "\"io.modelcontextprotocol/clientCapabilities\":{"
                             "\"elicitation\":{\"form\":{}},\"sampling\":{}}}}}",
                             NULL));
        EXPECT_EQ_MSG(cases[i].want, g_input_got, cases[i].params != NULL ? cases[i].params : "-");
        if (cases[i].want == KAMAK_OK) {
            EXPECT_TRUE(strstr(cap_last(&c), "\"resultType\":\"input_required\"") != NULL);
        } else if (cases[i].missing != NULL) {
            EXPECT_TRUE(strstr(cap_last(&c), "\"code\":-32021") != NULL);
            EXPECT_TRUE_MSG(strstr(cap_last(&c), cases[i].missing) != NULL, cap_last(&c));
        } else {
            EXPECT_TRUE(strstr(cap_last(&c), "refused") != NULL);
        }
        cap_reset(&c);
        kamak_server_destroy(srv);
    }
}

/* A result field the engine writes itself cannot be set, whatever the kind of call. */
static kamak_status h_owned_fields(kamak_call *call, void *user)
{
    static const char *const everywhere[] = {"resultType", "inputRequests", "requestState", ""};
    kamak_json_builder *b = kamak_call_builder(call);
    int *accepted = user;
    for (size_t i = 0; i < sizeof everywhere / sizeof everywhere[0]; i++) {
        *accepted += kamak_call_set_result_field(call, kamak_str_from_cstr(everywhere[i]),
                                                 kamak_json_mut_bool(b, true)) == KAMAK_OK;
    }
    static const char *const own[][2] = {
        {"structuredContent", "isError"}, {"contents", "ttlMs"}, {"messages", "description"}};
    kamak_call_kind kind = kamak_call_get_kind(call);
    size_t k = kind == KAMAK_CALL_TOOL ? 0 : kind == KAMAK_CALL_RESOURCE ? 1 : 2;
    for (size_t i = 0; i < 2; i++) {
        *accepted += kamak_call_set_result_field(call, kamak_str_from_cstr(own[k][i]),
                                                 kamak_json_mut_bool(b, true)) == KAMAK_OK;
    }
    if (kamak_call_set_result_field(call, KAMAK_STR("_meta"), kamak_json_mut_bool(b, true)) !=
        KAMAK_ERR_TYPE_MISMATCH) {
        (*accepted)++;
    }
    TRY(kamak_call_set_result_field(call, KAMAK_STR("x-own"), kamak_json_mut_bool(b, true)));
    return kind == KAMAK_CALL_RESOURCE ? h_res_text(call, (void *)(uintptr_t)"r")
                                       : kamak_call_add_text(call, KAMAK_STR("ok"));
}

UTEST(server, handlers_cannot_overwrite_the_engines_result_fields)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    int accepted = 0;
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "t", h_owned_fields, &accepted));
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("x://r");
    r.name = KAMAK_STR("r");
    r.fn = h_owned_fields;
    r.user = &accepted;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_resource(srv, &r));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    static const char *const calls[] = {
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"t\"," META
        "}}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"resources/read\",\"params\":{\"uri\":"
        "\"x://r\"," META "}}"};
    for (size_t i = 0; i < 2; i++) {
        capture c = {0};
        ASSERT_EQ(KAMAK_OK, dispatch_p(srv, NULL, &c, calls[i], NULL));
        EXPECT_TRUE(strstr(cap_last(&c), "\"x-own\":true") != NULL);
        EXPECT_EQ(0, accepted);
        cap_reset(&c);
    }
    kamak_server_destroy(srv);
}

/* Subscriptions of one connection end one by one, in any order, without disturbing the others. */
UTEST(server, subscriptions_end_in_any_order)
{
    static const int orders[][3] = {{1, 0, 2}, {1, 2, 0}, {0, 1, 2}, {2, 1, 0}};
    for (size_t k = 0; k < sizeof orders / sizeof orders[0]; k++) {
        kamak_server *srv = full_server();
        ASSERT_TRUE(srv != NULL);
        kamak_conn *conn = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
        capture c[3];
        memset(c, 0, sizeof c);
        for (int i = 0; i < 3; i++) {
            char req[512];
            (void)snprintf(req, sizeof req,
                           "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"subscriptions/listen\","
                           "\"params\":{" META ",\"notifications\":{\"resourceSubscriptions\":["
                           "\"test://a\"]}}}",
                           i + 1);
            kamak_status st = dispatch_p(srv, conn, &c[i], req, NULL);
            EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_PENDING);
        }
        bool live[3] = {true, true, true};
        for (size_t n = 0; n < 3; n++) {
            int gone = orders[k][n];
            char note[160];
            (void)snprintf(note, sizeof note,
                           "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\","
                           "\"params\":{\"requestId\":%d}}",
                           gone + 1);
            capture none = {0};
            EXPECT_EQ(KAMAK_OK, dispatch_p(srv, conn, &none, note, NULL));
            cap_reset(&none);
            live[gone] = false;
            EXPECT_EQ(2 - n, kamak_server_subscription_count(srv));
            size_t before[3] = {c[0].count, c[1].count, c[2].count};
            EXPECT_EQ(KAMAK_OK, kamak_server_notify_resource_updated(srv, KAMAK_STR("test://a")));
            for (int i = 0; i < 3; i++) {
                EXPECT_EQ(before[i] + (live[i] ? 1u : 0u), c[i].count);
            }
        }
        kamak_conn_destroy(conn);
        for (int i = 0; i < 3; i++) {
            cap_reset(&c[i]);
        }
        kamak_server_destroy(srv);
    }
}

/* ---- What a handler or a client gets when things do not line up ------------------------------ */

static kamak_status h_fallback(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_require(call, KAMAK_CLIENT_CAP_SAMPLING) == KAMAK_ERR_UNSUPPORTED) {
        return kamak_call_add_text(call, KAMAK_STR("without sampling"));
    }
    return KAMAK_ERR_INTERNAL;
}

UTEST(server, a_handler_can_do_without_a_capability)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "fallback", h_fallback, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(1, "fallback", "")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"without sampling\"") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

static kamak_status h_no_block(kamak_call *call, void *user)
{
    *(kamak_status *)user = kamak_call_add_content(call, NULL);
    return kamak_call_add_text(call, KAMAK_STR("ok"));
}

UTEST(server, a_null_content_block_is_refused)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    kamak_status st = KAMAK_OK;
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "none", h_no_block, &st));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(1, "none", "")));
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, st);
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"ok\"") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* Returns [1,2], or {"n":1} if user is set. */
static kamak_status h_structured(kamak_call *call, void *user)
{
    kamak_json_builder *b = kamak_call_builder(call);
    if (user != NULL) {
        kamak_json_mut *o = kamak_json_mut_object(b);
        TRY(kamak_json_mut_obj_put(b, o, KAMAK_STR("n"), kamak_json_mut_int64(b, 1)));
        return kamak_call_set_structured(call, o);
    }
    kamak_json_mut *a = kamak_json_mut_array(b);
    TRY(kamak_json_mut_arr_push(b, a, kamak_json_mut_int64(b, 1)));
    TRY(kamak_json_mut_arr_push(b, a, kamak_json_mut_int64(b, 2)));
    return kamak_call_set_structured(call, a);
}

UTEST(server, sessions_get_object_results_only)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.fn = h_structured;
    t.name = KAMAK_STR("list");
    t.output_schema = KAMAK_STR("{\"type\":\"array\",\"items\":{\"type\":\"integer\"}}");
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    t.name = KAMAK_STR("object");
    t.user = &t;
    t.output_schema = KAMAK_STR("{\"type\":\"object\",\"title\":\"kept\"}");
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\",\"params\":{" META
                       "}}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"outputSchema\":{\"type\":\"array\"") != NULL);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(2, "list", "")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"structuredContent\":[1,2]") != NULL);
    cap_reset(&c);

    kamak_session *s = batch_session(srv, INIT_AS("2025-11-25"));
    ASSERT_TRUE(s != NULL);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, LEGACY("tools/list", "{}")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"name\":\"list\"") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "\"type\":\"array\"") == NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "\"outputSchema\":{\"type\":\"object\",\"title\":\"kept\"}") !=
                NULL);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, RUN(3, "list")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"[1,2]\"") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "structuredContent") == NULL);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, RUN(4, "object")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"structuredContent\":{\"n\":1}") != NULL);
    cap_reset(&c);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, a_session_only_server_has_no_stateless_methods)
{
    static const kamak_str versions[] = {KAMAK_STR_INIT(KAMAK_PROTOCOL_2025_11_25)};
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.versions = versions;
    o.version_count = 1;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "text", h_text, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, MODERN("server/discover", "")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"code\":-32601") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "\"supported\"") == NULL);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL(2, "text", "")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"code\":-32601") != NULL);
    cap_reset(&c);
    kamak_session *s = batch_session(srv, INIT_AS("2025-11-25"));
    ASSERT_TRUE(s != NULL);
    ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, RUN(3, "text")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"text\":\"ok\"") != NULL);
    cap_reset(&c);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, the_version_is_checked_before_the_method)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"things/new\",\"params\":{"
                       "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":"
                       "\"2031-01-01\"}}}"));
    EXPECT_TRUE(strstr(cap_last(&c), "\"code\":-32022") != NULL);
    EXPECT_TRUE(strstr(cap_last(&c), "\"supported\":[\"2026-07-28\"") != NULL);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, MODERN("things/new", "")));
    EXPECT_TRUE(strstr(cap_last(&c), "\"code\":-32601") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, a_short_request_state_is_invalid)
{
    kamak_server *srv = new_server(NULL);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "ask", h_ask, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    static const char *const states[] = {"", "A", "AA", "AAAA", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"};
    for (size_t i = 0; i < sizeof states / sizeof states[0]; i++) {
        ASSERT_EQ(KAMAK_OK, ask_retry(srv, &c, states[i], NULL));
        EXPECT_TRUE(strstr(cap_last(&c), "Invalid or expired requestState") != NULL);
    }
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(server, legacy_resource_subscriptions_are_limited_in_size)
{
    kamak_server *srv = full_server();
    ASSERT_TRUE(srv != NULL);
    kamak_session *s = batch_session(srv, INIT_AS("2025-11-25"));
    ASSERT_TRUE(s != NULL);
    enum { URI = 400 * 1024 };
    char *msg = malloc(URI + 256);
    ASSERT_TRUE(msg != NULL);
    capture c = {0};
    /* Two fit in 1 MiB. After one goes there is room for the third. */
    static const char *const steps[] = {"subscribe a 1",   "subscribe b 1", "subscribe c 0",
                                        "unsubscribe a 1", "subscribe c 1", "subscribe a 0"};
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        char verb[16];
        char which = 0;
        int ok = 0;
        ASSERT_EQ(3, sscanf(steps[i], "%15s %c %d", verb, &which, &ok));
        size_t n = (size_t)snprintf(msg, 256,
                                    "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/%s\","
                                    "\"params\":{\"uri\":\"file:///",
                                    verb);
        memset(msg + n, which, URI);
        memcpy(msg + n + URI, "\"}}", 4);
        ASSERT_EQ(KAMAK_OK, legacy_send(srv, s, &c, msg));
        EXPECT_TRUE_MSG(
            strstr(cap_last(&c), ok ? "\"result\"" : "Too many resource subscriptions") != NULL,
            steps[i]);
        cap_reset(&c);
    }
    free(msg);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(server, state_keys_are_wiped_when_creation_fails)
{
    kamak_state_key keys[2] = {{.id = 1, .key = {1}}, {.id = 1, .key = {2}}};
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.state_keys = keys;
    o.state_key_count = 2;
    kamak_server *srv = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_create(&o, &srv));
    EXPECT_TRUE(srv == NULL);
}

static kamak_status h_log_twice(kamak_call *call, void *user)
{
    kamak_status *st = user;
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *data = kamak_json_mut_object(b);
    TRY(kamak_json_mut_obj_put(b, data, KAMAK_STR("a"),
                               kamak_json_mut_string(b, KAMAK_STR("}\""))));
    st[0] = kamak_call_log(call, KAMAK_LOG_ERROR, KAMAK_STR("l\"og"), data);
    st[1] = kamak_call_log(call, KAMAK_LOG_ERROR, KAMAK_STR(""), data);
    st[2] = kamak_call_log_text(call, KAMAK_LOG_ERROR, KAMAK_STR(""), KAMAK_STR("\xff"));
    st[3] = kamak_call_set_structured(call, data);
    return KAMAK_OK;
}

UTEST(server, a_log_value_stays_usable)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.logging = true;
    kamak_server *srv = new_server(&o);
    ASSERT_TRUE(srv != NULL);
    kamak_status st[4] = {KAMAK_OK, KAMAK_OK, KAMAK_OK, KAMAK_OK};
    ASSERT_EQ(KAMAK_OK, add_tool(srv, "log", h_log_twice, st));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c,
                       "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
                       "\"name\":\"log\",\"_meta\":{"
                       "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
                       "\"io.modelcontextprotocol/clientCapabilities\":{},"
                       "\"io.modelcontextprotocol/logLevel\":\"info\"}}}"));
    ASSERT_EQ((size_t)3, c.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\",\"params\":{"
                 "\"level\":\"error\",\"logger\":\"l\\\"og\",\"data\":{\"a\":\"}\\\"\"}}}",
                 c.msgs[0]);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/message\",\"params\":{"
                 "\"level\":\"error\",\"data\":{\"a\":\"}\\\"\"}}}",
                 c.msgs[1]);
    EXPECT_EQ(KAMAK_OK, st[0]);
    EXPECT_EQ(KAMAK_OK, st[1]);
    EXPECT_EQ(KAMAK_ERR_INVALID_UTF8, st[2]); /* and the call is none the worse */
    EXPECT_EQ(KAMAK_OK, st[3]);
    EXPECT_TRUE(strstr(cap_last(&c), "\"structuredContent\":{\"a\":\"}\\\"\"}") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}
