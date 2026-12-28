/* SPDX-License-Identifier: Apache-2.0 */
/* stdio client transport: launches tests/stdio_peer.c and talks to it. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <pthread.h>
#  include <sys/socket.h>
#  include <sys/wait.h>
#  include <time.h>
#  include <unistd.h>
#endif

#include "ext_loop.h"
#include "kamak/client.h"
#include "kamak/server.h"
#include "kamak/stdio.h"
#include "sys.h"
#include "utest.h"

static kamak_status accept_all(kamak_client_input *in, void *user)
{
    (void)user;
    return kamak_client_input_respond(in, KAMAK_STR("{\"action\":\"accept\",\"content\":{}}"));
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

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    (void)nanosleep(&ts, NULL);
#endif
}

static kamak_client *client_for(kamak_client_transport *tr)
{
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    o.on_elicit = accept_all;
    o.request_timeout_ms = 10000;
    kamak_client *c = NULL;
    return kamak_client_create(&o, tr, &c) == KAMAK_OK ? c : NULL;
}

static kamak_client *launch(const char *const *argv)
{
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.shutdown_timeout_ms = 500;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak_stdio_client_transport_create(&so, &tr) != KAMAK_OK) {
        return NULL;
    }
    return client_for(&tr);
}

/* The text of content item i of a tools/call result, or "" if absent. */
static kamak_str nth_text(const kamak_client_request *rq, size_t i)
{
    const kamak_json *content =
        kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("content"));
    kamak_str t = KAMAK_STR("");
    if (kamak_json_get_string(kamak_json_obj_get(kamak_json_arr_get(content, i), KAMAK_STR("text")),
                              &t) != KAMAK_OK) {
        t = KAMAK_STR("");
    }
    return t;
}

static bool first_text(const kamak_client_request *rq, const char *want)
{
    return kamak_str_eq(nth_text(rq, 0), kamak_str_from_cstr(want));
}

static size_t content_count(const kamak_client_request *rq)
{
    return kamak_json_size(
        kamak_json_obj_get(kamak_client_request_result(rq), KAMAK_STR("content")));
}

/* Calls a tool without arguments and waits; NULL if it failed. */
static kamak_client_request *call(kamak_client *c, const char *tool)
{
    kamak_client_request *rq = NULL;
    if (kamak_client_call_tool(c, kamak_str_from_cstr(tool), KAMAK_STR(""), NULL, &rq) !=
        KAMAK_OK) {
        return NULL;
    }
    if (kamak_client_wait(rq) != KAMAK_OK) {
        kamak_client_request_free(rq);
        return NULL;
    }
    return rq;
}

/* The last component of a path, either separator. */
static kamak_str last_component(const char *path)
{
    size_t n = strlen(path);
    while (n > 1 && (path[n - 1] == '/' || path[n - 1] == '\\')) {
        n--;
    }
    size_t start = n;
    while (start > 0 && path[start - 1] != '/' && path[start - 1] != '\\') {
        start--;
    }
    return (kamak_str){path + start, n - start};
}

UTEST(stdio_client, newer_options_are_unsupported)
{
    static const char *const argv[] = {"server", NULL};
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.struct_size = (uint32_t)(sizeof so + 8);
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_stdio_client_transport_create(&so, &tr));
    /* An output transport not set to KAMAK_CLIENT_TRANSPORT_INIT is refused before any launch. */
    so.struct_size = (uint32_t)sizeof so;
    tr.struct_size = 0;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_stdio_client_transport_create(&so, &tr));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_stdio_client_transport_create(&so, NULL));
}

