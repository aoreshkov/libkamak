/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include <string.h>

#include "sse.h"
#include "test_alloc.h"
#include "utest.h"

typedef struct got {
    char text[1024];
    int count;
    int fail_at;
} got;

static kamak_status on_event(void *user, kamak_str event, kamak_str data)
{
    got *g = user;
    if (g->count++ == g->fail_at) {
        return KAMAK_ERR_IO;
    }
    size_t n = strlen(g->text);
    snprintf(g->text + n, sizeof g->text - n, "[%.*s|%.*s]", (int)event.len, event.ptr,
             (int)data.len, data.ptr);
    return KAMAK_OK;
}

static void parse_split(const char *in, size_t len, size_t split, got *g)
{
    kamak__sse p;
    kamak__sse_init(&p, NULL, 0);
    memset(g, 0, sizeof *g);
    g->fail_at = -1;
    if (kamak__sse_feed(&p, in, split, on_event, g) == KAMAK_OK) {
        (void)kamak__sse_feed(&p, in + split, len - split, on_event, g);
    }
    kamak__sse_dispose(&p);
}

UTEST(sse, events_at_every_split_point)
{
    static const char in[] = "\xEF\xBB\xBF: comment\r\n"
                             "event: message\r\n"
                             "data: {\"a\":1}\r\n"
                             "\r\n"
                             "data:x\rdata: y\r\r"
                             "id: 7\nretry: 10\nunknown\ndata\n\n"
                             "event:other\ndata: z\n\n"
                             ": keepalive\n\n"
                             "data: incomplete";
    const char *want = "[message|{\"a\":1}][message|x\ny][message|][other|z]";
    for (size_t split = 0; split <= sizeof in - 1; split++) {
        got g;
        parse_split(in, sizeof in - 1, split, &g);
        EXPECT_STREQ(want, g.text);
    }
}

UTEST(sse, a_bom_is_skipped_at_every_split_point)
{
    static const char in[] = "\xEF\xBB\xBF"
                             "data: first\n\n";
    for (size_t split = 0; split <= sizeof in - 1; split++) {
        got g;
        parse_split(in, sizeof in - 1, split, &g);
        EXPECT_STREQ("[message|first]", g.text);
    }
}

/* The start of a BOM that does not become one is data. */
UTEST(sse, half_a_bom_is_data)
{
    static const char in[] = "\xEF\xBB" /* part of the first field's name */
                             "data: lost\n"
                             "data: kept\n\n";
    for (size_t split = 0; split <= sizeof in - 1; split++) {
        got g;
        parse_split(in, sizeof in - 1, split, &g);
        EXPECT_STREQ("[message|kept]", g.text);
    }
}

UTEST(sse, limits_and_callback_errors)
{
    kamak__sse p;
    got g;
    memset(&g, 0, sizeof g);
    g.fail_at = -1;
    kamak__sse_init(&p, NULL, 8);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak__sse_feed(&p, "data: 123456789\n", 16, on_event, &g));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak__sse_feed(&p, "\n", 1, on_event, &g));
    kamak__sse_dispose(&p);

    memset(&g, 0, sizeof g);
    g.fail_at = 0;
    kamak__sse_init(&p, NULL, 0);
    EXPECT_EQ(KAMAK_ERR_IO, kamak__sse_feed(&p, "data: a\n\ndata: b\n\n", 18, on_event, &g));
    EXPECT_EQ(1, g.count);
    kamak__sse_dispose(&p);
}

UTEST(sse, last_event_id_and_retry)
{
    kamak__sse p;
    kamak__sse_init(&p, NULL, 0);
    got g;
    memset(&g, 0, sizeof g);
    g.fail_at = -1;
    /* A priming event: id and retry, empty data (no dispatch, but the id counts). */
    static const char a[] = "id: event-1\nretry: 500\ndata: \n\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, a, sizeof a - 1, on_event, &g));
    EXPECT_EQ(500, p.retry_ms);
    EXPECT_EQ(7u, p.last_id_len);
    EXPECT_EQ(0, memcmp(p.last_id, "event-1", 7));
    /* An id persists until replaced; an invalid retry is ignored; NUL in an id is ignored. */
    static const char b[] = "retry: 12a\ndata: x\n\nid: e\0vil\ndata: y\n\nid: 2\ndata: z\n\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, b, sizeof b - 1, on_event, &g));
    EXPECT_EQ(500, p.retry_ms);
    EXPECT_EQ(1u, p.last_id_len);
    EXPECT_EQ('2', p.last_id[0]);
    /* An id field seen but not yet dispatched does not move the last event ID. */
    static const char c[] = "id: 3\ndata: w\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, c, sizeof c - 1, on_event, &g));
    EXPECT_EQ('2', p.last_id[0]);
    kamak__sse_dispose(&p);
}

