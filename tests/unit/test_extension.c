/* SPDX-License-Identifier: Apache-2.0 */
/* Extensions and custom methods (SEP-3371) through an in-memory sink. */
#define KAMAK_NO_DEPRECATION_WARNINGS /* logging */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kamak/client.h"
#include "kamak/server.h"
#include "test_alloc.h"
#include "utest.h"

/* Options for kamak_memory_transport_create(), as an argument. */
#define MEMORY_OPTIONS(is_http)                                                                    \
    (&(kamak_memory_transport_options){                                                            \
        .struct_size = (uint32_t)sizeof(kamak_memory_transport_options), .http = (is_http)})

/* ---- In-memory sink ------------------------------------------------------- */

enum { MAX_MSGS = 16 };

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

static bool has(const capture *c, const char *needle)
{
    return strstr(cap_last(c), needle) != NULL;
}

#define SEARCH "com.example/search"
#define META_CAPS(caps)                                                                            \
    "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                       \
    "\"io.modelcontextprotocol/clientCapabilities\":" caps "}"
#define META META_CAPS("{}")
#define META_EXT META_CAPS("{\"extensions\":{\"" SEARCH "\":{\"depth\":3}}}")
#define REQ(method, meta, params)                                                                  \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" method "\",\"params\":{" meta params "}}"
#define NOTE(method, params) "{\"jsonrpc\":\"2.0\",\"method\":\"" method "\"" params "}"

static kamak_status dispatch_on(kamak_server *srv, kamak_conn *conn, kamak_session *s, capture *c,
                                const char *json)
{
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = kamak_str_from_cstr(json);
    in.conn = conn;
    in.session = s;
    in.principal = KAMAK_STR("alice");
    in.scopes = KAMAK_STR("read write");
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, c};
    return kamak_server_dispatch(srv, &in, &sink);
}

static kamak_status dispatch(kamak_server *srv, capture *c, const char *json)
{
    cap_reset(c);
    return dispatch_on(srv, NULL, NULL, c, json);
}

/* ---- Fixtures ------------------------------------------------------------- */

typedef struct warnings {
    size_t count;
    char last[512];
} warnings;

static void on_warning(void *user, kamak_str message)
{
    warnings *w = user;
    w->count++;
    (void)snprintf(w->last, sizeof w->last, "%.*s", (int)message.len, message.ptr);
}

static kamak_server *new_server(const kamak_allocator *alloc, warnings *w, bool tasks)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.allocator = alloc;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    if (w != NULL) {
        o.on_warning = on_warning;
        o.warning_user = w;
    }
    kamak_task_options t = KAMAK_TASK_OPTIONS_INIT;
    if (tasks) {
        o.tasks = &t;
    }
    kamak_server *srv = NULL;
    return kamak_server_create(&o, &srv) == KAMAK_OK ? srv : NULL;
}

static kamak_status add_ext(kamak_server *srv, const char *id)
{
    kamak_extension_def d = KAMAK_EXTENSION_DEF_INIT;
    d.id = kamak_str_from_cstr(id);
    return kamak_server_add_extension(srv, &d);
}

static kamak_status h_empty(kamak_call *call, void *user)
{
    (void)call;
    (void)user;
    return KAMAK_OK;
}

static kamak_status add_request(kamak_server *srv, const char *name, kamak_handler_fn fn,
                                void *user)
{
    kamak_method_def d = KAMAK_METHOD_DEF_INIT;
    d.kind = KAMAK_METHOD_REQUEST;
    d.name = kamak_str_from_cstr(name);
    d.fn = fn;
    d.user = user;
    return kamak_server_add_method(srv, &d);
}

static kamak_status add_note(kamak_server *srv, const char *name, const char *schema,
                             kamak_handler_fn fn, void *user)
{
    kamak_method_def d = KAMAK_METHOD_DEF_INIT;
    d.kind = KAMAK_METHOD_NOTIFICATION;
    d.name = kamak_str_from_cstr(name);
    d.params_schema = kamak_str_from_cstr(schema);
    d.fn = fn;
    d.user = user;
    return kamak_server_add_method(srv, &d);
}

static kamak_status add_tool(kamak_server *srv, kamak_handler_fn fn, void *user)
{
    kamak_tool_def d = KAMAK_TOOL_DEF_INIT;
    d.name = KAMAK_STR("tool");
    d.fn = fn;
    d.user = user;
    return kamak_server_add_tool(srv, &d);
}

/* ---- Registering extensions ------------------------------------------------ */

UTEST(extension, ids_are_checked)
{
    static const char *const good[] = {"com.example/search", "a/b", "x-1.y2/a-b_c.d",
                                       "io.modelcontextprotocol/skills"};
    static const char *const bad[] = {
        "",         "search", "/search", "com.example/", "1com/a", "com./a", ".com/a", "com-/a",
        "com-.b/a", "co m/a", "a/b/c",   "a/-b",         "a/b.",   "a/b c",  "a..b/c", "a_b/c"};
    kamak_server *srv = new_server(NULL, NULL, false);
    ASSERT_TRUE(srv != NULL);
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        EXPECT_EQ(KAMAK_OK, add_ext(srv, good[i]));
        EXPECT_TRUE(kamak_server_has_extension(srv, kamak_str_from_cstr(good[i])));
        EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_ext(srv, good[i]));
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, add_ext(srv, bad[i]));
        EXPECT_FALSE(kamak_server_has_extension(srv, kamak_str_from_cstr(bad[i])));
    }
    /* Implemented by the library, so taken even when it is off. */
    EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_ext(srv, KAMAK_EXTENSION_TASKS));
    EXPECT_FALSE(kamak_server_has_extension(srv, KAMAK_STR(KAMAK_EXTENSION_TASKS)));

    kamak_extension_def d = KAMAK_EXTENSION_DEF_INIT;
    d.id = KAMAK_STR("c/d");
    d.needs = 1u << 20;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_extension(srv, &d));
    d.needs = 0;
    d.settings = KAMAK_STR("[]");
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, kamak_server_add_extension(srv, &d));
    d.settings = KAMAK_STR("{");
    EXPECT_EQ(KAMAK_ERR_PARSE, kamak_server_add_extension(srv, &d));
    d.settings = KAMAK_STR("");
    d.depends_on_count = 1;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_extension(srv, &d));
    d.depends_on_count = 0;
    d.struct_size = (uint32_t)sizeof d + 8;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_add_extension(srv, &d));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_extension(srv, NULL));
    EXPECT_FALSE(kamak_server_has_extension(srv, KAMAK_STR("c/d")));

    /* None of these was added, so they do not keep the server from starting. */
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, add_ext(srv, "late/one"));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, add_request(srv, "late/two", h_empty, NULL));
    kamak_server_destroy(srv);
}

#define INITIALIZE                                                                                 \
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":"     \
    "\"2025-11-25\",\"capabilities\":{},\"clientInfo\":{\"name\":\"c\",\"version\":\"1\"}}}"