UTEST(stdio_client, calls_rounds_progress_and_cancel)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);

    /* Several requests in flight, answered out of order by id. */
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_progress;
    g_progress = 0;
    kamak_client_request *a = NULL;
    kamak_client_request *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"),
                                               KAMAK_STR("{\"text\":\"one\"}"), &o, &a));
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"),
                                               KAMAK_STR("{\"text\":\"two\"}"), &o, &b));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(b));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(a));
    EXPECT_TRUE(first_text(a, "one"));
    EXPECT_TRUE(first_text(b, "two"));
    EXPECT_EQ(2, g_progress);
    kamak_client_request_free(a);
    kamak_client_request_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("confirm"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "confirmed"));
    kamak_client_request_free(rq);

    /* notifications/cancelled reaches the server. */
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("park"), KAMAK_STR(""), NULL, &rq));
    kamak_client_request_cancel(rq);
    kamak_client_request_free(rq);
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("finish"), KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "cancelled"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

/* Echoes a text larger than any pipe buffer, so writes and reads take several rounds. */
static void echo_big(int *utest_result, kamak_client *c)
{
    enum { BIG = 300000 };
    static char args[BIG + 16];
    static const char head[] = "{\"text\":\"";
    size_t k = sizeof head - 1;
    memcpy(args, head, sizeof head);
    memset(args + k, 'x', BIG);
    k += BIG;
    args[k++] = '"';
    args[k++] = '}';
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK,
              kamak_client_call_tool(c, KAMAK_STR("echo"), (kamak_str){args, k}, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_str t = nth_text(rq, 0);
    EXPECT_EQ((size_t)BIG, t.len);
    EXPECT_TRUE(t.len == BIG && t.ptr[0] == 'x' && t.ptr[BIG - 1] == 'x');
    kamak_client_request_free(rq);
}

UTEST(stdio_client, large_messages_both_ways)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    echo_big(utest_result, c);
    kamak_client_destroy(c);
}

#if !defined(_WIN32)
/* The server's own streams may be non-blocking: it waits for input, and for a full pipe to drain.
 */
UTEST(stdio_client, a_server_with_non_blocking_streams)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, "non-blocking", NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    echo_big(utest_result, c);
    sleep_ms(50); /* the server's stdin is empty meanwhile */
    kamak_client_request *rq = NULL;
    static char args[300000];
    int n = snprintf(args, sizeof args, "{\"text\":\"%0*d\"}", 250000, 0);
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"), (kamak_str){args, (size_t)n},
                                               NULL, &rq));
    /* Write the request, then leave the answer in the pipe for a while. */
    for (int i = 0; i < 20 && !kamak_client_request_done(rq); i++) {
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 1));
        sleep_ms(5);
    }
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_EQ((size_t)250000, nth_text(rq, 0).len);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}
#endif

static void poll_once(void *arg)
{
    kamak_status st = kamak_client_poll(arg, 100);
    (void)st;
}

/* The client moves to another thread, and the one that polled it last has ended. */
UTEST(stdio_client, a_client_outlives_the_thread_that_polled_it)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    for (int i = 0; i < 3; i++) {
        kamak_client_request *rq = call(c, "echo");
        kamak_client_request_free(rq);
        kamak__thread th;
        ASSERT_EQ(KAMAK_OK, kamak__thread_create(&th, poll_once, c));
        kamak__thread_join(&th);
        sleep_ms(20);
        echo_big(utest_result, c);
    }
    kamak_client_destroy(c);
}

UTEST(stdio_client, an_external_loop_drives_the_client)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    ext_loop_stats s = {0};
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_discover(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, ext_loop_until_done(c, rq, &s, 10000));
    kamak_client_request_free(rq);
    EXPECT_TRUE(s.max_fds >= 1);
    EXPECT_TRUE(s.woken >= 1);

    /* A message larger than the pipe buffer: the write side is watched too. */
    enum { BIG = 300000 };
    static char args[BIG + 16];
    static const char head[] = "{\"text\":\"";
    size_t k = sizeof head - 1;
    memcpy(args, head, sizeof head);
    memset(args + k, 'y', BIG);
    k += BIG;
    args[k++] = '"';
    args[k++] = '}';
    ASSERT_EQ(KAMAK_OK,
              kamak_client_call_tool(c, KAMAK_STR("echo"), (kamak_str){args, k}, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, ext_loop_until_done(c, rq, &s, 10000));
    EXPECT_EQ((size_t)BIG, nth_text(rq, 0).len);
    kamak_client_request_free(rq);
    EXPECT_EQ((size_t)2, s.max_fds);
#if defined(_WIN32)
    EXPECT_TRUE(s.saw_handles);
#endif

    kamak_client_destroy(c);

    /* The server's exit wakes the loop, and the poll reports it. */
    static const char *const quits[] = {KAMAK_TEST_STDIO_PEER, "exit-after-line", NULL};
    c = launch(quits);
    ASSERT_TRUE(c != NULL);
    ext_loop_stats q = {0};
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_IO, ext_loop_until_done(c, rq, &q, 10000));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_request_status(rq));
    EXPECT_TRUE(q.woken >= 1);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