UTEST(sse, a_retry_above_a_day_counts_as_a_day)
{
    kamak__sse p;
    kamak__sse_init(&p, NULL, 0);
    got g;
    memset(&g, 0, sizeof g);
    g.fail_at = -1;
    static const char a[] = "retry: 86400000\n\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, a, sizeof a - 1, on_event, &g));
    EXPECT_EQ(86400000, p.retry_ms);
    static const char b[] = "retry: 86400001\n\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, b, sizeof b - 1, on_event, &g));
    EXPECT_EQ(86400000, p.retry_ms);
    static const char c[] = "retry: 99999999999999999999999999999\n\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, c, sizeof c - 1, on_event, &g));
    EXPECT_EQ(86400000, p.retry_ms);
    static const char d[] = "retry: 0\n\nretry:\n\nretry: -1\n\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, d, sizeof d - 1, on_event, &g));
    EXPECT_EQ(0, p.retry_ms);
    kamak__sse_dispose(&p);
}

/* ---- The public parser ---------------------------------------------------- */

typedef struct pub_got {
    char text[1024];
    int count;
    int fail_at;
} pub_got;

static kamak_status on_pub(void *user, kamak_str event, kamak_str data, kamak_str id)
{
    pub_got *g = user;
    if (g->count++ == g->fail_at) {
        return KAMAK_ERR_IO;
    }
    size_t n = strlen(g->text);
    snprintf(g->text + n, sizeof g->text - n, "[%.*s|%.*s|%.*s]", (int)event.len, event.ptr,
             (int)data.len, data.ptr, (int)id.len, id.ptr);
    return KAMAK_OK;
}

static void pub_reset(pub_got *g)
{
    memset(g, 0, sizeof *g);
    g->fail_at = -1;
}

UTEST(sse_public, events_carry_the_last_event_id)
{
    static const char in[] = "\xEF\xBB\xBF"
                             "data: a\n\n"
                             "id: 1\nevent: x\ndata: b\ndata: c\n\n"
                             "data: d\n\n"
                             "id\ndata: e\n\n"
                             "id: 9\nretry: 250\n\n"
                             "data: tail";
    for (size_t split = 0; split <= sizeof in - 1; split++) {
        kamak_sse *p = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_sse_create(NULL, NULL, &p));
        EXPECT_EQ(-1, kamak_sse_retry_ms(p));
        EXPECT_EQ(0u, kamak_sse_last_event_id(p).len);
        pub_got g;
        pub_reset(&g);
        ASSERT_EQ(KAMAK_OK, kamak_sse_feed(p, in, split, on_pub, &g));
        ASSERT_EQ(KAMAK_OK, kamak_sse_feed(p, in + split, sizeof in - 1 - split, on_pub, &g));
        EXPECT_STREQ("[message|a|][x|b\nc|1][message|d|1][message|e|]", g.text);
        EXPECT_EQ(250, kamak_sse_retry_ms(p));
        EXPECT_TRUE(kamak_str_eq(KAMAK_STR("9"), kamak_sse_last_event_id(p)));
        kamak_sse_free(p);
    }
}

UTEST(sse_public, reset_starts_a_new_stream)
{
    kamak_sse *p = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_sse_create(NULL, NULL, &p));
    pub_got g;
    pub_reset(&g);
    /* A stream cut off inside an event, its id field included. */
    static const char a[] = "id: 1\ndata: one\n\nid: 2\ndata: lost\r";
    ASSERT_EQ(KAMAK_OK, kamak_sse_feed(p, a, sizeof a - 1, on_pub, &g));
    EXPECT_STREQ("[message|one|1]", g.text);
    kamak_sse_reset(p);
    EXPECT_TRUE(kamak_str_eq(KAMAK_STR("1"), kamak_sse_last_event_id(p)));
    /* The new stream may start with a BOM and an LF that is not part of a CRLF. */
    static const char b[] = "\xEF\xBB\xBF\ndata: two\n\n";
    ASSERT_EQ(KAMAK_OK, kamak_sse_feed(p, b, sizeof b - 1, on_pub, &g));
    EXPECT_STREQ("[message|one|1][message|two|1]", g.text);

    /* Reset clears a failure. */
    g.fail_at = g.count;
    ASSERT_EQ(KAMAK_ERR_IO, kamak_sse_feed(p, "data: x\n\n", 9, on_pub, &g));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_sse_feed(p, "data: y\n\n", 9, on_pub, &g));
    kamak_sse_reset(p);
    pub_reset(&g);
    ASSERT_EQ(KAMAK_OK, kamak_sse_feed(p, "data: z\n\n", 9, on_pub, &g));
    EXPECT_STREQ("[message|z|1]", g.text);
    kamak_sse_free(p);
}