UTEST(extension, declared_in_stateless_capabilities_only)
{
    kamak_server *srv = new_server(NULL, NULL, true);
    ASSERT_TRUE(srv != NULL);
    kamak_extension_def d = KAMAK_EXTENSION_DEF_INIT;
    d.id = KAMAK_STR(SEARCH);
    d.settings = KAMAK_STR("{ \"max\": 5 }");
    ASSERT_EQ(KAMAK_OK, kamak_server_add_extension(srv, &d));
    ASSERT_EQ(KAMAK_OK, add_ext(srv, "com.example/audit"));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    static const char want[] = "\"extensions\":{\"io.modelcontextprotocol/tasks\":{},"
                               "\"com.example/search\":{\"max\":5},\"com.example/audit\":{}}";
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ("server/discover", META, "")));
    EXPECT_TRUE(has(&c, want));
    /* Still there when a later registration publishes new capabilities. */
    ASSERT_EQ(KAMAK_OK, add_tool(srv, h_empty, NULL));
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ("server/discover", META, "")));
    EXPECT_TRUE(has(&c, want));
    EXPECT_TRUE(has(&c, "\"tools\":{}"));
    cap_reset(&c);
    kamak_session *s = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
    ASSERT_EQ(KAMAK_OK, dispatch_on(srv, NULL, s, &c, INITIALIZE));
    EXPECT_TRUE(has(&c, "\"capabilities\""));
    EXPECT_FALSE(has(&c, "extensions"));
    cap_reset(&c);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(extension, dependencies_are_checked_at_start)
{
    warnings w = {0};
    kamak_server *srv = new_server(NULL, &w, false);
    ASSERT_TRUE(srv != NULL);
    kamak_extension_def d = KAMAK_EXTENSION_DEF_INIT;
    const kamak_str deps[] = {KAMAK_STR_INIT("com.example/index")};
    d.id = KAMAK_STR(SEARCH);
    d.needs = KAMAK_FEATURE_TOOLS | KAMAK_FEATURE_COMPLETION;
    d.depends_on = deps;
    d.depends_on_count = 1;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_extension(srv, &d));
    EXPECT_EQ((size_t)0, w.count);

    /* Each is named, and the server can be completed and started again. */
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, kamak_server_start(srv));
    EXPECT_STREQ("extension com.example/search: the server does not have tools, which it needs",
                 w.last);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, h_empty, NULL));
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, kamak_server_start(srv));
    EXPECT_TRUE(strstr(w.last, "does not have completions") != NULL);
    ASSERT_EQ(KAMAK_OK, kamak_server_set_completion(srv, h_empty, NULL));
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, kamak_server_start(srv));
    EXPECT_TRUE(strstr(w.last, "does not have com.example/index") != NULL);
    ASSERT_EQ(KAMAK_OK, add_ext(srv, "com.example/index"));
    EXPECT_EQ(KAMAK_OK, kamak_server_start(srv));
    EXPECT_EQ((size_t)3, w.count);
    kamak_server_destroy(srv);
}

UTEST(extension, other_features_as_dependencies)
{
    static const unsigned bits[] = {KAMAK_FEATURE_PROMPTS, KAMAK_FEATURE_RESOURCES,
                                    KAMAK_FEATURE_TASKS};
    for (size_t i = 0; i < 3; i++) {
        for (int met = 0; met < 2; met++) {
            kamak_server *srv = new_server(NULL, NULL, met == 1 && bits[i] == KAMAK_FEATURE_TASKS);
            ASSERT_TRUE(srv != NULL);
            kamak_extension_def d = KAMAK_EXTENSION_DEF_INIT;
            const kamak_str tasks = KAMAK_STR(KAMAK_EXTENSION_TASKS);
            d.id = KAMAK_STR(SEARCH);
            d.needs = bits[i];
            if (bits[i] == KAMAK_FEATURE_TASKS) {
                d.depends_on = &tasks; /* the built-in one counts as an extension too */
                d.depends_on_count = 1;
            }
            ASSERT_EQ(KAMAK_OK, kamak_server_add_extension(srv, &d));
            if (met == 1 && bits[i] == KAMAK_FEATURE_PROMPTS) {
                kamak_prompt_def p = KAMAK_PROMPT_DEF_INIT;
                p.name = KAMAK_STR("p");
                p.fn = h_empty;
                ASSERT_EQ(KAMAK_OK, kamak_server_add_prompt(srv, &p));
            }
            if (met == 1 && bits[i] == KAMAK_FEATURE_RESOURCES) {
                kamak_resource_def r = KAMAK_RESOURCE_DEF_INIT;
                r.uri = KAMAK_STR("x://a");
                r.name = KAMAK_STR("a");
                r.fn = h_empty;
                ASSERT_EQ(KAMAK_OK, kamak_server_add_resource(srv, &r));
            }
            EXPECT_EQ(met == 1 ? KAMAK_OK : KAMAK_ERR_NOT_FOUND, kamak_server_start(srv));
            kamak_server_destroy(srv);
        }
    }
}

typedef struct pkg {
    char *log; /* appended to by destroy */
    char tag;
    kamak_status result;
    kamak_status start_inside;
    const struct pkg *nested;
} pkg;

static void pkg_destroy(void *user)
{
    const pkg *p = user;
    size_t n = strlen(p->log);
    p->log[n] = p->tag;
    p->log[n + 1] = '\0';
}

static kamak_status pkg_setup(kamak_server *srv, void *user)
{
    pkg *p = user;
    p->start_inside = kamak_server_start(srv);
    kamak_method_def m = KAMAK_METHOD_DEF_INIT;
    char name[] = "com.example/x";
    name[12] = p->tag;
    m.kind = KAMAK_METHOD_REQUEST;
    m.name = kamak_str_from_cstr(name);
    m.extension = m.name; /* listed already */
    m.fn = h_empty;
    kamak_status st = kamak_server_add_method(srv, &m);
    if (st == KAMAK_OK && p->nested != NULL) {
        kamak_extension_def d = KAMAK_EXTENSION_DEF_INIT;
        name[12] = p->nested->tag;
        d.id = kamak_str_from_cstr(name);
        d.setup = pkg_setup;
        d.destroy = pkg_destroy;
        d.user = (void *)(uintptr_t)p->nested;
        st = kamak_server_add_extension(srv, &d);
    }
    return st == KAMAK_OK ? p->result : st;
}

static kamak_status install(kamak_server *srv, pkg *p)
{
    char id[] = "com.example/x";
    id[12] = p->tag;
    kamak_extension_def d = KAMAK_EXTENSION_DEF_INIT;
    d.id = kamak_str_from_cstr(id);
    d.setup = pkg_setup;
    d.destroy = pkg_destroy;
    d.user = p;
    return kamak_server_add_extension(srv, &d);
}

UTEST(extension, setup_registers_and_destroy_runs_in_reverse)
{
    char log[8] = "";
    pkg c = {log, 'c', KAMAK_OK, KAMAK_OK, NULL};
    pkg a = {log, 'a', KAMAK_OK, KAMAK_OK, &c}; /* adds c from its setup */
    pkg b = {log, 'b', KAMAK_OK, KAMAK_OK, NULL};
    kamak_server *srv = new_server(NULL, NULL, false);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, install(srv, &a));
    ASSERT_EQ(KAMAK_OK, install(srv, &b));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, a.start_inside);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, c.start_inside);
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture cap = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &cap, REQ("com.example/c", META, "")));
    EXPECT_TRUE(has(&cap, "\"resultType\":\"complete\""));
    cap_reset(&cap);
    EXPECT_STREQ("", log);
    kamak_server_destroy(srv);
    EXPECT_STREQ("bca", log);
}