/* Progress values seen, in order; a nested wait may run from the callback. */
static struct {
    double last;
    int count;
    int out_of_order;
    int nest_at;
    kamak_client_request *nested;
    kamak_status nested_status;
} g_burst;

static void on_burst(kamak_client_request *rq, double progress, double total, kamak_str message,
                     void *user)
{
    (void)rq;
    (void)total;
    (void)message;
    (void)user;
    if (!(progress > g_burst.last)) {
        g_burst.out_of_order++;
    }
    g_burst.last = progress;
    g_burst.count++;
    if (g_burst.nested != NULL && g_burst.count == g_burst.nest_at) {
        /* Polls again from inside a delivered line: the rest must follow in order, once. */
        kamak_client_request *n = g_burst.nested;
        g_burst.nested = NULL;
        g_burst.nested_status = kamak_client_wait(n);
    }
}

UTEST(stdio_client, many_lines_per_read_arrive_once_in_order)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_burst;
    memset(&g_burst, 0, sizeof g_burst);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("burst"),
                                               KAMAK_STR("{\"count\":20000}"), &o, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "done"));
    EXPECT_EQ(20000, g_burst.count);
    EXPECT_EQ(0, g_burst.out_of_order);
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

UTEST(stdio_client, a_nested_poll_keeps_line_order)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    kamak_client_request_options o = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    o.on_progress = on_burst;
    memset(&g_burst, 0, sizeof g_burst);
    kamak_client_request *a = NULL;
    kamak_client_request *b = NULL;
    ASSERT_EQ(KAMAK_OK,
              kamak_client_call_tool(c, KAMAK_STR("burst"), KAMAK_STR("{\"count\":5000}"), &o, &a));
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"), KAMAK_STR("{\"text\":\"b\"}"),
                                               NULL, &b));
    /* The server answers b after a's burst, so waiting for b from a's 100th
     * progress line delivers the other 4900 inside the callback. */
    g_burst.nest_at = 100;
    g_burst.nested = b;
    g_burst.nested_status = KAMAK_ERR_INTERNAL;
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(a));
    EXPECT_EQ(KAMAK_OK, g_burst.nested_status);
    EXPECT_TRUE(first_text(a, "done"));
    EXPECT_TRUE(first_text(b, "b"));
    EXPECT_EQ(5000, g_burst.count);
    EXPECT_EQ(0, g_burst.out_of_order);
    kamak_client_request_free(a);
    kamak_client_request_free(b);
    kamak_client_destroy(c);
}

