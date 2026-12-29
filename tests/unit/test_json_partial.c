/* SPDX-License-Identifier: Apache-2.0 */
#include <stdlib.h>
#include <string.h>

#include "kamak/kamak.h"
#include "test_alloc.h"
#include "utest.h"

/* An accumulator fed @p s in one piece. */
static kamak_json_partial *feed_lim(const char *s, size_t len, const kamak_json_limits *lim)
{
    kamak_json_partial *p = NULL;
    if (kamak_json_partial_create(lim, NULL, &p) != KAMAK_OK) {
        abort();
    }
    if (kamak_json_partial_append(p, s, len) != KAMAK_OK) {
        abort();
    }
    return p;
}

static kamak_json_partial *feed(const char *s)
{
    return feed_lim(s, strlen(s), NULL);
}

/* The state after feeding @p s in one piece, and after feeding it byte by byte. */
static kamak_json_partial_state state_lim(const char *s, size_t len, const kamak_json_limits *lim)
{
    kamak_json_partial *p = feed_lim(s, len, lim);
    kamak_json_partial_state st = kamak_json_partial_state_of(p);
    kamak_json_error e1 = KAMAK_JSON_ERROR_INIT;
    kamak_json_partial_error(p, &e1);
    kamak_json_partial_free(p);

    p = NULL;
    if (kamak_json_partial_create(lim, NULL, &p) != KAMAK_OK) {
        abort();
    }
    for (size_t i = 0; i < len; i++) {
        if (kamak_json_partial_append(p, s + i, 1) != KAMAK_OK) {
            abort();
        }
    }
    kamak_json_error e2 = KAMAK_JSON_ERROR_INIT;
    kamak_json_partial_error(p, &e2);
    if (kamak_json_partial_state_of(p) != st || e1.status != e2.status || e1.offset != e2.offset ||
        kamak_json_partial_text(p).len != len) {
        abort(); /* chunking changed the outcome */
    }
    kamak_json_partial_free(p);
    return st;
}

static kamak_json_partial_state state(const char *s)
{
    return state_lim(s, strlen(s), NULL);
}

/* The error status and offset for @p s, which must be INVALID. */
static void invalid_at_lim(const char *s, size_t len, const kamak_json_limits *lim,
                           kamak_status *status, size_t *offset)
{
    if (state_lim(s, len, lim) != KAMAK_JSON_PARTIAL_INVALID) {
        abort();
    }
    kamak_json_partial *p = feed_lim(s, len, lim);
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_json_partial_error(p, &err);
    *status = err.status;
    *offset = err.offset;
    kamak_json_partial_free(p);
}

#define ASSERT_INVALID_LIM(text, lim, want_status, want_offset)                                    \
    do {                                                                                           \
        kamak_status st_;                                                                          \
        size_t off_;                                                                               \
        invalid_at_lim(text, sizeof(text) - 1, lim, &st_, &off_);                                  \
        ASSERT_EQ(want_status, st_);                                                               \
        ASSERT_EQ((size_t)(want_offset), off_);                                                    \
    } while (0)

#define ASSERT_INVALID(text, want_status, want_offset)                                             \
    ASSERT_INVALID_LIM(text, NULL, want_status, want_offset)

/* The snapshot of @p s written compactly, or the status if it fails. */
static char *snapshot_of(const char *s, kamak_status *status)
{
    kamak_json_partial *p = feed(s);
    kamak_json_doc *doc = NULL;
    *status = kamak_json_partial_snapshot(p, &doc);
    kamak_json_partial_free(p);
    if (*status != KAMAK_OK) {
        if (doc != NULL) {
            abort();
        }
        return NULL;
    }
    char *out = NULL;
    if (kamak_json_write(kamak_json_doc_root(doc), NULL, &out, NULL) != KAMAK_OK) {
        abort();
    }
    kamak_json_doc_free(doc);
    return out;
}