UTEST(extension, failed_setup_blocks_the_start)
{
    char log[8] = "";
    warnings w = {0};
    pkg a = {log, 'a', KAMAK_OK, KAMAK_OK, NULL};
    pkg b = {log, 'b', KAMAK_ERR_IO, KAMAK_OK, NULL};
    kamak_server *srv = new_server(NULL, &w, false);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, install(srv, &a));
    EXPECT_EQ(KAMAK_ERR_IO, install(srv, &b));
    EXPECT_TRUE(strstr(w.last, "extension com.example/b: setup failed: ") != NULL);
    EXPECT_TRUE(kamak_server_has_extension(srv, KAMAK_STR("com.example/a")));
    EXPECT_FALSE(kamak_server_has_extension(srv, KAMAK_STR("com.example/b")));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_server_start(srv));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_server_start(srv));
    capture c = {0};
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, dispatch(srv, &c, REQ("com.example/a", META, "")));
    kamak_server_destroy(srv);
    EXPECT_STREQ("a", log); /* b was not added: its user pointer is still the caller's */
}

/* ---- Registering methods ---------------------------------------------------- */

UTEST(extension, method_definitions_are_checked)
{
    kamak_server *srv = new_server(NULL, NULL, false);
    ASSERT_TRUE(srv != NULL);
    static const char *const bad[] = {"", "rpc.x", "a b", "a\tb", "caf\xc3\xa9/x", "a\x7f"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, add_request(srv, bad[i], h_empty, NULL));
    }
    /* A namespace is not required: official extensions use plain names. */
    EXPECT_EQ(KAMAK_OK, add_request(srv, "skills/list", h_empty, NULL));
    EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_request(srv, "skills/list", h_empty, NULL));
    EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_note(srv, "skills/list", "", h_empty, NULL));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, add_request(srv, "a/nofn", NULL, NULL));

    kamak_method_def d = KAMAK_METHOD_DEF_INIT;
    d.name = KAMAK_STR("a/x");
    d.fn = h_empty;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_method(srv, &d)); /* no kind */
    d.kind = KAMAK_METHOD_REQUEST;
    d.extension = KAMAK_STR(SEARCH);
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, kamak_server_add_method(srv, &d));
    d.extension = KAMAK_STR("");
    d.require_client = true;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_method(srv, &d));
    d.require_client = false;
    d.params_schema = KAMAK_STR("{");
    EXPECT_EQ(KAMAK_ERR_PARSE, kamak_server_add_method(srv, &d));
    d.params_schema = KAMAK_STR("{\"minLength\":-1}");
    EXPECT_EQ(KAMAK_ERR_PARSE, kamak_server_add_method(srv, &d));
    d.params_schema = KAMAK_STR("{\"type\":\"object\"}");
    d.result_schema = KAMAK_STR("{\"patternProperties\":{}}");
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_add_method(srv, &d));
    kamak_schema_options so = KAMAK_SCHEMA_OPTIONS_INIT;
    so.unknown_keywords = KAMAK_SCHEMA_UNKNOWN_IGNORE;
    d.schema_options = &so;
    EXPECT_EQ(KAMAK_OK, kamak_server_add_method(srv, &d));
    d.name = KAMAK_STR("a/y");
    d.kind = KAMAK_METHOD_NOTIFICATION;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_server_add_method(srv, &d)); /* has no result */
    d.struct_size = (uint32_t)sizeof d + 8;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_server_add_method(srv, &d));
    kamak_server_destroy(srv);
}

/* Reads a whole file; free() it. */
static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    size_t cap = (size_t)4 * 1024 * 1024;
    char *p = malloc(cap);
    *len = p != NULL ? fread(p, 1, cap, f) : 0;
    (void)fclose(f);
    return p;
}

UTEST(extension, every_method_of_the_schemas_is_reserved)
{
    static const char *const files[] = {KAMAK_SPEC_DIR "/2025-11-25/schema.json",
                                        KAMAK_SPEC_DIR "/2026-07-28/schema.json"};
    kamak_server *srv = new_server(NULL, NULL, false);
    ASSERT_TRUE(srv != NULL);
    size_t checked = 0;
    for (size_t i = 0; i < 2; i++) {
        size_t len = 0;
        char *text = read_file(files[i], &len);
        ASSERT_TRUE(text != NULL);
        kamak_json_doc *doc = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_json_parse(text, len, NULL, NULL, &doc, NULL));
        kamak_json_iter it;
        ASSERT_TRUE(kamak_json_obj_iter_init(
            kamak_json_obj_get(kamak_json_doc_root(doc), KAMAK_STR("$defs")), &it));
        const kamak_json *def;
        while ((def = kamak_json_obj_iter_next(&it, NULL)) != NULL) {
            const kamak_json *m = kamak_json_obj_get(
                kamak_json_obj_get(def, KAMAK_STR("properties")), KAMAK_STR("method"));
            kamak_str name;
            if (kamak_json_get_string(kamak_json_obj_get(m, KAMAK_STR("const")), &name) ==
                KAMAK_OK) {
                EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_request(srv, name.ptr, h_empty, NULL));
                EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_note(srv, name.ptr, "", h_empty, NULL));
                checked++;
            }
        }
        kamak_json_doc_free(doc);
        free(text);
    }
    EXPECT_GT(checked, (size_t)40);
    /* The Tasks extension's are too, even when it is off. */
    EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_request(srv, "tasks/update", h_empty, NULL));
    EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, add_note(srv, "notifications/tasks", "", h_empty, NULL));
    kamak_server_destroy(srv);
}

/* ---- Requests --------------------------------------------------------------- */

typedef enum mode {
    R_FIELDS,
    R_OBJECT,
    R_WRONG, /* a result the schema refuses */
    R_FAIL,
    R_ASK,
    R_PEND,
    R_NOTIFY
} mode;

typedef struct probe {
    mode m;
    int runs;
    kamak_call *call;
    kamak_status st[6];
} probe;