UTEST(stdio_client, a_flood_of_empty_lines_is_skipped)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, "blank-lines", NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(c, KAMAK_STR("echo"),
                                               KAMAK_STR("{\"text\":\"after\"}"), NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    EXPECT_TRUE(first_text(rq, "after"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

UTEST(stdio_client, arguments_reach_the_server_unchanged)
{
    /* Each needs quoting or escaping on Windows. */
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER,
                                       "serve",
                                       "plain",
                                       "two words",
                                       "",
                                       "quote\"inside",
                                       "trailing\\",
                                       "slashes\\\\\"quote",
                                       "back\\slash",
                                       "tab\there",
                                       "\"",
                                       NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = call(c, "args");
    ASSERT_TRUE(rq != NULL);
    size_t want = sizeof argv / sizeof argv[0] - 3; /* without the program, "serve" and NULL */
    EXPECT_EQ(want, content_count(rq));
    for (size_t i = 0; i < want; i++) {
        kamak_str got = nth_text(rq, i);
        EXPECT_TRUE(kamak_str_eq(got, kamak_str_from_cstr(argv[i + 2])));
        if (!kamak_str_eq(got, kamak_str_from_cstr(argv[i + 2]))) {
            printf("argument %zu: got [%.*s], want [%s]\n", i, (int)got.len, got.ptr, argv[i + 2]);
        }
    }
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

/* Launches the peer and checks that the "env" tool sees the variable of envp. */
static void expect_environment(int *utest_result, const kamak_stdio_client_options *so)
{
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_stdio_client_transport_create(so, &tr));
    kamak_client *c = client_for(&tr);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = call(c, "env");
    ASSERT_TRUE(rq != NULL);
    EXPECT_TRUE(first_text(rq, "from the test"));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

UTEST(stdio_client, working_directory_and_environment)
{
    /* The peer's own directory as the working directory. */
    static const char peer[] = KAMAK_TEST_STDIO_PEER;
    char dir[sizeof peer];
    memcpy(dir, peer, sizeof peer);
    char *sep = strrchr(dir, '/');
    char *bsep = strrchr(dir, '\\');
    if (bsep != NULL && (sep == NULL || bsep > sep)) {
        sep = bsep;
    }
    ASSERT_TRUE(sep != NULL);
    *sep = '\0';

    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, NULL};
#if defined(_WIN32)
    /*
     * Windows programs expect SystemRoot, and the peer finds the DLLs it
     * links (MinGW's runtime, libcurl) through its own PATH.
     */
    static char sysroot[512];
    static char path[32768];
    const char *sr = getenv("SystemRoot"); // NOLINT(concurrency-mt-unsafe)
    const char *pa = getenv("PATH");       // NOLINT(concurrency-mt-unsafe)
    (void)snprintf(sysroot, sizeof sysroot, "SystemRoot=%s", sr != NULL ? sr : "C:\\Windows");
    (void)snprintf(path, sizeof path, "PATH=%s", pa != NULL ? pa : "");
    const char *envp[] = {"KAMAK_TEST_VAR=from the test", sysroot, path, NULL};
#else
    const char *envp[] = {"KAMAK_TEST_VAR=from the test", NULL};
#endif
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.envp = envp;
    so.shutdown_timeout_ms = 500;
    expect_environment(utest_result, &so);

    so.cwd = dir;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_status st = kamak_stdio_client_transport_create(&so, &tr);
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__GLIBC__)
    if (st == KAMAK_ERR_UNSUPPORTED) {
        UTEST_SKIP("no posix_spawn_file_actions_addchdir_np in this C library");
    }
#endif
    ASSERT_EQ(KAMAK_OK, st);
    kamak_client *c = client_for(&tr);
    ASSERT_TRUE(c != NULL);

    kamak_client_request *rq = call(c, "cwd");
    ASSERT_TRUE(rq != NULL);
    kamak_str got = nth_text(rq, 0);
    char cwd[4096];
    ASSERT_LT(got.len, sizeof cwd);
    memcpy(cwd, got.ptr, got.len);
    cwd[got.len] = '\0';
    /* Compare the last component: symbolic links and drive spellings may differ. */
    EXPECT_TRUE(kamak_str_eq(last_component(cwd), last_component(dir)));
    kamak_client_request_free(rq);

    kamak_client_destroy(c);

    /* A program path relative to the working directory. */
    char program[sizeof peer + 2];
    (void)snprintf(program, sizeof program, "./%s", sep + 1);
    const char *const relative[] = {program, NULL};
    so.argv = relative;
    expect_environment(utest_result, &so);
}

UTEST(stdio_client, server_exit_fails_requests)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, "exit-after-line", NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    /* Later requests fail at once. */
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

UTEST(stdio_client, stubborn_server_is_terminated)
{
    /* Ignores EOF on stdin (and SIGTERM): destroy escalates to SIGKILL or TerminateJobObject. */
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, "stubborn", NULL};
    kamak_client *c = launch(argv);
    ASSERT_TRUE(c != NULL);
    kamak_client_destroy(c);
#if !defined(_WIN32)
    /* It is gone, and was waited for: this process has no child left. */
    errno = 0;
    EXPECT_EQ(-1, waitpid(-1, NULL, WNOHANG));
    EXPECT_EQ(ECHILD, errno);
#endif
}

/* A server that still writes when its input has ended is read, so that it can exit. */
UTEST(stdio_client, a_server_with_output_left_exits_by_itself)
{
    static const char *const argv[] = {KAMAK_TEST_STDIO_PEER, "last-words", NULL};
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.shutdown_timeout_ms = 20000;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_stdio_client_transport_create(&so, &tr));
    kamak_client *c = client_for(&tr);
    ASSERT_TRUE(c != NULL);
    uint64_t t0 = kamak__os_mono_ms();
    kamak_client_destroy(c);
    EXPECT_LT(kamak__os_mono_ms() - t0, (uint64_t)15000);
}

