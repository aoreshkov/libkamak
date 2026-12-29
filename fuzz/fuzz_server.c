/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Feeds one inbound message to a server with every feature registered.
 * Invariants:
 *   - kamak_server_dispatch returns KAMAK_OK and calls done() exactly once,
 *   - at most one message is final, and it is the last one,
 *   - every emitted message is valid JSON without a raw newline and is a
 *     JSON-RPC response or notification, or an array of responses.
 * The literal "@STATE@" in the input is replaced with a requestState sealed
 * by the server, so the fuzzer reaches the state-opening paths with genuine
 * ciphertexts (and mutated surroundings). "@TASK@" is replaced with the id
 * of a task that waits for input, created before the message is dispatched.
 * Each input starts without tasks: afterwards, all are cancelled and expire.
 *
 * The first byte selects the mode:
 *   'L'  a session of a session-based revision: a fixed `initialize` (with
 *        elicitation, sampling and roots) and `notifications/initialized`,
 *        then the rest of the input as up to 16 newline-separated messages
 *        on that session, as over stdio. The server's own requests are
 *        numbered 1, 2, ... in each session, so later lines can answer them;
 *   'S'  the same without the fixed messages: the input starts the session;
 *   else the whole input is one message of the stateless revision.
 * A session's server also announces list changes and resource updates; both
 * are sent once the lines are in, then the session and its connection end.
 * Every message of a session must still satisfy the invariants above once it
 * has ended (a call can finish on a later line, or when the session ends),
 * and its own channel receives only notifications.
 */
/* Fuzzing covers deprecated features too. */
#define KAMAK_NO_DEPRECATION_WARNINGS

#include <stdlib.h>
#include <string.h>

#include "kamak/kamak.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static kamak_status h_text(kamak_call *call, void *user)
{
    (void)user;
    kamak_str uri = KAMAK_STR("");
    if (kamak_call_get_kind(call) == KAMAK_CALL_RESOURCE) {
        kamak_str name;
        if (kamak_call_uri_var(call, KAMAK_STR("name"), &name) == KAMAK_OK) {
            uri = name;
        }
        return kamak_call_add_resource_text(call, KAMAK_STR("x://fixed"), KAMAK_STR("text/plain"),
                                            uri);
    }
    if (kamak_call_get_kind(call) == KAMAK_CALL_PROMPT) {
        return kamak_call_add_message_text(call, KAMAK_ROLE_USER, KAMAK_STR("hi"));
    }
    if (kamak_call_get_kind(call) == KAMAK_CALL_COMPLETION) {
        return kamak_call_add_completion(call, KAMAK_STR("value"));
    }
    kamak_status s = kamak_call_progress(call, 1, 2, KAMAK_STR("p"));
    if (s == KAMAK_OK) {
        s = kamak_call_log_text(call, KAMAK_LOG_INFO, KAMAK_STR("l"), KAMAK_STR("m"));
    }
    return s == KAMAK_OK ? kamak_call_add_text(call, KAMAK_STR("ok")) : s;
}

/* A custom request, which sends a custom notification, and that notification received. */
static kamak_status h_custom(kamak_call *call, void *user)
{
    (void)user;
    kamak_status s = kamak_call_notify(call, KAMAK_STR("x/note"), KAMAK_STR("{\"n\":1}"));
    if (kamak_call_get_kind(call) == KAMAK_CALL_NOTIFICATION) {
        CHECK(s == KAMAK_ERR_INVALID_ARGUMENT);
        return KAMAK_OK;
    }
    CHECK(kamak_call_client_extension(call, KAMAK_STR("x/ext")) != NULL);
    kamak_json_mut *q = kamak_json_mut_copy(
        kamak_call_builder(call), kamak_json_obj_get(kamak_call_params(call), KAMAK_STR("q")));
    return s == KAMAK_OK ? kamak_call_set_result_field(call, KAMAK_STR("q"), q) : s;
}