static kamak_status h_search(kamak_call *call, void *user)
{
    probe *p = user;
    kamak_json_builder *b = kamak_call_builder(call);
    p->runs++;
    switch (p->m) {
    case R_FIELDS:
        if (kamak_call_get_kind(call) != KAMAK_CALL_CUSTOM ||
            !kamak_str_eq(kamak_call_name(call), KAMAK_STR(SEARCH)) ||
            !kamak_str_eq(kamak_call_principal(call), KAMAK_STR("alice")) ||
            !kamak_call_has_scope(call, KAMAK_STR("write")) || kamak_call_meta(call) == NULL) {
            return KAMAK_ERR_INTERNAL;
        }
        p->st[0] = kamak_call_set_result_field(call, KAMAK_STR("ttlMs"), kamak_json_mut_null(b));
        p->st[1] = kamak_call_add_text(call, KAMAK_STR("not a tool"));
        return kamak_call_set_result_field(call, KAMAK_STR("hits"), kamak_json_mut_int64(b, 2));
    case R_OBJECT: {
        p->st[0] = kamak_call_set_result(call, kamak_json_mut_array(b));
        p->st[1] = kamak_call_set_result(
            call, kamak_json_mut_parse(b, KAMAK_STR("{\"resultType\":1}"), NULL));
        p->st[2] =
            kamak_call_set_result(call, kamak_json_mut_parse(b, KAMAK_STR("{\"ttlMs\":1}"), NULL));
        p->st[3] =
            kamak_call_set_result(call, kamak_json_mut_parse(b, KAMAK_STR("{\"_meta\":1}"), NULL));
        p->st[4] = kamak_call_set_cache(call, (kamak_cache_hint){60000, KAMAK_CACHE_PUBLIC});
        return kamak_call_set_result(
            call, kamak_json_mut_parse(b, KAMAK_STR("{\"hits\":3,\"_meta\":{\"a/b\":1}}"), NULL));
    }
    case R_WRONG:
        return kamak_call_set_result_field(call, KAMAK_STR("hits"),
                                           kamak_json_mut_string(b, KAMAK_STR("many")));
    case R_FAIL:
        return kamak_call_fail(call, -32050, KAMAK_STR("index offline"), NULL);
    case R_ASK:
        p->st[0] = kamak_call_request_input(call, KAMAK_STR("k"), KAMAK_STR("roots/list"), NULL);
        p->st[1] = kamak_call_set_state(call, "s", 1);
        return KAMAK_INPUT_REQUIRED;
    case R_PEND:
        p->call = call;
        return KAMAK_PENDING;
    default: /* R_NOTIFY */
        p->st[0] = kamak_call_notify(call, KAMAK_STR("com.example/hit"), KAMAK_STR("{ \"n\": 1 }"));
        p->st[1] =
            kamak_call_notify(call, KAMAK_STR("com.example/hit"), KAMAK_STR("{\"n\":\"x\"}"));
        p->st[2] = kamak_call_notify(call, KAMAK_STR("com.example/other"), KAMAK_STR(""));
        p->st[3] = kamak_call_notify(call, KAMAK_STR("notifications/progress"), KAMAK_STR("{}"));
        p->st[4] = kamak_call_notify(call, KAMAK_STR("com.example/idle"), KAMAK_STR(""));
        p->st[5] = kamak_call_notify(call, KAMAK_STR("com.example/idle"), KAMAK_STR("[]"));
        return KAMAK_OK;
    }
}

/* A server with the search extension, whose handler follows p. */
static kamak_server *search_server(const kamak_allocator *alloc, warnings *w, probe *p,
                                   bool require_client)
{
    kamak_server *srv = new_server(alloc, w, false);
    if (srv == NULL) {
        return NULL;
    }
    kamak_method_def m = KAMAK_METHOD_DEF_INIT;
    m.kind = KAMAK_METHOD_REQUEST;
    m.name = KAMAK_STR(SEARCH);
    m.extension = KAMAK_STR(SEARCH);
    /* Closed schemas: `_meta` and `resultType` must not count. */
    m.params_schema = KAMAK_STR("{\"type\":\"object\",\"required\":[\"query\"],\"properties\":{"
                                "\"query\":{\"type\":\"string\"},\"requestState\":{}},"
                                "\"additionalProperties\":false}");
    m.result_schema = KAMAK_STR("{\"type\":\"object\",\"properties\":{\"hits\":{\"type\":"
                                "\"integer\"},\"ttlMs\":{},\"cacheScope\":{}},"
                                "\"additionalProperties\":false}");
    m.require_client = require_client;
    m.fn = h_search;
    m.user = p;
    if (add_ext(srv, SEARCH) != KAMAK_OK || kamak_server_add_method(srv, &m) != KAMAK_OK ||
        add_note(srv, "com.example/hit",
                 "{\"properties\":{\"n\":{\"type\":\"integer\"}},\"additionalProperties\":false}",
                 NULL, NULL) != KAMAK_OK ||
        add_note(srv, "com.example/idle", "", NULL, NULL) != KAMAK_OK ||
        kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return NULL;
    }
    return srv;
}

#define Q ",\"query\":\"x\""

UTEST(extension, request_runs_its_handler)
{
    probe p = {0};
    kamak_server *srv = search_server(NULL, NULL, &p, false);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META, Q)));
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"hits\":2,\"resultType\":\"complete\","
                 "\"_meta\":{\"io.modelcontextprotocol/serverInfo\":{\"name\":\"t\","
                 "\"version\":\"1\"}}}}",
                 cap_last(&c));
    EXPECT_EQ(KAMAK_SINK_FINAL, c.flags[0]);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, p.st[0]);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, p.st[1]);

    p.m = R_OBJECT;
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META, Q)));
    EXPECT_TRUE(has(&c, "\"hits\":3"));
    EXPECT_TRUE(has(&c, "\"a/b\":1"));
    EXPECT_TRUE(has(&c, "\"ttlMs\":60000,\"cacheScope\":\"public\""));
    EXPECT_TRUE(has(&c, "\"resultType\":\"complete\""));
    EXPECT_TRUE(has(&c, "serverInfo"));
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, p.st[0]);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, p.st[1]);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, p.st[2]);
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, p.st[3]);
    EXPECT_EQ(KAMAK_OK, p.st[4]);

    p.m = R_FAIL;
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META, Q)));
    EXPECT_TRUE(has(&c, "\"code\":-32050,\"message\":\"index offline\""));

    /* The engine's checks come first, and unknown names stay unknown. */
    p.runs = 0;
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" SEARCH "\"}"));
    EXPECT_TRUE(has(&c, "_meta is required"));
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ("com.example/searc", META, Q)));
    EXPECT_TRUE(has(&c, "\"code\":-32601"));
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ("com.example/hit", META, "")));
    EXPECT_TRUE(has(&c, "\"code\":-32601"));
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, NOTE(SEARCH, ",\"params\":{\"query\":\"x\"}")));
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ(0, p.runs);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(extension, params_and_results_are_checked)
{
    warnings w = {0};
    probe p = {0};
    kamak_server *srv = search_server(NULL, &w, &p, false);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META, ",\"query\":5,\"more\":1")));
    EXPECT_TRUE(has(&c, "\"code\":-32602"));
    EXPECT_TRUE(has(&c, "Invalid params for com.example/search:\\nparams/query: "));
    EXPECT_TRUE(has(&c, "more"));
    EXPECT_FALSE(has(&c, "_meta"));
    EXPECT_EQ(KAMAK_SINK_FINAL, c.flags[0]); /* not a rejected envelope: HTTP 200 */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META, "")));
    EXPECT_TRUE(has(&c, "\"code\":-32602"));
    EXPECT_EQ(0, p.runs);
    EXPECT_EQ((size_t)0, w.count); /* a client's mistake is not the application's */

    /* `requestState` is an ordinary member here, not sealed state. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META, Q ",\"requestState\":\"mine\"")));
    EXPECT_TRUE(has(&c, "\"hits\":2"));

    p.m = R_WRONG;
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META, Q)));
    EXPECT_TRUE(has(&c, "\"code\":-32603,\"message\":\"Internal error\""));
    EXPECT_FALSE(has(&c, "many"));
    EXPECT_EQ((size_t)1, w.count);
    EXPECT_TRUE(strstr(w.last, "the result of com.example/search does not match its schema:\n"
                               "result/hits: ") != NULL);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(extension, client_support_is_enforced)
{
    probe p = {0};
    kamak_server *srv = search_server(NULL, NULL, &p, true);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    static const char *const without[] = {
        REQ(SEARCH, META, Q),
        REQ(SEARCH, META_CAPS("{\"extensions\":{\"" SEARCH "\":true}}"), Q),
        REQ(SEARCH, META_CAPS("{\"extensions\":{\"com.example/other\":{}}}"), Q),
        REQ(SEARCH, META, ""), /* before the params are looked at */
    };
    for (size_t i = 0; i < sizeof without / sizeof without[0]; i++) {
        ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, without[i]));
        EXPECT_TRUE(has(&c, "\"code\":-32021"));
        EXPECT_TRUE(has(&c, "\"data\":{\"requiredCapabilities\":{\"extensions\":{"
                            "\"com.example/search\":{}}}}"));
        EXPECT_EQ(KAMAK_SINK_FINAL | KAMAK_SINK_REJECTED, c.flags[0]);
    }
    EXPECT_EQ(0, p.runs);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META_EXT, Q)));
    EXPECT_TRUE(has(&c, "\"hits\":2"));
    cap_reset(&c);
    kamak_server_destroy(srv);
}