/* Creating the transport fails with want, or a request on it fails with KAMAK_ERR_IO. */
static void expect_launch_failure(int *utest_result, const char *const *argv, kamak_status want)
{
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_status st = kamak_stdio_client_transport_create(&so, &tr);
    if (st == KAMAK_OK) {
        /* posix_spawn may report a missing program only through the child's exit. */
        kamak_client *c = client_for(&tr);
        ASSERT_TRUE(c != NULL);
        kamak_client_request *rq = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
        EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
        kamak_client_request_free(rq);
        kamak_client_destroy(c);
    } else {
        EXPECT_EQ(want, st);
    }
}

UTEST(stdio_client, launch_errors)
{
    static const char *const missing[] = {"/nonexistent/mcp-server", NULL};
    expect_launch_failure(utest_result, missing, KAMAK_ERR_NOT_FOUND);
    static const char *const not_on_path[] = {"libkamak-no-such-server-7f3a", NULL};
    expect_launch_failure(utest_result, not_on_path, KAMAK_ERR_NOT_FOUND);

    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_stdio_client_options none = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_stdio_client_transport_create(&none, &tr));
    static const char *const empty[] = {NULL};
    none.argv = empty;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_stdio_client_transport_create(&none, &tr));
}

#if defined(_WIN32)
UTEST(stdio_client, windows_refuses_batch_files_and_descriptors)
{
    /* cmd.exe would reparse the arguments of a batch file. */
    static const char script[] = "kamak_stdio_client_test.cmd";
    FILE *f = fopen(script, "w");
    ASSERT_TRUE(f != NULL);
    (void)fputs("@echo off\r\n", f);
    (void)fclose(f);
    static const char *const argv[] = {".\\kamak_stdio_client_test.cmd", "a&b", NULL};
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_stdio_client_transport_create(&so, &tr));
    /* Windows ignores a dot or a space at the end: still the batch file. */
    static const char *const dot[] = {".\\kamak_stdio_client_test.cmd.", "a&b", NULL};
    so.argv = dot;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_stdio_client_transport_create(&so, &tr));
    static const char *const space[] = {".\\kamak_stdio_client_test.cmd ", "a&b", NULL};
    so.argv = space;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_stdio_client_transport_create(&so, &tr));
    (void)remove(script);

    kamak_stdio_client_options fds = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    fds.read_fd = 0;
    fds.write_fd = 1;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_stdio_client_transport_create(&fds, &tr));
}
#endif

/* A client that speaks 2025-11-25 only: it initializes without a probe. */
static kamak_client *legacy_client(kamak_client_transport *tr, uint32_t timeout_ms)
{
    const kamak_str versions[] = {KAMAK_STR("2025-11-25")};
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    o.versions = versions;
    o.version_count = 1;
    o.request_timeout_ms = timeout_ms;
    kamak_client *c = NULL;
    return kamak_client_create(&o, tr, &c) == KAMAK_OK ? c : NULL;
}