UTEST(sse_public, options_and_limits)
{
    kamak_sse_options o = KAMAK_SSE_OPTIONS_INIT;
    o.max_event_bytes = 8;
    kamak_sse *p = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_sse_create(&o, NULL, &p));
    pub_got g;
    pub_reset(&g);
    ASSERT_EQ(KAMAK_OK, kamak_sse_feed(p, "data: 12\n\n", 10, on_pub, &g));
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_sse_feed(p, "data: 123\n", 10, on_pub, &g));
    kamak_sse_free(p);

    /* The limit counts the LF that joins two lines, and nothing else. */
    o.max_event_bytes = 10;
    ASSERT_EQ(KAMAK_OK, kamak_sse_create(&o, NULL, &p));
    pub_reset(&g);
    EXPECT_EQ(KAMAK_OK, kamak_sse_feed(p, "data:12345\ndata:6789\n\n", 23, on_pub, &g));
    EXPECT_EQ(KAMAK_OK, kamak_sse_feed(p, "data:\ndata:\n\n", 13, on_pub, &g));
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED,
              kamak_sse_feed(p, "data:12345\ndata:67890\n\n", 24, on_pub, &g));
    o.max_event_bytes = 8;
    kamak_sse_free(p);

    /* An event type over 256 bytes. */
    ASSERT_EQ(KAMAK_OK, kamak_sse_create(NULL, NULL, &p));
    char line[300];
    memset(line, 'e', sizeof line);
    memcpy(line, "event:", 6);
    line[sizeof line - 1] = '\n';
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_sse_feed(p, line, sizeof line, on_pub, &g));
    kamak_sse_free(p);

    /* A bad struct_size. */
    p = (kamak_sse *)&o;
    o.struct_size = 2;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_sse_create(&o, NULL, &p));
    EXPECT_TRUE(p == NULL);
    o.struct_size = (uint32_t)sizeof o + 8;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_sse_create(&o, NULL, &p));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_sse_create(NULL, NULL, NULL));
    /* An older caller's struct that ends at struct_size gets the defaults. */
    o.struct_size = (uint32_t)sizeof(uint32_t);
    ASSERT_EQ(KAMAK_OK, kamak_sse_create(&o, NULL, &p));
    kamak_sse_free(p);
}

typedef struct nested {
    kamak_sse *p;
    kamak_status inner;
} nested;

static kamak_status feed_again(void *user, kamak_str event, kamak_str data, kamak_str id)
{
    (void)event;
    (void)data;
    (void)id;
    nested *n = user;
    n->inner = kamak_sse_feed(n->p, "data: x\n\n", 9, feed_again, n);
    return KAMAK_OK;
}

UTEST(sse_public, misuse)
{
    pub_got g;
    pub_reset(&g);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_sse_feed(NULL, "x", 1, on_pub, &g));
    kamak_sse *p = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_sse_create(NULL, NULL, &p));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_sse_feed(p, "x", 1, NULL, &g));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_sse_feed(p, NULL, 1, on_pub, &g));
    EXPECT_EQ(KAMAK_OK, kamak_sse_feed(p, NULL, 0, on_pub, &g));
    /* A feed from the callback is refused; the outer feed goes on. */
    nested n = {p, KAMAK_OK};
    EXPECT_EQ(KAMAK_OK, kamak_sse_feed(p, "data: a\n\n", 9, feed_again, &n));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, n.inner);
    ASSERT_EQ(KAMAK_OK, kamak_sse_feed(p, "data: b\n\n", 9, on_pub, &g));
    EXPECT_STREQ("[message|b|]", g.text);
    kamak_sse_free(p);

    EXPECT_EQ(0u, kamak_sse_last_event_id(NULL).len);
    EXPECT_TRUE(kamak_sse_last_event_id(NULL).ptr != NULL);
    EXPECT_EQ(-1, kamak_sse_retry_ms(NULL));
    kamak_sse_reset(NULL);
    kamak_sse_free(NULL);
}

UTEST(sse_public, out_of_memory_sweep)
{
    static const char in[] =
        "id: 1\nevent: e\ndata: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n"
        "data: bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\n\n";
    for (long n = 0;; n++) {
        test_alloc t;
        test_alloc_init(&t, n);
        kamak_sse *p = NULL;
        kamak_status st = kamak_sse_create(NULL, &t.base, &p);
        pub_got g;
        pub_reset(&g);
        if (st == KAMAK_OK) {
            st = kamak_sse_feed(p, in, sizeof in - 1, on_pub, &g);
            kamak_sse_free(p);
        } else {
            EXPECT_TRUE(p == NULL);
        }
        ASSERT_EQ(0L, t.live);
        if (st == KAMAK_OK) {
            EXPECT_EQ(1, g.count);
            if (t.failures == 0) {
                break;
            }
            continue;
        }
        ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st);
        ASSERT_LT(n, 1000L);
    }
}