static kamak_status h_ask(kamak_call *call, void *user)
{
    (void)user;
    const void *st = NULL;
    size_t len = 0;
    if (kamak_call_state(call, &st, &len) &&
        kamak_call_input_response(call, KAMAK_STR("q")) != NULL) {
        return kamak_call_add_text(call, KAMAK_STR("done"));
    }
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *schema = kamak_json_mut_object(b);
    kamak_status s = kamak_json_mut_obj_put(b, schema, KAMAK_STR("type"),
                                            kamak_json_mut_string(b, KAMAK_STR("object")));
    if (s == KAMAK_OK) {
        s = kamak_call_request_elicitation(call, KAMAK_STR("q"), KAMAK_STR("?"), schema);
    }
    if (s == KAMAK_OK) {
        s = kamak_call_set_state(call, "s", 1);
    }
    return s == KAMAK_OK ? KAMAK_INPUT_REQUIRED : s;
}

/* Becomes a task if the client can follow one, then asks like h_ask; "q" ends it. */
static kamak_status h_job(kamak_call *call, void *user)
{
    (void)user;
    if (kamak_call_task_id(call).len == 0) {
        kamak_status s = kamak_call_create_task(call);
        if (s == KAMAK_ERR_UNSUPPORTED) {
            return kamak_call_add_text(call, KAMAK_STR("no task"));
        }
        if (s != KAMAK_OK) {
            return s;
        }
    }
    if (kamak_call_input_response(call, KAMAK_STR("q")) != NULL) {
        return kamak_call_add_text(call, KAMAK_STR("done"));
    }
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *schema = kamak_json_mut_parse(b, KAMAK_STR("{\"type\":\"object\"}"), NULL);
    kamak_status s = kamak_call_request_elicitation(call, KAMAK_STR("q"), KAMAK_STR("?"), schema);
    return s == KAMAK_OK ? KAMAK_INPUT_REQUIRED : s;
}

/* Task ids must differ from each other, and be the same for the same input. */
static uint32_t g_random;

static kamak_status fixed_random(void *user, void *buf, size_t len)
{
    (void)user;
    unsigned char *p = buf;
    for (size_t i = 0; i < len; i++) {
        g_random = g_random * 1103515245u + 12345u;
        p[i] = (unsigned char)(g_random >> 16);
    }
    return KAMAK_OK;
}

#define NOW 1700000000000u
#define TASK_TTL 3600000u
static uint64_t g_now = NOW;

static uint64_t fixed_now(void *user)
{
    (void)user;
    return g_now;
}

typedef struct capture {
    bool notify_only; /* a session's channel: notifications without done() */
    size_t sent;
    size_t done;
    size_t finals;
    bool final_last;
    char *last;
} capture;

static bool is_response(const kamak_json *v)
{
    return kamak_json_obj_get(v, KAMAK_STR("result")) != NULL ||
           kamak_json_obj_get(v, KAMAK_STR("error")) != NULL;
}

static kamak_status cap_send(void *ctx, kamak_str message, unsigned flags)
{
    capture *c = ctx;
    CHECK(c->done == 0);
    CHECK(!c->notify_only || flags == 0);
    CHECK(memchr(message.ptr, '\n', message.len) == NULL);
    kamak_json_doc *doc = NULL;
    CHECK(kamak_json_parse(message.ptr, message.len, NULL, NULL, &doc, NULL) == KAMAK_OK);
    const kamak_json *root = kamak_json_doc_root(doc);
    if (kamak_json_type_of(root) == KAMAK_JSON_ARRAY) {
        /* The answer to a batch: final, and responses only. */
        CHECK(flags == KAMAK_SINK_FINAL);
        CHECK(kamak_json_size(root) != 0);
        for (size_t i = 0; i < kamak_json_size(root); i++) {
            CHECK(is_response(kamak_json_arr_get(root, i)));
        }
    } else {
        CHECK(kamak_json_type_of(root) == KAMAK_JSON_OBJECT);
        CHECK(is_response(root) || kamak_json_obj_get(root, KAMAK_STR("method")) != NULL);
        CHECK(!c->notify_only || kamak_json_obj_get(root, KAMAK_STR("id")) == NULL);
        CHECK(is_response(root) == ((flags & KAMAK_SINK_FINAL) != 0));
    }
    kamak_json_doc_free(doc);
    c->sent++;
    c->finals += (flags & KAMAK_SINK_FINAL) != 0;
    c->final_last = (flags & KAMAK_SINK_FINAL) != 0;
    free(c->last);
    c->last = malloc(message.len + 1);
    CHECK(c->last != NULL);
    memcpy(c->last, message.ptr, message.len);
    c->last[message.len] = '\0';
    return KAMAK_OK;
}