/* The peer in one of its scripted modes, which answer only a 2025-11-25 initialize. */
static kamak_client *launch_scripted(const char *mode, uint32_t timeout_ms)
{
    const char *const argv[] = {KAMAK_TEST_STDIO_PEER, mode, NULL};
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;
    so.shutdown_timeout_ms = 500;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    if (kamak_stdio_client_transport_create(&so, &tr) != KAMAK_OK) {
        return NULL;
    }
    return legacy_client(&tr, timeout_ms);
}

/* Sends a ping and polls until the session is up, so the ping is on the wire. */
static kamak_client_request *ping_when_ready(kamak_client *c)
{
    kamak_client_request *rq = NULL;
    if (kamak_client_ping(c, NULL, &rq) != KAMAK_OK) {
        return NULL;
    }
    for (int i = 0; i < 100 && kamak_client_server_capabilities(c) == NULL; i++) {
        if (kamak_client_poll(c, 50) != KAMAK_OK) {
            break;
        }
    }
    return rq;
}

UTEST(stdio_client, answers_written_before_the_server_stops_reading_arrive)
{
    kamak_client *c = launch_scripted("close-stdin", 10000);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *a = ping_when_ready(c);
    ASSERT_TRUE(a != NULL);
    sleep_ms(500); /* the peer has closed its stdin and answered, unread */
    /* This write fails, but the answer already written must still be read. */
    kamak_client_request *b = NULL;
    if (kamak_client_ping(c, NULL, &b) == KAMAK_OK) {
        EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(b));
        kamak_client_request_free(b);
    }
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(a));
    kamak_client_request_free(a);
    kamak_client_destroy(c);
}

UTEST(stdio_client, sends_to_a_server_that_stops_reading_are_capped)
{
    kamak_client *c = launch_scripted("deaf", 10000);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *first = ping_when_ready(c);
    ASSERT_TRUE(first != NULL);
    enum { BIG = 1 << 20, MAX = 64 };
    char *args = malloc(BIG + 16);
    ASSERT_TRUE(args != NULL);
    (void)snprintf(args, BIG + 16, "{\"text\":\"");
    memset(args + 9, 'x', BIG);
    memcpy(args + 9 + BIG, "\"}", 3);
    kamak_client_request *rq[MAX] = {0};
    int n = 0;
    bool refused = false;
    while (n < MAX && !refused) {
        kamak_status st =
            kamak_client_call_tool(c, KAMAK_STR("echo"), kamak_str_from_cstr(args), NULL, &rq[n]);
        EXPECT_EQ(KAMAK_OK, st);
        if (st != KAMAK_OK) {
            break;
        }
        refused = kamak_client_request_done(rq[n]) &&
                  kamak_client_request_status(rq[n]) == KAMAK_ERR_LIMIT_EXCEEDED;
        n++;
    }
    EXPECT_TRUE(refused);
    EXPECT_LE(n, 40); /* 32 MiB, plus what the pipe holds */
    for (int i = 0; i < n; i++) {
        kamak_client_request_free(rq[i]);
    }
    free(args);
    kamak_client_request_free(first);
    kamak_client_destroy(c);
}

UTEST(stdio_client, a_flooding_server_does_not_hold_off_timeouts)
{
    kamak_client *c = launch_scripted("flood", 300);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = ping_when_ready(c);
    ASSERT_TRUE(rq != NULL);
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    kamak_client_destroy(c);
}

#if !defined(_WIN32)
UTEST(stdio_client, descriptors_stay_the_callers_when_creation_fails)
{
    int p[2];
    ASSERT_EQ(0, pipe(p));
    int closed = dup(p[1]);
    ASSERT_GE(closed, 0);
    ASSERT_EQ(0, close(closed));
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.read_fd = p[0];
    so.write_fd = closed; /* not open: setting it up fails */
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    EXPECT_EQ(KAMAK_ERR_IO, kamak_stdio_client_transport_create(&so, &tr));
    EXPECT_NE(-1, fcntl(p[0], F_GETFD)); /* still open, and still ours to close */
    (void)close(p[0]);
    (void)close(p[1]);
}