static kamak_status h_ext_tool(kamak_call *call, void *user)
{
    probe *p = user;
    int64_t depth = 0;
    const kamak_json *x = kamak_call_client_extension(call, KAMAK_STR(SEARCH));
    p->st[0] = kamak_json_get_int64(kamak_json_obj_get(x, KAMAK_STR("depth")), &depth);
    p->st[1] = kamak_call_notify(call, KAMAK_STR("com.example/idle"), KAMAK_STR(""));
    p->st[2] = kamak_call_require_extension(call, KAMAK_STR(""));
    p->st[3] = kamak_call_set_result(call, kamak_json_mut_object(kamak_call_builder(call)));
    kamak_status st = kamak_call_require_extension(call, KAMAK_STR(SEARCH));
    return st != KAMAK_OK ? st : kamak_call_add_text(call, KAMAK_STR("ok"));
}

#define CALL_TOOL(meta) REQ("tools/call", meta, ",\"name\":\"tool\"")

UTEST(extension, core_handlers_can_use_an_extension)
{
    probe p = {0};
    kamak_server *srv = search_server(NULL, NULL, &p, false);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_tool(srv, h_ext_tool, &p));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL_TOOL(META_EXT)));
    ASSERT_EQ((size_t)2, c.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"com.example/idle\"}", c.msgs[0]);
    EXPECT_TRUE(has(&c, "\"text\":\"ok\""));
    EXPECT_EQ(KAMAK_OK, p.st[0]);
    EXPECT_EQ(KAMAK_OK, p.st[1]);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, p.st[2]);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, p.st[3]);
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, CALL_TOOL(META)));
    EXPECT_TRUE(has(&c, "\"code\":-32021"));
    cap_reset(&c);

    /* Sessions of earlier revisions have neither the methods nor the notifications. */
    kamak_session *s = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
    ASSERT_EQ(KAMAK_OK, dispatch_on(srv, NULL, s, &c, INITIALIZE));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, dispatch_on(srv, NULL, s, &c, REQ(SEARCH, META_EXT, Q)));
    EXPECT_TRUE(has(&c, "\"code\":-32601"));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK, dispatch_on(srv, NULL, s, &c, CALL_TOOL(META_EXT)));
    EXPECT_EQ((size_t)1, c.count);
    EXPECT_TRUE(has(&c, "\"code\":-32602"));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, p.st[1]);
    cap_reset(&c);
    kamak_session_destroy(s);
    kamak_server_destroy(srv);
}

UTEST(extension, custom_requests_cannot_ask_for_input)
{
    probe p = {0};
    p.m = R_ASK;
    kamak_server *srv = search_server(NULL, NULL, &p, false);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META_CAPS("{\"roots\":{}}"), Q)));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, p.st[0]);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, p.st[1]);
    EXPECT_TRUE(has(&c, "\"code\":-32603"));
    EXPECT_FALSE(has(&c, "input_required"));
    cap_reset(&c);
    kamak_server_destroy(srv);
}

UTEST(extension, deferred_and_cancelled_requests)
{
    probe p = {0};
    p.m = R_PEND;
    kamak_server *srv = search_server(NULL, NULL, &p, false);
    ASSERT_TRUE(srv != NULL);
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    capture c = {0};
    ASSERT_EQ(KAMAK_PENDING, dispatch_on(srv, conn, NULL, &c, REQ(SEARCH, META, Q)));
    EXPECT_EQ((size_t)1, kamak_conn_inflight(conn));
    EXPECT_EQ(KAMAK_OK, kamak_call_notify(p.call, KAMAK_STR("com.example/idle"), KAMAK_STR("{}")));
    EXPECT_EQ((size_t)1, c.count);
    EXPECT_EQ(0u, c.flags[0]);
    kamak_call_complete(p.call, KAMAK_OK);
    EXPECT_EQ((size_t)1, c.done);
    EXPECT_EQ((size_t)2, c.count);
    cap_reset(&c);

    ASSERT_EQ(KAMAK_PENDING, dispatch_on(srv, conn, NULL, &c, REQ(SEARCH, META, Q)));
    capture n = {0};
    ASSERT_EQ(KAMAK_OK,
              dispatch_on(srv, conn, NULL, &n,
                          NOTE("notifications/cancelled", ",\"params\":{\"requestId\":1}")));
    EXPECT_TRUE(kamak_call_is_cancelled(p.call));
    EXPECT_EQ(KAMAK_OK, kamak_call_notify(p.call, KAMAK_STR("com.example/idle"), KAMAK_STR("{}")));
    kamak_call_complete(p.call, KAMAK_OK);
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)1, c.done);
    kamak_conn_destroy(conn);
    kamak_server_destroy(srv);
}

/* ---- Notifications ------------------------------------------------------------ */

UTEST(extension, notifications_are_sent_on_the_request_stream)
{
    probe p = {0};
    p.m = R_NOTIFY;
    kamak_server *srv = search_server(NULL, NULL, &p, false);
    ASSERT_TRUE(srv != NULL);
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ(SEARCH, META, Q)));
    ASSERT_EQ((size_t)3, c.count);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"com.example/hit\",\"params\":{\"n\":1}}",
                 c.msgs[0]);
    EXPECT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"com.example/idle\"}", c.msgs[1]);
    EXPECT_EQ(0u, c.flags[0]);
    EXPECT_TRUE(has(&c, "\"result\""));
    EXPECT_EQ(KAMAK_OK, p.st[0]);
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION, p.st[1]);
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, p.st[2]);
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, p.st[3]);
    EXPECT_EQ(KAMAK_OK, p.st[4]);
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, p.st[5]);
    cap_reset(&c);
    kamak_server_destroy(srv);
}