static void cap_done(void *ctx)
{
    ((capture *)ctx)->done++;
}

static kamak_server *g_srv;  /* stateless mode */
static kamak_server *g_sess; /* session modes */
static char g_state[1024];
static char g_task[64];

static void check_ended(const capture *c)
{
    CHECK(c->done == 1);
    CHECK(c->finals <= 1);
    CHECK(c->sent == 0 || c->finals == 0 || c->final_last);
}

/*
 * Dispatches one message; returns the status (KAMAK_OK or KAMAK_PENDING). The server
 * gets a copy that is just the message and is freed on return, so that ASan sees
 * reads past its end and reads after the dispatch.
 */
static kamak_status dispatch_on(kamak_server *srv, kamak_session *s, kamak_conn *conn,
                                const char *msg, size_t len, capture *c)
{
    memset(c, 0, sizeof *c);
    char *copy = malloc(len != 0 ? len : 1);
    CHECK(copy != NULL);
    if (len != 0) {
        memcpy(copy, msg, len);
    }
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = (kamak_str){copy, len};
    in.principal = KAMAK_STR("fuzzer");
    in.session = s;
    in.conn = conn;
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, c};
    kamak_status st = kamak_server_dispatch(srv, &in, &sink);
    free(copy);
    CHECK(st == KAMAK_OK || st == KAMAK_PENDING);
    CHECK(c->done == (st == KAMAK_OK ? 1u : 0u));
    return st;
}

static void dispatch_checked(const char *msg, size_t len, capture *c)
{
    CHECK(dispatch_on(g_srv, NULL, NULL, msg, len, c) == KAMAK_OK);
    check_ended(c);
}

static kamak_server *make_server(bool sessions)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("fuzz");
    o.info.version = KAMAK_STR("1");
    o.logging = true;
    o.page_size = 1;
    o.random_fn = fixed_random;
    o.now_ms_fn = fixed_now;
    kamak_task_options to = KAMAK_TASK_OPTIONS_INIT;
    to.ttl_ms = TASK_TTL;
    o.tasks = &to;
    if (sessions) {
        o.list_changed = KAMAK_LIST_TOOLS | KAMAK_LIST_PROMPTS | KAMAK_LIST_RESOURCES;
        o.resource_updates = true;
        o.validate_tool_arguments = true; /* the session server checks echo's arguments */
    }
    kamak_server *srv = NULL;
    CHECK(kamak_server_create(&o, &srv) == KAMAK_OK);
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("echo");
    t.input_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"text\":{\"type\":"
                               "\"string\",\"maxLength\":64},\"n\":{\"type\":\"integer\","
                               "\"minimum\":0}},\"required\":[\"text\"]}");
    t.fn = h_text;
    CHECK(kamak_server_add_tool(srv, &t) == KAMAK_OK);
    t.name = KAMAK_STR("ask");
    t.input_schema = KAMAK_STR("");
    t.fn = h_ask;
    CHECK(kamak_server_add_tool(srv, &t) == KAMAK_OK);
    t.name = KAMAK_STR("job");
    t.fn = h_job;
    t.task_support = KAMAK_TASK_OPTIONAL;
    CHECK(kamak_server_add_tool(srv, &t) == KAMAK_OK);
    kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
    r.uri = KAMAK_STR("x://fixed");
    r.name = KAMAK_STR("fixed");
    r.fn = h_text;
    CHECK(kamak_server_add_resource(srv, &r) == KAMAK_OK);
    kamak_resource_template_def rt = KAMAK_RESOURCE_TEMPLATE_DEF_INIT;
    rt.uri_template = KAMAK_STR("x://t/{name}{?q,r}");
    rt.name = KAMAK_STR("tmpl");
    rt.fn = h_text;
    CHECK(kamak_server_add_resource_template(srv, &rt) == KAMAK_OK);
    static const kamak_prompt_arg args[] = {{KAMAK_STR_INIT("a"), {NULL, 0}, {NULL, 0}, true}};
    kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
    p.name = KAMAK_STR("p");
    p.args = args;
    p.arg_count = 1;
    p.fn = h_text;
    CHECK(kamak_server_add_prompt(srv, &p) == KAMAK_OK);
    CHECK(kamak_server_set_completion(srv, h_text, NULL) == KAMAK_OK);
    kamak_extension_def x = KAMAK_EXTENSION_DEF_INIT;
    x.id = KAMAK_STR("x/ext");
    x.settings = KAMAK_STR("{\"a\":1}");
    CHECK(kamak_server_add_extension(srv, &x) == KAMAK_OK);
    kamak_method_def m = KAMAK_METHOD_DEF_INIT;
    m.kind = KAMAK_METHOD_REQUEST;
    m.name = KAMAK_STR("x/req");
    m.extension = x.id;
    m.require_client = true;
    m.params_schema = KAMAK_STR("{\"required\":[\"q\"],\"additionalProperties\":false,"
                                "\"properties\":{\"q\":{\"type\":[\"string\",\"array\"]}}}");
    m.result_schema = KAMAK_STR("{\"properties\":{\"q\":{\"maxItems\":4}}}");
    m.fn = h_custom;
    CHECK(kamak_server_add_method(srv, &m) == KAMAK_OK);
    m = (kamak_method_def)KAMAK_METHOD_DEF_INIT;
    m.kind = KAMAK_METHOD_NOTIFICATION;
    m.name = KAMAK_STR("x/note");
    m.params_schema = KAMAK_STR("{\"properties\":{\"n\":{\"type\":\"integer\"}}}");
    m.fn = h_custom;
    CHECK(kamak_server_add_method(srv, &m) == KAMAK_OK);
    CHECK(kamak_server_start(srv) == KAMAK_OK);
    return srv;
}

