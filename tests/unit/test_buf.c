/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "buf.h"
#include "test_alloc.h"
#include "utest.h"

UTEST(buf, append_consume_and_terminate)
{
    test_alloc t;
    test_alloc_init(&t, -1);
    kamak__buf b;
    kamak__buf_init(&b, &t.base, 0);
    ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "hello ", 6));
    ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "world", 5));
    ASSERT_EQ(KAMAK_OK, kamak__buf_append_byte(&b, '\n'));
    ASSERT_EQ((size_t)12, b.len);
    ASSERT_STREQ("hello world\n", b.data);
    kamak__buf_consume(&b, 6);
    ASSERT_STREQ("world\n", b.data);
    for (int i = 0; i < 1000; i++) {
        ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "0123456789", 10));
    }
    ASSERT_EQ((size_t)10006, b.len);
    ASSERT_EQ('\0', b.data[b.len]);
    kamak__buf_consume(&b, b.len);
    ASSERT_EQ((size_t)0, b.len);
    kamak__buf_clear(&b);
    kamak__buf_dispose(&b);
    ASSERT_EQ(0L, t.live);
}

UTEST(buf, max_and_oom)
{
    kamak__buf b;
    kamak__buf_init(&b, NULL, 8);
    ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "12345678", 8));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak__buf_append(&b, "9", 1));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak__buf_reserve(&b, SIZE_MAX));
    kamak__buf_dispose(&b);

    test_alloc t;
    test_alloc_init(&t, 0);
    kamak__buf_init(&b, &t.base, 0);
    ASSERT_EQ(KAMAK_ERR_NO_MEMORY, kamak__buf_append(&b, "x", 1));
    ASSERT_EQ(KAMAK_OK, kamak__buf_append(&b, "x", 1));
    kamak__buf_dispose(&b);
    ASSERT_EQ(0L, t.live);
}

typedef struct piece_sink {
    char out[64];
    size_t len;
    size_t calls;
    size_t fail_at; /* fail this call (1-based); 0: never */
} piece_sink;

static kamak_status piece_write(void *ctx, const void *data, size_t len)
{
    piece_sink *s = ctx;
    if (++s->calls == s->fail_at) {
        return KAMAK_ERR_IO;
    }
    memcpy(s->out + s->len, data, len);
    s->len += len;
    return KAMAK_OK;
}

UTEST(line_framing, newlines_become_spaces)
{
    char text[] = "{\"a\":\r\n1,\n\"b\":2}\r";
    piece_sink s = {0};
    ASSERT_EQ(KAMAK_OK,
              kamak__write_blanking_newlines(piece_write, &s, (kamak_str){text, sizeof text - 1}));
    ASSERT_EQ(sizeof text - 1, s.len);
    ASSERT_EQ(0, memcmp(s.out, "{\"a\":  1, \"b\":2} ", s.len));

    kamak__blank_newlines(text, sizeof text - 1);
    ASSERT_STREQ("{\"a\":  1, \"b\":2} ", text);

    /* No newline: one write of the whole message. */
    piece_sink one = {0};
    ASSERT_EQ(KAMAK_OK, kamak__write_blanking_newlines(piece_write, &one, KAMAK_STR("[1]")));
    ASSERT_EQ((size_t)1, one.calls);
    piece_sink none = {0};
    ASSERT_EQ(KAMAK_OK, kamak__write_blanking_newlines(piece_write, &none, KAMAK_STR("")));
    ASSERT_EQ((size_t)0, none.calls);

    /* A failed write stops at once. */
    for (size_t k = 1; k <= 3; k++) {
        piece_sink f = {0};
        f.fail_at = k;
        ASSERT_EQ(KAMAK_ERR_IO, kamak__write_blanking_newlines(piece_write, &f, KAMAK_STR("a\nb")));
        ASSERT_EQ(k, f.calls);
    }
}