#define ASSERT_SNAPSHOT(text, want)                                                                \
    do {                                                                                           \
        kamak_status st_;                                                                          \
        char *got_ = snapshot_of(text, &st_);                                                      \
        ASSERT_EQ(KAMAK_OK, st_);                                                                  \
        ASSERT_STREQ(want, got_);                                                                  \
        kamak_free(NULL, got_);                                                                    \
    } while (0)

#define ASSERT_NO_SNAPSHOT(text, want_status)                                                      \
    do {                                                                                           \
        kamak_status st_;                                                                          \
        char *got_ = snapshot_of(text, &st_);                                                      \
        ASSERT_EQ(want_status, st_);                                                               \
        ASSERT_TRUE(got_ == NULL);                                                                 \
    } while (0)

UTEST(json_partial, states)
{
    ASSERT_EQ(KAMAK_JSON_PARTIAL_EMPTY, state(""));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_EMPTY, state(" \t\r\n"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_INCOMPLETE, state("{"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_INCOMPLETE, state(" {\"a\""));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("{}"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state(" {} \n"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("[]"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("\"s\""));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("null"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("true"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("false"));
    ASSERT_EQ(
        KAMAK_JSON_PARTIAL_COMPLETE,
        state("{\"a\":[1,-2.5e+3,0,0.1,1E2,true,false,null,\"x\\\"y\",{}],\"b\":{\"c\":[]}}"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("\"\\\"\\\\\\/\\b\\f\\n\\r\\t\\u00e9\""));

    kamak_json_partial_state none = kamak_json_partial_state_of(NULL);
    ASSERT_EQ(KAMAK_JSON_PARTIAL_EMPTY, none);
}

/* A value cut anywhere is INCOMPLETE until it is whole. */
UTEST(json_partial, cut_points)
{
    static const char *const cuts[] = {
        "\"\\uD83D",       /* inside the surrogate pair of an emoji */
        "\"\\uD83D\\",     /* */
        "\"\\uD83D\\u",    /* */
        "\"\\uD83D\\uDE0", /* */
        "\"\xF0\x9F",      /* inside raw multi-byte UTF-8 */
        "\"\xF0\x9F\x98",  /* */
        "\"\xC3",          /* */
        "-",               /* numbers */
        "1.",              /* */
        "1e",              /* */
        "1e-",             /* */
        "tru",             /* literals */
        "n",               /* */
        "{\"key\":",       /* after a member name */
        "{\"key\"",        /* */
        "{\"ke",           /* */
        "[1,",             /* after a comma */
        "{\"a\":1,",       /* */
        "[[[",             /* */
        "\"abc\\",         /* inside an escape */
        "\"\\u00",         /* */
    };
    for (size_t i = 0; i < sizeof cuts / sizeof cuts[0]; i++) {
        ASSERT_EQ(KAMAK_JSON_PARTIAL_INCOMPLETE, state(cuts[i]));
    }
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("\"\\uD83D\\uDE00\""));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("\"\xF0\x9F\x98\x80\""));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("\"\\ud83d\\ude00\""));
}

/* A top-level number is COMPLETE as soon as it is one, and may go back to INCOMPLETE. */
UTEST(json_partial, top_level_number)
{
    kamak_json_partial *p = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_create(NULL, NULL, &p));
    static const struct {
        const char *bytes;
        kamak_json_partial_state want;
    } steps[] = {
        {"1", KAMAK_JSON_PARTIAL_COMPLETE},   {"2", KAMAK_JSON_PARTIAL_COMPLETE},
        {".", KAMAK_JSON_PARTIAL_INCOMPLETE}, {"5", KAMAK_JSON_PARTIAL_COMPLETE},
        {"e", KAMAK_JSON_PARTIAL_INCOMPLETE}, {"7", KAMAK_JSON_PARTIAL_COMPLETE},
        {" ", KAMAK_JSON_PARTIAL_COMPLETE},   {"1", KAMAK_JSON_PARTIAL_INVALID},
    };
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, steps[i].bytes, 1));
        ASSERT_EQ(steps[i].want, kamak_json_partial_state_of(p));
    }
    kamak_json_partial_free(p);

    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("0"));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("-0"));
    ASSERT_INVALID("01", KAMAK_ERR_PARSE, 1);
    ASSERT_INVALID("-01", KAMAK_ERR_PARSE, 2);
}