/* Copies the string after `before` in the last message c holds to out. */
static void copy_member(const capture *c, const char *before, char *out, size_t cap)
{
    const char *s = strstr(c->last, before);
    CHECK(s != NULL);
    s += strlen(before);
    size_t n = (size_t)(strchr(s, '"') - s);
    CHECK(n < cap);
    memcpy(out, s, n);
    out[n] = '\0';
}

static void create_task(void)
{
    static const char job[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"job\","
        "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
        "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":{},"
        "\"extensions\":{\"io.modelcontextprotocol/tasks\":{}}}}}}";
    capture c;
    dispatch_checked(job, sizeof job - 1, &c);
    copy_member(&c, "\"taskId\":\"", g_task, sizeof g_task);
    free(c.last);
}

/* Ends and forgets the tasks an input created. */
static void drop_tasks(kamak_server *srv)
{
    kamak_server_cancel_tasks(srv);
    g_now = NOW + TASK_TTL;
    CHECK(kamak_server_task_count(srv) == 0);
    g_now = NOW;
}

static void init(void)
{
    g_srv = make_server(false);
    g_sess = make_server(true);

    static const char ask[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"ask\","
        "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
        "\"io.modelcontextprotocol/clientCapabilities\":{\"elicitation\":{}}}}}";
    capture c;
    dispatch_checked(ask, sizeof ask - 1, &c);
    copy_member(&c, "\"requestState\":\"", g_state, sizeof g_state);
    free(c.last);
}

#define MAX_LINES 16

/* Runs the lines of msg on a fresh session and connection of g_sess. */
static void run_session(char *msg, size_t len, bool fixed_init)
{
    static const char init_msg[] =
        "{\"jsonrpc\":\"2.0\",\"id\":0,\"method\":\"initialize\",\"params\":{"
        "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{\"elicitation\":{},"
        "\"sampling\":{},\"roots\":{}},\"clientInfo\":{\"name\":\"fuzz\",\"version\":\"1\"}}}";
    static const char initialized[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}";
    kamak_conn *conn = NULL;
    kamak_session *s = NULL;
    CHECK(kamak_conn_create(g_sess, &conn) == KAMAK_OK);
    CHECK(kamak_session_create(g_sess, &s) == KAMAK_OK);
    capture notes = {0};
    notes.notify_only = true;
    kamak_sink note_sink = {(uint32_t)sizeof(kamak_sink), cap_send, NULL, &notes};
    kamak_session_set_sink(s, &note_sink);
    capture c[MAX_LINES + 2];
    size_t n = 0;
    if (fixed_init) {
        CHECK(dispatch_on(g_sess, s, conn, init_msg, sizeof init_msg - 1, &c[n++]) == KAMAK_OK);
        CHECK(kamak_session_is_active(s));
        CHECK(dispatch_on(g_sess, s, conn, initialized, sizeof initialized - 1, &c[n++]) ==
              KAMAK_OK);
    }
    for (size_t off = 0; off <= len && n < MAX_LINES + 2;) {
        char *nl = memchr(msg + off, '\n', len - off);
        size_t end = nl != NULL ? (size_t)(nl - msg) : len;
        (void)dispatch_on(g_sess, s, conn, msg + off, end - off, &c[n++]);
        off = end + 1;
    }
    CHECK(kamak_server_notify_list_changed(g_sess, KAMAK_LIST_TOOLS | KAMAK_LIST_PROMPTS |
                                                       KAMAK_LIST_RESOURCES) == KAMAK_OK);
    CHECK(kamak_server_notify_resource_updated(g_sess, KAMAK_STR("x://fixed")) == KAMAK_OK);
    kamak_conn_end_subscriptions(conn);
    kamak_session_destroy(s);
    kamak_conn_destroy(conn);
    for (size_t i = 0; i < n; i++) {
        check_ended(&c[i]);
        free(c[i].last);
    }
    CHECK(notes.finals == 0);
    free(notes.last);
    CHECK(kamak_server_subscription_count(g_sess) == 0);
}

static bool token_at(const uint8_t *data, size_t size, size_t i, const char *token)
{
    size_t n = strlen(token);
    return n <= size - i && memcmp(data + i, token, n) == 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (g_srv == NULL) {
        init();
    }
    if (size > (1u << 20)) {
        return 0;
    }
    char mode = size != 0 ? (char)data[0] : '\0';
    if (mode == 'L' || mode == 'S') {
        data++;
        size--;
    }
    /* Expand the tokens. */
    static const struct {
        const char *token, *value;
    } tokens[] = {{"@STATE@", g_state}, {"@TASK@", g_task}};
    g_random = 1;
    size_t cap = size + 1;
    bool task = false;
    for (size_t i = 0; i < size; i++) {
        int t = token_at(data, size, i, tokens[0].token)   ? 0
                : token_at(data, size, i, tokens[1].token) ? 1
                                                           : -1;
        if (t == 1 && !task) {
            create_task();
            task = true;
        }
        cap += t >= 0 ? strlen(tokens[t].value) : 0;
    }
    char *msg = malloc(cap);
    CHECK(msg != NULL);
    size_t len = 0;
    for (size_t i = 0; i < size;) {
        int t = token_at(data, size, i, tokens[0].token)   ? 0
                : token_at(data, size, i, tokens[1].token) ? 1
                                                           : -1;
        if (t >= 0) {
            size_t n = strlen(tokens[t].value);
            memcpy(msg + len, tokens[t].value, n);
            len += n;
            i += strlen(tokens[t].token);
        } else {
            msg[len++] = (char)data[i++];
        }
    }
    if (mode == 'L' || mode == 'S') {
        run_session(msg, len, mode == 'L');
    } else {
        /* Only a subscription stays open: it hears of the tasks' end, then ends too. */
        capture c;
        kamak_conn *conn = NULL;
        CHECK(kamak_conn_create(g_srv, &conn) == KAMAK_OK);
        kamak_status st = dispatch_on(g_srv, NULL, conn, msg, len, &c);
        CHECK(kamak_server_subscription_count(g_srv) == (st == KAMAK_PENDING ? 1u : 0u));
        kamak_server_cancel_tasks(g_srv);
        kamak_conn_end_subscriptions(conn);
        kamak_conn_destroy(conn);
        check_ended(&c);
        free(c.last);
    }
    drop_tasks(g_srv);
    drop_tasks(g_sess);
    free(msg);
    return 0;
}