typedef struct heard {
    int runs;
    bool defer;
    kamak_call *call;
    bool details; /* params, principal and kind were as expected */
    bool version;
    bool caps;
    kamak_status notify;
} heard;

static kamak_status h_heard(kamak_call *call, void *user)
{
    heard *h = user;
    int64_t n = 0;
    h->runs++;
    h->call = call;
    h->details = kamak_call_get_kind(call) == KAMAK_CALL_NOTIFICATION &&
                 kamak_str_eq(kamak_call_name(call), KAMAK_STR("com.example/seen")) &&
                 kamak_str_eq(kamak_call_principal(call), KAMAK_STR("alice")) &&
                 kamak_json_get_int64(kamak_json_obj_get(kamak_call_params(call), KAMAK_STR("n")),
                                      &n) == KAMAK_OK &&
                 n == 7;
    h->version = kamak_str_eq(kamak_call_protocol_version(call), KAMAK_STR("2026-07-28"));
    h->caps = kamak_call_client_extension(call, KAMAK_STR(SEARCH)) != NULL;
    h->notify = kamak_call_notify(call, KAMAK_STR("com.example/seen"), KAMAK_STR("{\"n\":7}"));
    if (h->defer) {
        return KAMAK_PENDING;
    }
    /* Whatever a handler does, a notification is not answered. */
    return kamak_call_fail(call, -32000, KAMAK_STR("ignored"), NULL);
}

UTEST(extension, received_notifications_run_their_handler)
{
    heard h = {0};
    kamak_server *srv = new_server(NULL, NULL, false);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK,
              add_note(srv, "com.example/seen",
                       "{\"required\":[\"n\"],\"properties\":{\"n\":{\"type\":\"integer\"}},"
                       "\"additionalProperties\":false}",
                       h_heard, &h));
    ASSERT_EQ(KAMAK_OK, add_note(srv, "com.example/out", "", NULL, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, NOTE("com.example/seen", ",\"params\":{\"n\":7}")));
    EXPECT_EQ(1, h.runs);
    EXPECT_TRUE(h.details);
    EXPECT_FALSE(h.version);
    EXPECT_FALSE(h.caps);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, h.notify);
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)1, c.done);
    ASSERT_EQ(KAMAK_OK,
              dispatch(srv, &c, NOTE("com.example/seen", ",\"params\":{\"n\":7," META_EXT "}")));
    EXPECT_EQ(2, h.runs);
    EXPECT_TRUE(h.details);
    EXPECT_TRUE(h.version);
    EXPECT_TRUE(h.caps);

    static const char *const dropped[] = {
        NOTE("com.example/seen", ""),
        NOTE("com.example/seen", ",\"params\":{\"n\":\"7\"}"),
        NOTE("com.example/seen", ",\"params\":{\"n\":7,\"_meta\":{"
                                 "\"io.modelcontextprotocol/protocolVersion\":\"2031-01-01\"}}"),
        NOTE("com.example/seen", ",\"params\":{\"n\":7,\"_meta\":{"
                                 "\"io.modelcontextprotocol/protocolVersion\":1}}"),
        NOTE("com.example/out", ""),
        NOTE("com.example/unknown", ""),
    };
    for (size_t i = 0; i < sizeof dropped / sizeof dropped[0]; i++) {
        ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, dropped[i]));
        EXPECT_EQ((size_t)0, c.count);
        EXPECT_EQ((size_t)1, c.done);
    }
    EXPECT_EQ(2, h.runs);
    /* Over HTTP the headers must be there and agree with the body. */
    static const struct {
        const char *version, *method;
        const char *error; /* NULL: the handler runs */
    } posts[] = {
        {"2026-07-28", "com.example/seen", NULL},
        {"2026-07-28", "tools/list", "-32020"},
        {"2026-07-28", NULL, "-32020"},
        {NULL, "com.example/seen", "-32020"},
        {"2025-11-25", "com.example/seen", "-32020"},
    };
    static const char seen[] = NOTE("com.example/seen", ",\"params\":{\"n\":7," META "}");
    static const char bare[] = NOTE("com.example/seen", ",\"params\":{\"n\":7}");
    for (size_t i = 0; i < sizeof posts / sizeof posts[0]; i++) {
        kamak_header hv[2];
        kamak_inbound in = KAMAK_INBOUND_INIT;
        in.http = true;
        in.headers = hv;
        if (posts[i].version != NULL) {
            hv[in.header_count].name = KAMAK_STR("MCP-Protocol-Version");
            hv[in.header_count++].value = kamak_str_from_cstr(posts[i].version);
        }
        if (posts[i].method != NULL) {
            hv[in.header_count].name = KAMAK_STR("Mcp-Method");
            hv[in.header_count++].value = kamak_str_from_cstr(posts[i].method);
        }
        for (int with_meta = 0; with_meta < 2; with_meta++) {
            cap_reset(&c);
            in.message = kamak_str_from_cstr(with_meta ? seen : bare);
            kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &c};
            int before = h.runs;
            ASSERT_EQ(KAMAK_OK, kamak_server_dispatch(srv, &in, &sink));
            EXPECT_EQ((size_t)1, c.done);
            EXPECT_EQ(posts[i].error == NULL ? 1 : 0, h.runs - before);
            if (posts[i].error != NULL) {
                EXPECT_TRUE(has(&c, "\"code\":-3202"));
                EXPECT_TRUE((c.flags[0] & KAMAK_SINK_REJECTED) != 0);
            }
        }
    }
    h.runs = 2;
    /* With an id it is a request, which this method is not. */
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, REQ("com.example/seen", META, ",\"n\":7")));
    EXPECT_TRUE(has(&c, "\"code\":-32601"));
    cap_reset(&c);
    kamak_session *s = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_session_create(srv, &s));
    ASSERT_EQ(KAMAK_OK, dispatch_on(srv, NULL, s, &c, INITIALIZE));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_OK,
              dispatch_on(srv, NULL, s, &c, NOTE("com.example/seen", ",\"params\":{\"n\":7}")));
    EXPECT_EQ(2, h.runs);
    kamak_session_destroy(s);

    /* Deferred: the exchange stays open until the call completes. */
    h.defer = true;
    kamak_conn *conn = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_conn_create(srv, &conn));
    cap_reset(&c);
    ASSERT_EQ(KAMAK_PENDING,
              dispatch_on(srv, conn, NULL, &c, NOTE("com.example/seen", ",\"params\":{\"n\":7}")));
    EXPECT_EQ((size_t)0, c.done);
    EXPECT_EQ((size_t)1, kamak_conn_inflight(conn));
    /* A cancellation names a request id, which this call does not have. */
    capture n = {0};
    ASSERT_EQ(KAMAK_OK,
              dispatch_on(srv, conn, NULL, &n,
                          NOTE("notifications/cancelled", ",\"params\":{\"requestId\":1}")));
    EXPECT_FALSE(kamak_call_is_cancelled(h.call));
    kamak_conn_destroy(conn); /* this ends it */
    EXPECT_TRUE(kamak_call_is_cancelled(h.call));
    kamak_call_complete(h.call, KAMAK_OK);
    EXPECT_EQ((size_t)0, c.count);
    EXPECT_EQ((size_t)1, c.done);
    kamak_server_destroy(srv);
}