typedef struct sock_server {
    int fd;
    kamak_server *srv;
    kamak_status st;
} sock_server;

static kamak_status sock_read(void *user, void *buf, size_t cap, size_t *got)
{
    ssize_t n = recv(((sock_server *)user)->fd, buf, cap, 0);
    if (n < 0) {
        return KAMAK_ERR_IO;
    }
    *got = (size_t)n;
    return KAMAK_OK;
}

static kamak_status sock_write(void *user, const void *buf, size_t len)
{
    const char *p = buf;
    while (len != 0) {
#  if defined(MSG_NOSIGNAL)
        ssize_t n = send(((sock_server *)user)->fd, p, len, MSG_NOSIGNAL);
#  else
        ssize_t n = send(((sock_server *)user)->fd, p, len, 0);
#  endif
        if (n <= 0) {
            return KAMAK_ERR_IO;
        }
        p += n;
        len -= (size_t)n;
    }
    return KAMAK_OK;
}

static void *serve_sock(void *arg)
{
    sock_server *s = arg;
    kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
    so.read_fn = sock_read;
    so.write_fn = sock_write;
    so.io_user = s;
    s->st = kamak_stdio_serve(s->srv, &so);
    return NULL;
}

UTEST(stdio_client, one_descriptor_for_both_directions)
{
    int sv[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("sock");
    o.info.version = KAMAK_STR("1");
    sock_server s = {sv[1], NULL, KAMAK_ERR_INTERNAL};
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &s.srv));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(s.srv));
    pthread_t th;
    ASSERT_EQ(0, pthread_create(&th, NULL, serve_sock, &s));

    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.read_fd = sv[0];
    so.write_fd = sv[0];
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_stdio_client_transport_create(&so, &tr));
    kamak_client *c = legacy_client(&tr, 10000);
    ASSERT_TRUE(c != NULL);
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_ping(c, NULL, &rq));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    /* The socket is shut down for writing, so the server sees the end of input, then closed once.
     */
    kamak_client_destroy(c);
    ASSERT_EQ(0, pthread_join(th, NULL));
    EXPECT_EQ(KAMAK_OK, s.st);
    kamak_server_destroy(s.srv);
    EXPECT_EQ(-1, fcntl(sv[0], F_GETFD));
    (void)close(sv[1]);
}

static bool put(int fd, const char *data, size_t len)
{
    while (len != 0) {
        ssize_t n = write(fd, data, len);
        if (n <= 0) {
            return false;
        }
        data += n;
        len -= (size_t)n;
    }
    return true;
}

/* Lines that end in CRLF are read; overlong ones are dropped, however they arrive. */
UTEST(stdio_client, line_endings_and_overlong_lines)
{
    int in[2];  /* server to client */
    int out[2]; /* client to server */
    ASSERT_EQ(0, pipe(in));
    ASSERT_EQ(0, pipe(out));
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.read_fd = in[0];
    so.write_fd = out[1];
    so.max_line_bytes = 200;
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_stdio_client_transport_create(&so, &tr));
    static const kamak_str modern[] = {KAMAK_STR_INIT("2026-07-28")};
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.versions = modern;
    o.version_count = 1;
    kamak_client *c = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &c));

    /* 0: as is; 1: after an overlong line in one read; 2: after one in two reads;
       3: as long as allowed, with the end of its CRLF in a second read. */
    static char junk[1000];
    memset(junk, 'x', sizeof junk);
    for (int i = 0; i < 4; i++) {
        kamak_client_request *rq = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
        char sent[2048];
        ssize_t n = read(out[0], sent, sizeof sent - 1);
        ASSERT_GT(n, 0);
        sent[n] = '\0';
        const char *id = strstr(sent, "\"id\":");
        ASSERT_TRUE(id != NULL);
        if (i == 1 || i == 2) {
            ASSERT_TRUE(put(in[1], junk, sizeof junk));
            if (i == 2) {
                EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
            }
            ASSERT_TRUE(put(in[1], "\n", 1));
        }
        char line[256];
        size_t len = 0;
        for (int pad = 0; len == 0 || (i == 3 && len < 202); pad = 202 - (int)len) {
            (void)snprintf(line, sizeof line,
                           "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"tools\":[]}%*s}\r\n",
                           strtol(id + 5, NULL, 10), pad, "");
            len = strlen(line);
        }
        if (i == 3) {
            ASSERT_TRUE(put(in[1], line, len - 1));
            EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
        }
        ASSERT_TRUE(put(in[1], i == 3 ? "\n" : line, i == 3 ? 1 : len));
        EXPECT_EQ(KAMAK_OK, kamak_client_poll(c, 0));
        EXPECT_EQ(KAMAK_OK, kamak_client_request_status(rq));
        kamak_client_request_free(rq);
    }

    /* The server closes its end: the request fails, and so does every later poll. */
    kamak_client_request *rq = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_client_list_tools(c, KAMAK_STR(""), NULL, &rq));
    (void)close(in[1]);
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_wait(rq));
    kamak_client_request_free(rq);
    EXPECT_EQ(KAMAK_ERR_IO, kamak_client_poll(c, 0));
    kamak_client_destroy(c);
    (void)close(out[0]);
}