UTEST(json_partial, invalid)
{
    ASSERT_INVALID("x", KAMAK_ERR_PARSE, 0);
    ASSERT_INVALID("]", KAMAK_ERR_PARSE, 0);
    ASSERT_INVALID("{}x", KAMAK_ERR_PARSE, 2);
    ASSERT_INVALID("{} {}", KAMAK_ERR_PARSE, 3);
    ASSERT_INVALID("[}", KAMAK_ERR_PARSE, 1);
    ASSERT_INVALID("{]", KAMAK_ERR_PARSE, 1);
    ASSERT_INVALID("[1}", KAMAK_ERR_PARSE, 2);
    ASSERT_INVALID("[1 2]", KAMAK_ERR_PARSE, 3);
    ASSERT_INVALID("[1,]", KAMAK_ERR_PARSE, 3);
    ASSERT_INVALID("[,", KAMAK_ERR_PARSE, 1);
    ASSERT_INVALID("{1}", KAMAK_ERR_PARSE, 1);
    ASSERT_INVALID("{\"a\" 1}", KAMAK_ERR_PARSE, 5);
    ASSERT_INVALID("{\"a\":1,}", KAMAK_ERR_PARSE, 7);
    ASSERT_INVALID("{\"a\":}", KAMAK_ERR_PARSE, 5);
    ASSERT_INVALID("trux", KAMAK_ERR_PARSE, 3);
    ASSERT_INVALID("nul ", KAMAK_ERR_PARSE, 3);
    ASSERT_INVALID("truee", KAMAK_ERR_PARSE, 4);
    ASSERT_INVALID("-a", KAMAK_ERR_PARSE, 1);
    ASSERT_INVALID("1.e", KAMAK_ERR_PARSE, 2);
    ASSERT_INVALID("1e+]", KAMAK_ERR_PARSE, 3);
    ASSERT_INVALID("[1.]", KAMAK_ERR_PARSE, 3);
    ASSERT_INVALID("+1", KAMAK_ERR_PARSE, 0);
    ASSERT_INVALID(".5", KAMAK_ERR_PARSE, 0);
    ASSERT_INVALID("NaN", KAMAK_ERR_PARSE, 0);
    ASSERT_INVALID("[01]", KAMAK_ERR_PARSE, 2);
    ASSERT_INVALID("\xEF\xBB\xBF{}", KAMAK_ERR_PARSE, 0); /* a byte order mark */
    ASSERT_INVALID("{}\x00", KAMAK_ERR_PARSE, 2);
    ASSERT_INVALID("\"a\x01\"", KAMAK_ERR_PARSE, 2);
    ASSERT_INVALID("\"\n\"", KAMAK_ERR_PARSE, 1);
    ASSERT_INVALID("\"\\x\"", KAMAK_ERR_PARSE, 2);
    ASSERT_INVALID("\"\\u12G4\"", KAMAK_ERR_PARSE, 5);
    ASSERT_INVALID("'a'", KAMAK_ERR_PARSE, 0);
    ASSERT_INVALID("[1]//", KAMAK_ERR_PARSE, 3);

    /* Surrogate escapes must pair. */
    ASSERT_INVALID("\"\\uDC00\"", KAMAK_ERR_PARSE, 4);
    ASSERT_INVALID("\"\\udfff\"", KAMAK_ERR_PARSE, 4);
    ASSERT_INVALID("\"\\uD800\"", KAMAK_ERR_PARSE, 7);
    ASSERT_INVALID("\"\\uD800a", KAMAK_ERR_PARSE, 7);
    ASSERT_INVALID("\"\\uD800\\n", KAMAK_ERR_PARSE, 8);
    ASSERT_INVALID("\"\\uD800\\u0041", KAMAK_ERR_PARSE, 9);
    ASSERT_INVALID("\"\\uD800\\uDB00", KAMAK_ERR_PARSE, 10);
    ASSERT_INVALID("\"\\uD800\\uD800", KAMAK_ERR_PARSE, 10);
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state("\"\\uD7FF\\uE000\""));

    /* UTF-8, with the rules of kamak_utf8_valid(). */
    ASSERT_INVALID("\"\x80\"", KAMAK_ERR_INVALID_UTF8, 1);
    ASSERT_INVALID("\"\xC0\x80\"", KAMAK_ERR_INVALID_UTF8, 1);
    ASSERT_INVALID("\"\xC3\"", KAMAK_ERR_INVALID_UTF8, 2);
    ASSERT_INVALID("\"\xE0\x80\x80\"", KAMAK_ERR_INVALID_UTF8, 2);
    ASSERT_INVALID("\"\xED\xA0\x80\"", KAMAK_ERR_INVALID_UTF8, 2);
    ASSERT_INVALID("\"\xF0\x80\x80\x80\"", KAMAK_ERR_INVALID_UTF8, 2);
    ASSERT_INVALID("\"\xF4\x90\x80\x80\"", KAMAK_ERR_INVALID_UTF8, 2);
    ASSERT_INVALID("\"\xF5\x80\x80\x80\"", KAMAK_ERR_INVALID_UTF8, 1);
    ASSERT_INVALID("\"\xE2\x82\"", KAMAK_ERR_INVALID_UTF8, 3);
    ASSERT_INVALID("\xC3\xA9", KAMAK_ERR_PARSE, 0); /* outside a string */
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE,
              state("\"\xED\x9F\xBF\xEE\x80\x80\xF4\x8F\xBF\xBF\x7F\""));

    /* The error is kept, and the text keeps growing. */
    kamak_json_partial *p = feed("{\"a\":x");
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, "yz}", 3));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_INVALID, kamak_json_partial_state_of(p));
    kamak_str t = kamak_json_partial_text(p);
    ASSERT_TRUE(kamak_str_eq(t, KAMAK_STR("{\"a\":xyz}")));
    ASSERT_EQ('\0', t.ptr[t.len]);
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_json_partial_error(p, &err);
    ASSERT_EQ(KAMAK_ERR_PARSE, err.status);
    ASSERT_EQ((size_t)5, err.offset);
    ASSERT_STREQ("expected a value", err.message);
    kamak_json_partial_free(p);

    /* No error in other states. */
    p = feed("[1");
    memset(&err, 0xAB, sizeof err);
    err.struct_size = (uint32_t)sizeof err;
    kamak_json_partial_error(p, &err);
    ASSERT_EQ(KAMAK_OK, err.status);
    ASSERT_EQ((size_t)0, err.offset);
    ASSERT_STREQ("", err.message);
    kamak_json_partial_free(p);
    kamak_json_partial_error(NULL, &err);
    ASSERT_EQ(KAMAK_OK, err.status);
    kamak_json_partial_error(NULL, NULL);
}

