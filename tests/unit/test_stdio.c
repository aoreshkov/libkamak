/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "kamak/stdio.h"
#include "test_alloc.h"
#include "utest.h"

typedef struct io_script {
    const char *in;
    size_t in_len;
    size_t pos;
    size_t chunk; /* bytes returned per read */
    char out[8192];
    size_t out_len;
    bool fail_read;
    bool fail_write;
} io_script;

static kamak_status s_read(void *user, void *buf, size_t cap, size_t *got)
{
    io_script *s = user;
    if (s->fail_read && s->pos == s->in_len) {
        return KAMAK_ERR_IO;
    }
    size_t n = s->in_len - s->pos;
    if (n > s->chunk) {
        n = s->chunk;
    }
    if (n > cap) {
        n = cap;
    }
    memcpy(buf, s->in + s->pos, n);
    s->pos += n;
    *got = n;
    return KAMAK_OK;
}

static kamak_status s_write(void *user, const void *buf, size_t len)
{
    io_script *s = user;
    if (s->fail_write || s->out_len + len >= sizeof s->out) {
        return KAMAK_ERR_IO;
    }
    memcpy(s->out + s->out_len, buf, len);
    s->out_len += len;
    s->out[s->out_len] = '\0';
    return KAMAK_OK;
}

static size_t count_lines(const char *s)
{
    size_t n = 0;
    for (; *s != '\0'; s++) {
        n += *s == '\n';
    }
    return n;
}

static kamak_status run(io_script *s, size_t max_line)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK || kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return KAMAK_ERR_INTERNAL;
    }
    kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
    so.read_fn = s_read;
    so.write_fn = s_write;
    so.io_user = s;
    so.max_line_bytes = max_line;
    kamak_status st = kamak_stdio_serve(srv, &so);
    kamak_server_destroy(srv);
    return st;
}

#define DISCOVER(id)                                                                               \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"server/discover\",\"params\":{\"_meta\":{"   \
    "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                                  \
    "\"io.modelcontextprotocol/clientCapabilities\":{}}}}"

UTEST(stdio, framing_in_small_chunks)
{
    static const char in[] =
        DISCOVER(1) "\r\n"
                    "\n   \r\n" DISCOVER(
                        2) "\n"
                           "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/x\"}\n" DISCOVER(3);
    for (size_t chunk = 1; chunk <= 64; chunk *= 4) {
        io_script s = {0};
        s.in = in;
        s.in_len = sizeof in - 1;
        s.chunk = chunk;
        ASSERT_EQ(KAMAK_OK, run(&s, 0));
        ASSERT_EQ((size_t)3, count_lines(s.out)); /* final line without a newline counts */
        ASSERT_TRUE(strstr(s.out, "\"id\":1,") != NULL);
        ASSERT_TRUE(strstr(s.out, "\"id\":2,") != NULL);
        ASSERT_TRUE(strstr(s.out, "\"id\":3,") != NULL);
        ASSERT_TRUE(strstr(s.out, "\r") == NULL);
    }
}

UTEST(stdio, oversized_line_is_rejected_and_skipped)
{
    char in[1024];
    size_t n = 0;
    memset(in, 'x', 600);
    n = 600;
    in[n++] = '\n';
    static const char tail[] = DISCOVER(7) "\n";
    memcpy(in + n, tail, sizeof tail - 1);
    n += sizeof tail - 1;
    io_script s = {0};
    s.in = in;
    s.in_len = n;
    s.chunk = 100;
    ASSERT_EQ(KAMAK_OK, run(&s, 400));
    ASSERT_EQ((size_t)2, count_lines(s.out));
    ASSERT_TRUE(strncmp(s.out, "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,", 40) == 0);
    ASSERT_TRUE(strstr(s.out, "\"id\":7,") != NULL);
}

UTEST(stdio, oversized_line_in_one_read_is_rejected)
{
    /* The whole line and the next arrive in one read: the limit still applies. */
    static const char in[] = DISCOVER(5) "\n" DISCOVER(6) "\n";
    io_script s = {0};
    s.in = in;
    s.in_len = sizeof in - 1;
    s.chunk = sizeof in;
    ASSERT_EQ(KAMAK_OK, run(&s, 100));
    ASSERT_EQ((size_t)2, count_lines(s.out));
    ASSERT_TRUE(strstr(s.out, "\"id\":5,") == NULL);
    ASSERT_TRUE(strstr(s.out, "\"id\":6,") == NULL);
    ASSERT_TRUE(strncmp(s.out, "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,", 40) == 0);
    /* A line exactly at the limit is served. */
    s = (io_script){0};
    s.in = in;
    s.in_len = sizeof in - 1;
    s.chunk = sizeof in;
    ASSERT_EQ(KAMAK_OK, run(&s, sizeof DISCOVER(5) - 1));
    ASSERT_TRUE(strstr(s.out, "\"id\":5,") != NULL);
}