typedef struct nested_wait {
    kamak_client *c;
    kamak_client_request *other;
    kamak_status status;
    int fds_timeout; /* what an event loop would be told inside the callback */
} nested_wait;

static void wait_for_other(kamak_client_request *rq, void *user)
{
    (void)rq;
    nested_wait *n = user;
    kamak_poll_fd fds[4];
    size_t count = 0;
    if (kamak_client_poll_fds(n->c, fds, 4, &count, &n->fds_timeout) != KAMAK_OK) {
        n->fds_timeout = -2;
    }
    n->status = kamak_client_wait(n->other);
}

/* The answer to B is read together with A's; A's callback waits for B, and nothing more comes. */
UTEST(stdio_client, a_nested_wait_finds_what_was_read_already)
{
    int in[2];
    int out[2];
    ASSERT_EQ(0, pipe(in));
    ASSERT_EQ(0, pipe(out));
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.read_fd = in[0];
    so.write_fd = out[1];
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_stdio_client_transport_create(&so, &tr));
    static const kamak_str modern[] = {KAMAK_STR_INIT("2026-07-28")};
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("t");
    o.info.version = KAMAK_STR("1");
    o.versions = modern;
    o.version_count = 1;
    o.request_timeout_ms = 5000;
    nested_wait n = {NULL, NULL, KAMAK_ERR_INTERNAL, -2};
    ASSERT_EQ(KAMAK_OK, kamak_client_create(&o, &tr, &n.c));
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.on_done = wait_for_other;
    ro.user = &n;
    kamak_client_request *a = NULL;
    long ids[2];
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_client_call_tool(n.c, KAMAK_STR("t"), KAMAK_STR(""),
                                                   i == 0 ? &ro : NULL, i == 0 ? &a : &n.other));
        char sent[2048];
        ssize_t got = read(out[0], sent, sizeof sent - 1);
        ASSERT_GT(got, 0);
        sent[got] = '\0';
        const char *id = strstr(sent, "\"id\":");
        ASSERT_TRUE(id != NULL);
        ids[i] = strtol(id + 5, NULL, 10);
    }
    char lines[512];
    (void)snprintf(lines, sizeof lines,
                   "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"content\":[]}}\n"
                   "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"result\":{\"content\":[]}}\n",
                   ids[0], ids[1]);
    ASSERT_TRUE(put(in[1], lines, strlen(lines)));
    EXPECT_EQ(KAMAK_OK, kamak_client_wait(a));
    EXPECT_EQ(KAMAK_OK, n.status);
    EXPECT_EQ(0, n.fds_timeout);
    kamak_client_request_free(a);
    kamak_client_request_free(n.other);
    kamak_client_destroy(n.c);
    (void)close(in[1]);
    (void)close(out[0]);
}
#endif