UTEST(json_partial, limits)
{
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_depth = 2;
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state_lim("[{}]", 4, &lim));
    ASSERT_INVALID_LIM("[[[", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 2);
    ASSERT_INVALID_LIM("{\"a\":[{", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 6);
    lim.max_depth = 1;
    ASSERT_INVALID_LIM("[[", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 1);
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state_lim("[1]", 3, &lim));
    lim.max_depth = 0; /* the default */
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state_lim("[[1]]", 5, &lim));

    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.max_string_bytes = 3;
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state_lim("\"abc\"", 5, &lim));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state_lim("\"\xE2\x82\xAC\"", 5, &lim));
    ASSERT_INVALID_LIM("\"abcd\"", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 4);
    ASSERT_INVALID_LIM("{\"abcd\":1}", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 5);
    ASSERT_INVALID_LIM("\"\\u00e9\\u00e9\"", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 12);
    ASSERT_INVALID_LIM("\"\\uD83D\\uDE00\"", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 12);
    ASSERT_INVALID_LIM("\"a\xF0\x9F\x98\x80\"", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 5);

    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.max_container_items = 2;
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, state_lim("[1,[2,3]]", 9, &lim));
    ASSERT_INVALID_LIM("[1,2,3]", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 5);
    ASSERT_INVALID_LIM("{\"a\":1,\"b\":2,\"c\":3}", &lim, KAMAK_ERR_LIMIT_EXCEEDED, 13);
    ASSERT_INVALID_LIM("[1,2,]", &lim, KAMAK_ERR_PARSE, 5); /* syntax first */

    /* max_input_bytes refuses the whole call, and every later one. */
    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.max_input_bytes = 4;
    kamak_json_partial *p = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_create(&lim, NULL, &p));
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, "[1,2", 4));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_json_partial_append(p, "]", 1));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_json_partial_append(p, "", 0));
    ASSERT_TRUE(kamak_str_eq(kamak_json_partial_text(p), KAMAK_STR("[1,2")));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_INCOMPLETE, kamak_json_partial_state_of(p));
    kamak_json_partial_free(p);

    lim.max_input_bytes = 1;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_create(&lim, NULL, &p));
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, "", 0));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_json_partial_append(p, "10", 2));
    kamak_json_partial_free(p);

    /* The INVALID text is also bounded. */
    lim.max_input_bytes = 3;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_create(&lim, NULL, &p));
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, "x", 1));
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, "yz", 2));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_json_partial_append(p, "!", 1));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_INVALID, kamak_json_partial_state_of(p));
    kamak_json_partial_free(p);

    /* Deep nesting under a large max_depth: the stack grows. */
    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.max_depth = 1000;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_create(&lim, NULL, &p));
    for (int i = 0; i < 1000; i++) {
        ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, i % 2 ? "[" : "{\"k\":", i % 2 ? 1 : 5));
    }
    ASSERT_EQ(KAMAK_JSON_PARTIAL_INCOMPLETE, kamak_json_partial_state_of(p));
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, "[", 1));
    ASSERT_EQ(KAMAK_JSON_PARTIAL_INVALID, kamak_json_partial_state_of(p));
    kamak_json_partial_free(p);

    kamak_json_limits bad = KAMAK_JSON_LIMITS_INIT;
    bad.struct_size = 2;
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_create(&bad, NULL, &p));
    ASSERT_TRUE(p == NULL);
    bad.struct_size = (uint32_t)sizeof bad + 8;
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_json_partial_create(&bad, NULL, &p));
    ASSERT_TRUE(p == NULL);
}