UTEST(extension, a_deferred_notification_keeps_its_version)
{
    heard h = {0};
    h.defer = true;
    kamak_server *srv = new_server(NULL, NULL, false);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_note(srv, "com.example/seen", "", h_heard, &h));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    static const char *const bodies[] = {
        NOTE("com.example/seen", ",\"params\":{\"n\":7," META "}"),
        NOTE("com.example/seen", ",\"params\":{\"n\":7}"),
    };
    for (size_t i = 0; i < 2; i++) {
        /* The transport's buffer goes when the dispatch returns. */
        static const char text[] = "2026-07-28";
        char *version = malloc(sizeof text - 1);
        ASSERT_TRUE(version != NULL);
        memcpy(version, text, sizeof text - 1);
        kamak_header hv[2] = {
            {KAMAK_STR("MCP-Protocol-Version"), {version, sizeof text - 1}},
            {KAMAK_STR("Mcp-Method"), KAMAK_STR("com.example/seen")},
        };
        kamak_inbound in = KAMAK_INBOUND_INIT;
        in.http = true;
        in.headers = hv;
        in.header_count = 2;
        in.message = kamak_str_from_cstr(bodies[i]);
        capture c = {0};
        kamak_sink sink = {(uint32_t)sizeof(kamak_sink), cap_send, cap_done, &c};
        ASSERT_EQ(KAMAK_PENDING, kamak_server_dispatch(srv, &in, &sink));
        memset(version, 'x', sizeof text - 1);
        free(version);
        EXPECT_TRUE(kamak_str_eq(kamak_call_protocol_version(h.call), KAMAK_STR("2026-07-28")));
        kamak_call_complete(h.call, KAMAK_OK);
        EXPECT_EQ((size_t)1, c.done);
        cap_reset(&c);
    }
    kamak_server_destroy(srv);
}

UTEST(extension, long_places_are_cut_in_messages)
{
    probe p = {0};
    kamak_server *srv = new_server(NULL, NULL, false);
    ASSERT_TRUE(srv != NULL);
    kamak_method_def d = KAMAK_METHOD_DEF_INIT;
    d.kind = KAMAK_METHOD_REQUEST;
    d.name = KAMAK_STR("com.example/typed");
    d.params_schema = KAMAK_STR("{\"additionalProperties\":{\"items\":{\"type\":\"string\"}}}");
    d.fn = h_search;
    d.user = &p;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_method(srv, &d));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    static const char head[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"com.example/typed\","
                               "\"params\":{" META ",\"";
    static const char tail[] = "\":[1,2,3]}}";
    enum { LONG = 5000 };
    char *msg = malloc(sizeof head + LONG + sizeof tail);
    ASSERT_TRUE(msg != NULL);
    memcpy(msg, head, sizeof head - 1);
    memset(msg + sizeof head - 1, 'n', LONG);
    memcpy(msg + sizeof head - 1 + LONG, tail, sizeof tail);
    capture c = {0};
    ASSERT_EQ(KAMAK_OK, dispatch(srv, &c, msg));
    EXPECT_TRUE(has(&c, "\"code\":-32602"));
    EXPECT_TRUE(has(&c, "nnn...: expected string, got integer"));
    EXPECT_LT(strlen(c.msgs[0]), (size_t)2000);
    EXPECT_EQ(0, p.runs);
    cap_reset(&c);
    free(msg);
    kamak_server_destroy(srv);
}

static kamak_status h_task(kamak_call *call, void *user)
{
    probe *p = user;
    p->st[0] = kamak_call_create_task(call);
    p->st[1] = kamak_call_notify(call, KAMAK_STR("com.example/idle"), KAMAK_STR(""));
    return kamak_call_add_text(call, KAMAK_STR("x"));
}

UTEST(extension, tasks_send_no_custom_notifications)
{
    probe p = {0};
    kamak_server *srv = new_server(NULL, NULL, true);
    ASSERT_TRUE(srv != NULL);
    kamak_tool_def d = KAMAK_TOOL_DEF_INIT;
    d.name = KAMAK_STR("tool");
    d.fn = h_task;
    d.user = &p;
    d.task_support = KAMAK_TASK_OPTIONAL;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &d));
    ASSERT_EQ(KAMAK_OK, add_note(srv, "com.example/idle", "", NULL, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    capture c = {0};
    ASSERT_EQ(
        KAMAK_OK,
        dispatch(srv, &c,
                 CALL_TOOL(META_CAPS("{\"extensions\":{\"io.modelcontextprotocol/tasks\":{}}}"))));
    EXPECT_EQ(KAMAK_OK, p.st[0]);
    EXPECT_EQ(KAMAK_OK, p.st[1]);
    EXPECT_EQ((size_t)1, c.count); /* the CreateTaskResult */
    cap_reset(&c);
    kamak_server_destroy(srv);
}

/* ---- Memory ---------------------------------------------------------------------- */

typedef struct byte_alloc {
    kamak_allocator base;
    size_t live;
} byte_alloc;

typedef union header {
    size_t size;
#if defined(_MSC_VER) && !defined(__clang__)
    double align; /* MSVC's C mode has no max_align_t */
#else
    max_align_t align;
#endif
} header;

static void *ba_alloc(void *ctx, size_t size)
{
    header *h = malloc(sizeof *h + size);
    if (h == NULL) {
        return NULL;
    }
    h->size = size;
    ((byte_alloc *)ctx)->live += size;
    return h + 1;
}

static void *ba_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size)
{
    byte_alloc *a = ctx;
    header *h = realloc((header *)ptr - 1, sizeof *h + new_size);
    if (h == NULL) {
        return NULL;
    }
    h->size = new_size;
    a->live = a->live - old_size + new_size;
    return h + 1;
}

static void ba_free(void *ctx, void *ptr)
{
    header *h = (header *)ptr - 1;
    ((byte_alloc *)ctx)->live -= h->size;
    free(h);
}

static kamak_status drop_send(void *ctx, kamak_str message, unsigned flags)
{
    (void)message;
    (void)flags;
    ++*(size_t *)ctx;
    return KAMAK_OK;
}

UTEST(extension, a_long_stream_does_not_grow_the_call)
{
    byte_alloc a = {{ba_alloc, ba_realloc, ba_free, &a}, 0};
    probe p = {0};
    p.m = R_PEND;
    kamak_server *srv = search_server(&a.base, NULL, &p, false);
    ASSERT_TRUE(srv != NULL);
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = KAMAK_STR("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" SEARCH
                           "\",\"params\":{\"query\":\"x\",\"_meta\":{\"progressToken\":9,"
                           "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
                           "\"io.modelcontextprotocol/clientCapabilities\":{}}}}");
    size_t sent = 0;
    kamak_sink sink = {(uint32_t)sizeof(kamak_sink), drop_send, NULL, &sent};
    ASSERT_EQ(KAMAK_PENDING, kamak_server_dispatch(srv, &in, &sink));
    size_t before = a.live;
    for (int i = 1; i <= 2000; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_call_progress(p.call, i, 2000, KAMAK_STR("still searching")));
        ASSERT_EQ(KAMAK_OK,
                  kamak_call_notify(p.call, KAMAK_STR("com.example/hit"), KAMAK_STR("{\"n\":1}")));
    }
    EXPECT_EQ((size_t)4000, sent);
    /* Logging text does not either; a value the handler builds is the handler's affair. */
    for (int i = 0; i < 2000; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_call_log_text(p.call, KAMAK_LOG_ERROR, KAMAK_STR("l"),
                                                KAMAK_STR("still searching")));
    }
    EXPECT_EQ(before, a.live);
    kamak_call_complete(p.call, KAMAK_OK);
    kamak_server_destroy(srv);
    EXPECT_EQ((size_t)0, a.live);
}