UTEST(stdio, io_errors)
{
    io_script s = {0};
    s.in = DISCOVER(1) "\n";
    s.in_len = strlen(s.in);
    s.chunk = 4096;
    s.fail_read = true;
    ASSERT_EQ(KAMAK_ERR_IO, run(&s, 0));
    io_script w = {0};
    w.in = DISCOVER(1) "\n";
    w.in_len = strlen(w.in);
    w.chunk = 4096;
    w.fail_write = true;
    ASSERT_EQ(KAMAK_ERR_IO, run(&w, 0));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_stdio_serve(NULL, NULL));

    /* A struct from a newer libkamak is refused as such. */
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
    so.struct_size = (uint32_t)(sizeof so + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_stdio_serve(srv, &so));
    kamak_server_destroy(srv);
}

static kamak_status h_raw(kamak_call *call, void *user)
{
    (void)user;
    kamak_json_builder *b = kamak_call_builder(call);
    return kamak_call_add_content(
        call, kamak_json_mut_raw(b, KAMAK_STR("{\"type\":\"text\",\r\n\"text\":\"raw\"}"), NULL));
}

/* A raw value's CR and LF are written as spaces, so the response stays one line. */
UTEST(stdio, raw_newlines_stay_on_one_line)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("raw");
    t.fn = h_raw;
    ASSERT_EQ(KAMAK_OK, kamak_server_add_tool(srv, &t));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));

    static const char in[] =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"raw\","
        "\"arguments\":{},\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","
        "\"io.modelcontextprotocol/clientCapabilities\":{}}}}\n";
    io_script s = {0};
    s.in = in;
    s.in_len = sizeof in - 1;
    s.chunk = sizeof in;
    kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
    so.read_fn = s_read;
    so.write_fn = s_write;
    so.io_user = &s;
    ASSERT_EQ(KAMAK_OK, kamak_stdio_serve(srv, &so));
    kamak_server_destroy(srv);

    EXPECT_EQ((size_t)1, count_lines(s.out));
    EXPECT_EQ('\n', s.out[s.out_len - 1]);
    EXPECT_TRUE(strchr(s.out, '\r') == NULL);
    EXPECT_TRUE(strstr(s.out, "{\"type\":\"text\",  \"text\":\"raw\"}") != NULL);
}

UTEST(stdio, a_server_that_is_not_started_is_an_error)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    static const char in[] = DISCOVER(1) "\n" DISCOVER(2) "\n";
    io_script s = {.in = in, .in_len = sizeof in - 1, .chunk = 4096};
    kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
    so.read_fn = s_read;
    so.write_fn = s_write;
    so.io_user = &s;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_stdio_serve(srv, &so));
    s = (io_script){.in = "", .in_len = 0, .chunk = 4096};
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_stdio_serve(srv, &so)); /* without a message too */
    kamak_server_destroy(srv);
}

static int g_random_left;

static kamak_status failing_random(void *user, void *buf, size_t len)
{
    (void)user;
    if (g_random_left-- <= 0) {
        return KAMAK_ERR_IO;
    }
    memset(buf, 7, len);
    return KAMAK_OK;
}

/* No random session id: the source's own status, not out of memory. */
UTEST(stdio, a_failing_random_source_is_reported)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    o.random_fn = failing_random;
    kamak_server *srv = NULL;
    g_random_left = 100;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    g_random_left = 0;
    io_script s = {.in = "", .in_len = 0, .chunk = 4096};
    kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
    so.read_fn = s_read;
    so.write_fn = s_write;
    so.io_user = &s;
    EXPECT_EQ(KAMAK_ERR_IO, kamak_stdio_serve(srv, &so));
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    EXPECT_EQ(KAMAK_ERR_IO, kamak_memory_transport_create(srv, false, &tr));
    kamak_server_destroy(srv);
}

/* Whichever allocation fails, every message gets a line. */
UTEST(stdio, out_of_memory_is_answered)
{
    static const char in[] = DISCOVER(1) "\n" DISCOVER(2) "\n";
    bool completed = false;
    for (long fail = 0; fail < 5000 && !completed; fail++) {
        test_alloc ta;
        test_alloc_init(&ta, -1);
        kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
        o.allocator = &ta.base;
        o.info.name = KAMAK_STR("stdio-test");
        o.info.version = KAMAK_STR("1");
        kamak_server *srv = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
        ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
        ta.fail_at = ta.calls + fail;
        io_script s = {.in = in, .in_len = sizeof in - 1, .chunk = 4096};
        kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
        so.read_fn = s_read;
        so.write_fn = s_write;
        so.io_user = &s;
        kamak_status st = kamak_stdio_serve(srv, &so);
        if (st == KAMAK_OK) {
            ASSERT_EQ((size_t)2, count_lines(s.out));
        } else {
            ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st); /* before the first message */
            ASSERT_EQ((size_t)0, s.out_len);
        }
        completed = ta.failures == 0;
        kamak_server_destroy(srv);
        ASSERT_EQ(0, ta.live);
    }
    ASSERT_TRUE(completed);
}