UTEST(json_partial, finish)
{
    kamak_json_partial *p = feed(" {\"a\":[1,\"b\"]} ");
    kamak_json_doc *doc = NULL;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_finish(p, &doc, &err));
    const kamak_json *a = kamak_json_obj_get(kamak_json_doc_root(doc), KAMAK_STR("a"));
    ASSERT_EQ((size_t)2, kamak_json_size(a));
    kamak_json_doc_free(doc);
    /* The text stays, and finish can run again. */
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_finish(p, &doc, NULL));
    kamak_json_doc_free(doc);
    kamak_json_partial_free(p);

    /* COMPLETE, but only the parser sees these. */
    p = feed("{\"a\":1,\"a\":2}");
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, kamak_json_partial_state_of(p));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, kamak_json_partial_finish(p, &doc, &err));
    ASSERT_TRUE(doc == NULL);
    kamak_json_partial_free(p);
    kamak_json_limits dup = KAMAK_JSON_LIMITS_INIT;
    dup.allow_duplicate_keys = true;
    p = feed_lim("{\"a\":1,\"a\":2}", 13, &dup);
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_finish(p, &doc, NULL));
    kamak_json_doc_free(doc);
    kamak_json_partial_free(p);

    p = feed("[1e400]");
    ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, kamak_json_partial_state_of(p));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak_json_partial_finish(p, &doc, &err));
    kamak_json_partial_free(p);

    /* Other states fail as the parser does. */
    p = feed("[1");
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak_json_partial_finish(p, &doc, &err));
    ASSERT_EQ(KAMAK_ERR_PARSE, err.status);
    kamak_json_partial_free(p);
    p = feed("");
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak_json_partial_finish(p, &doc, NULL));
    kamak_json_partial_free(p);
    p = feed("\"\xC3\"");
    ASSERT_EQ(KAMAK_ERR_INVALID_UTF8, kamak_json_partial_finish(p, &doc, NULL));
    kamak_json_partial_free(p);

    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_finish(NULL, &doc, &err));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, err.status);
    ASSERT_TRUE(doc == NULL);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_finish(NULL, NULL, NULL));
}