static kamak_status oom_setup(kamak_server *srv, void *user)
{
    (void)user;
    kamak_method_def m = KAMAK_METHOD_DEF_INIT;
    m.kind = KAMAK_METHOD_REQUEST;
    m.name = KAMAK_STR(SEARCH);
    m.extension = KAMAK_STR(SEARCH);
    m.params_schema = KAMAK_STR("{\"required\":[\"query\"]}");
    m.result_schema = KAMAK_STR("{\"required\":[\"hits\"]}");
    m.fn = h_search;
    m.user = user;
    return kamak_server_add_method(srv, &m);
}

UTEST(extension, out_of_memory_while_registering)
{
    static const kamak_str deps[] = {KAMAK_STR_INIT("com.example/audit")};
    bool completed = false;
    for (long k = 0; !completed && k < 1000; k++) {
        test_alloc ta;
        test_alloc_init(&ta, -1);
        warnings w = {0};
        kamak_server *srv = new_server(&ta.base, &w, false);
        ASSERT_TRUE(srv != NULL);
        ta.fail_at = ta.calls + k;
        char log[8] = "";
        pkg owner = {log, 'x', KAMAK_OK, KAMAK_OK, NULL};
        kamak_extension_def d = KAMAK_EXTENSION_DEF_INIT;
        d.id = KAMAK_STR(SEARCH);
        d.settings = KAMAK_STR("{\"a\":[1,2]}");
        d.depends_on = deps;
        d.depends_on_count = 1;
        d.setup = oom_setup;
        d.destroy = pkg_destroy;
        d.user = &owner;
        kamak_status st = kamak_server_add_extension(srv, &d);
        kamak_status audit = add_ext(srv, "com.example/audit");
        kamak_status start = kamak_server_start(srv);
        completed = ta.failures == 0;
        EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
        EXPECT_TRUE(audit == KAMAK_OK || audit == KAMAK_ERR_NO_MEMORY);
        if (completed) {
            EXPECT_EQ(KAMAK_OK, start);
        } else {
            /* Never running with part of what was asked for and no error reported. */
            EXPECT_TRUE(st != KAMAK_OK || audit != KAMAK_OK || start != KAMAK_OK);
        }
        kamak_server_destroy(srv);
        EXPECT_STREQ(st == KAMAK_OK ? "x" : "", log);
        EXPECT_EQ(0, ta.live);
    }
    EXPECT_TRUE(completed);
}

UTEST(extension, out_of_memory_while_serving)
{
    test_alloc ta;
    test_alloc_init(&ta, -1);
    probe p = {0};
    heard h = {0};
    kamak_server *srv = new_server(&ta.base, NULL, false);
    ASSERT_TRUE(srv != NULL);
    ASSERT_EQ(KAMAK_OK, add_ext(srv, SEARCH));
    ASSERT_EQ(KAMAK_OK, oom_setup(srv, &p));
    ASSERT_EQ(KAMAK_OK, add_note(srv, "com.example/seen", "{\"required\":[\"n\"]}", h_heard, &h));
    ASSERT_EQ(KAMAK_OK, add_note(srv, "com.example/hit", "{\"type\":\"object\"}", NULL, NULL));
    ASSERT_EQ(KAMAK_OK, add_note(srv, "com.example/idle", "", NULL, NULL));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    long baseline = ta.live;
    static const char *const messages[] = {
        REQ(SEARCH, META, Q),
        REQ(SEARCH, META, ""),
        NOTE("com.example/seen", ",\"params\":{\"n\":7," META_EXT "}"),
    };
    static const mode modes[] = {R_OBJECT, R_WRONG, R_NOTIFY};
    for (size_t i = 0; i < 9; i++) {
        bool completed = false;
        p.m = modes[i / 3];
        for (long k = 0; !completed && k < 2000; k++) {
            capture c = {0};
            long failures = ta.failures;
            ta.fail_at = ta.calls + k;
            int runs = h.runs;
            kamak_status st = dispatch_on(srv, NULL, NULL, &c, messages[i % 3]);
            completed = ta.failures == failures;
            ta.fail_at = -1;
            EXPECT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
            EXPECT_EQ(st == KAMAK_OK ? (size_t)1 : (size_t)0, c.done);
            if (i % 3 == 2 && c.count != 0) {
                /* Only a message that could not even be parsed is answered, without an id. */
                EXPECT_EQ((size_t)1, c.count);
                EXPECT_TRUE(has(&c, "\"code\":-32603"));
                EXPECT_FALSE(has(&c, "\"id\""));
                EXPECT_TRUE(h.runs == runs);
            }
            cap_reset(&c);
            EXPECT_EQ(baseline, ta.live);
        }
        EXPECT_TRUE(completed);
    }
    kamak_server_destroy(srv);
    EXPECT_EQ(0, ta.live);
}

/* ---- With libkamak's client --------------------------------------------------------- */

static void on_client_note(kamak_client *client, kamak_client_request *request, kamak_str method,
                           const kamak_json *params, void *user)
{
    (void)client;
    (void)request;
    int64_t n = 0;
    if (kamak_str_eq(method, KAMAK_STR("com.example/hit")) &&
        kamak_json_get_int64(kamak_json_obj_get(params, KAMAK_STR("n")), &n) == KAMAK_OK) {
        *(int64_t *)user += n;
    }
}

UTEST(extension, round_trip_with_the_client)
{
    for (int http = 0; http < 2; http++) {
        probe p = {0};
        p.m = R_NOTIFY;
        kamak_server *srv = search_server(NULL, NULL, &p, true);
        ASSERT_TRUE(srv != NULL);
        kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
        ASSERT_EQ(KAMAK_OK, kamak_memory_transport_create(srv, MEMORY_OPTIONS(http == 1), &tr));
        int64_t noted = 0;
        kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
        o.info.name = KAMAK_STR("c");
        o.info.version = KAMAK_STR("1");
        o.extra_capabilities = KAMAK_STR("{\"extensions\":{\"" SEARCH "\":{}}}");
        o.on_notification = on_client_note;
        o.user = &noted;
        kamak_client *client = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &client));
        kamak_client_request *rq = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_request_start(client, KAMAK_STR(SEARCH),
                                                       KAMAK_STR("{\"query\":\"x\"}"), NULL, &rq));
        EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
        EXPECT_EQ((int64_t)1, noted);
        kamak_client_request_free(rq);
        kamak_client_destroy(client);
        kamak_server_destroy(srv);
    }
}