UTEST(json_partial, snapshot)
{
    ASSERT_SNAPSHOT("{\"path\":\"src/ma", "{\"path\":\"src/ma\"}");
    ASSERT_SNAPSHOT("{\"path\":\"src/main.c\",\"text\":\"int ma",
                    "{\"path\":\"src/main.c\",\"text\":\"int ma\"}");
    ASSERT_SNAPSHOT("[1,2", "[1]");
    ASSERT_SNAPSHOT("[1,2,", "[1,2]");
    ASSERT_SNAPSHOT("[1,2 ", "[1,2]");
    ASSERT_SNAPSHOT("[1,2.", "[1]");
    ASSERT_SNAPSHOT("{", "{}");
    ASSERT_SNAPSHOT("[", "[]");
    ASSERT_SNAPSHOT("[[", "[[]]");
    ASSERT_SNAPSHOT("{\"a\":1,\"b", "{\"a\":1}");
    ASSERT_SNAPSHOT("{\"a\":1,\"b\"", "{\"a\":1}");
    ASSERT_SNAPSHOT("{\"a\":1,\"b\":", "{\"a\":1}");
    ASSERT_SNAPSHOT("{\"a\":1,\"b\": ", "{\"a\":1}");
    ASSERT_SNAPSHOT("{\"a\":tr", "{}");
    ASSERT_SNAPSHOT("{\"a\":true", "{\"a\":true}");
    ASSERT_SNAPSHOT("{\"a\":[{\"b\":\"c", "{\"a\":[{\"b\":\"c\"}]}");
    ASSERT_SNAPSHOT("{\"a\":{\"b\":[]},\"c\":{", "{\"a\":{\"b\":[]},\"c\":{}}");
    ASSERT_SNAPSHOT("\"abc", "\"abc\"");
    ASSERT_SNAPSHOT("\"", "\"\"");
    ASSERT_SNAPSHOT("\"abc\\", "\"abc\"");
    ASSERT_SNAPSHOT("\"abc\\n", "\"abc\\n\"");
    ASSERT_SNAPSHOT("\"abc\\u00", "\"abc\"");
    ASSERT_SNAPSHOT("\"x\\uD83D", "\"x\"");
    ASSERT_SNAPSHOT("\"x\\uD83D\\uDE0", "\"x\"");
    ASSERT_SNAPSHOT("\"x\\uD83D\\uDE00", "\"x\xF0\x9F\x98\x80\"");
    ASSERT_SNAPSHOT("\"x\xF0\x9F", "\"x\"");
    ASSERT_SNAPSHOT("12", "12");
    ASSERT_SNAPSHOT(" [1] ", "[1]");

    /* Nothing to show yet. */
    ASSERT_NO_SNAPSHOT("", KAMAK_ERR_NOT_FOUND);
    ASSERT_NO_SNAPSHOT("  ", KAMAK_ERR_NOT_FOUND);
    ASSERT_NO_SNAPSHOT("tr", KAMAK_ERR_NOT_FOUND);
    ASSERT_NO_SNAPSHOT("-", KAMAK_ERR_NOT_FOUND);
    ASSERT_NO_SNAPSHOT("1.", KAMAK_ERR_NOT_FOUND);

    /* INVALID: the valid text before the error. */
    ASSERT_SNAPSHOT("[1,x", "[1]");
    ASSERT_SNAPSHOT("[1,2]x", "[1,2]");
    ASSERT_SNAPSHOT("{\"a\":\"b\x01", "{\"a\":\"b\"}");
    ASSERT_NO_SNAPSHOT("x", KAMAK_ERR_NOT_FOUND);

    /* What the parser alone rejects. */
    ASSERT_NO_SNAPSHOT("{\"a\":1,\"a\":2,", KAMAK_ERR_DUPLICATE_KEY);
    ASSERT_NO_SNAPSHOT("[1e400,", KAMAK_ERR_PARSE);

    /* The closing bytes may go past max_input_bytes. */
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_input_bytes = 3;
    kamak_json_partial *p = feed_lim("[[\"", 3, &lim);
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_snapshot(p, &doc));
    ASSERT_EQ(KAMAK_JSON_ARRAY,
              kamak_json_type_of(kamak_json_arr_get(kamak_json_doc_root(doc), 0)));
    kamak_json_doc_free(doc);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_snapshot(p, NULL));
    kamak_json_partial_free(p);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_snapshot(NULL, &doc));
    ASSERT_TRUE(doc == NULL);
}

UTEST(json_partial, arguments)
{
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_create(NULL, NULL, NULL));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_append(NULL, "1", 1));
    kamak_json_partial *p = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_create(NULL, NULL, &p));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_append(p, NULL, 1));
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, NULL, 0));
    kamak_str t = kamak_json_partial_text(p);
    ASSERT_EQ((size_t)0, t.len);
    ASSERT_STREQ("", t.ptr);
    kamak_json_partial_free(p);
    t = kamak_json_partial_text(NULL);
    ASSERT_EQ((size_t)0, t.len);
    kamak_json_partial_free(NULL);
}

/* Every allocation can fail: nothing leaks, and a failed append changes nothing. */
UTEST(json_partial, allocation_failures)
{
    static const char *const pieces[] = {"{\"a\":[", "[[[{\"b\":\"x", "yz\"}]]]]", ",\"c\":1}"};
    bool reached_end = false;
    for (long fail_at = 0; !reached_end; fail_at++) {
        test_alloc t;
        test_alloc_init(&t, fail_at);
        kamak_json_partial *p = NULL;
        kamak_status st = kamak_json_partial_create(NULL, &t.base, &p);
        if (st != KAMAK_OK) {
            ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st);
            ASSERT_EQ(0L, t.live);
            continue;
        }
        size_t i = 0;
        for (; i < sizeof pieces / sizeof pieces[0]; i++) {
            size_t before = kamak_json_partial_text(p).len;
            kamak_json_partial_state was = kamak_json_partial_state_of(p);
            st = kamak_json_partial_append(p, pieces[i], strlen(pieces[i]));
            if (st != KAMAK_OK) {
                ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st);
                ASSERT_EQ(before, kamak_json_partial_text(p).len);
                ASSERT_EQ(was, kamak_json_partial_state_of(p));
                ASSERT_EQ('\0', kamak_json_partial_text(p).ptr[before]);
                ASSERT_EQ(KAMAK_ERR_NO_MEMORY, kamak_json_partial_append(p, "1", 1));
                break;
            }
            kamak_json_doc *doc = NULL;
            st = kamak_json_partial_snapshot(p, &doc);
            ASSERT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
            kamak_json_doc_free(doc);
        }
        if (i == sizeof pieces / sizeof pieces[0]) {
            ASSERT_EQ(KAMAK_JSON_PARTIAL_COMPLETE, kamak_json_partial_state_of(p));
            kamak_json_doc *doc = NULL;
            st = kamak_json_partial_finish(p, &doc, NULL);
            ASSERT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
            kamak_json_doc_free(doc);
            reached_end = t.failures == 0;
        }
        kamak_json_partial_free(p);
        ASSERT_EQ(0L, t.live);
    }
}
