/* SPDX-License-Identifier: Apache-2.0 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"
#include "kamak/kamak.h"
#include "spec_examples.h"
#include "test_alloc.h"
#include "utest.h"

static kamak_status parse_lim(const char *s, const kamak_json_limits *lim, kamak_json_doc **doc)
{
    return kamak_json_parse(s, strlen(s), lim, NULL, doc, NULL);
}

static kamak_status parse_status(const char *s)
{
    kamak_json_doc *doc = NULL;
    kamak_status st = parse_lim(s, NULL, &doc);
    kamak_json_doc_free(doc);
    return st;
}

UTEST(json, parse_and_access)
{
    const char *text = "{\"id\":42,\"neg\":-7,\"pi\":3.25,\"ok\":true,\"name\":\"caf\\u00e9\","
                       "\"nul\":null,\"list\":[1,\"two\",[3]],\"obj\":{\"k\":\"v\"}}";
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_parse(text, strlen(text), NULL, NULL, &doc, &err));
    const kamak_json *root = kamak_json_doc_root(doc);
    ASSERT_EQ(KAMAK_JSON_OBJECT, kamak_json_type_of(root));
    ASSERT_EQ((size_t)8, kamak_json_size(root));

    int64_t i;
    ASSERT_EQ(KAMAK_OK, kamak_json_get_int64(kamak_json_obj_get(root, KAMAK_STR("id")), &i));
    ASSERT_EQ((int64_t)42, i);
    ASSERT_EQ(KAMAK_OK, kamak_json_get_int64(kamak_json_obj_get(root, KAMAK_STR("neg")), &i));
    ASSERT_EQ((int64_t)-7, i);

    const kamak_json *pi = kamak_json_obj_get(root, KAMAK_STR("pi"));
    ASSERT_FALSE(kamak_json_is_integer(pi));
    ASSERT_EQ(KAMAK_ERR_TYPE_MISMATCH, kamak_json_get_int64(pi, &i));
    double d;
    ASSERT_EQ(KAMAK_OK, kamak_json_get_double(pi, &d));
    ASSERT_TRUE(d == 3.25);

    bool b;
    ASSERT_EQ(KAMAK_OK, kamak_json_get_bool(kamak_json_obj_get(root, KAMAK_STR("ok")), &b));
    ASSERT_TRUE(b);

    kamak_str s;
    ASSERT_EQ(KAMAK_OK, kamak_json_get_string(kamak_json_obj_get(root, KAMAK_STR("name")), &s));
    ASSERT_TRUE(kamak_str_eq(s, KAMAK_STR("caf\xC3\xA9")));
    ASSERT_EQ('\0', s.ptr[s.len]);

    ASSERT_EQ(KAMAK_JSON_NULL, kamak_json_type_of(kamak_json_obj_get(root, KAMAK_STR("nul"))));
    ASSERT_TRUE(kamak_json_obj_get(root, KAMAK_STR("missing")) == NULL);
    ASSERT_EQ(KAMAK_JSON_INVALID, kamak_json_type_of(NULL));
    ASSERT_EQ(KAMAK_ERR_TYPE_MISMATCH, kamak_json_get_string(root, &s));

    const kamak_json *list = kamak_json_obj_get(root, KAMAK_STR("list"));
    ASSERT_EQ((size_t)3, kamak_json_size(list));
    ASSERT_EQ(KAMAK_JSON_ARRAY, kamak_json_type_of(kamak_json_arr_get(list, 2)));
    ASSERT_TRUE(kamak_json_arr_get(list, 3) == NULL);
    ASSERT_TRUE(kamak_json_obj_get(list, KAMAK_STR("x")) == NULL);

    kamak_json_iter it;
    ASSERT_TRUE(kamak_json_arr_iter_init(list, &it));
    int count = 0;
    while (kamak_json_arr_iter_next(&it) != NULL) {
        count++;
    }
    ASSERT_EQ(3, count);
    ASSERT_FALSE(kamak_json_arr_iter_init(root, &it));

    ASSERT_TRUE(kamak_json_obj_iter_init(root, &it));
    kamak_str key;
    const kamak_json *v = kamak_json_obj_iter_next(&it, &key);
    ASSERT_TRUE(v != NULL);
    ASSERT_TRUE(kamak_str_eq(key, KAMAK_STR("id")));
    count = 1;
    while (kamak_json_obj_iter_next(&it, &key) != NULL) {
        count++;
    }
    ASSERT_EQ(8, count);
    ASSERT_TRUE(kamak_str_eq(key, KAMAK_STR("obj")));

    kamak_json_doc_free(doc);
    kamak_json_doc_free(NULL);
}

UTEST(json, integer_ranges)
{
    kamak_json_doc *doc = NULL;
    int64_t i;
    ASSERT_EQ(KAMAK_OK, parse_lim("[9223372036854775807,-9223372036854775808,9223372036854775808,"
                                  "18446744073709551616,1.0,1e2]",
                                  NULL, &doc));
    const kamak_json *a = kamak_json_doc_root(doc);
    ASSERT_EQ(KAMAK_OK, kamak_json_get_int64(kamak_json_arr_get(a, 0), &i));
    ASSERT_EQ(INT64_MAX, i);
    ASSERT_EQ(KAMAK_OK, kamak_json_get_int64(kamak_json_arr_get(a, 1), &i));
    ASSERT_EQ(INT64_MIN, i);
    ASSERT_EQ(KAMAK_ERR_OUT_OF_RANGE, kamak_json_get_int64(kamak_json_arr_get(a, 2), &i));
    ASSERT_FALSE(kamak_json_is_integer(kamak_json_arr_get(a, 3))); /* beyond uint64: real */
    ASSERT_FALSE(kamak_json_is_integer(kamak_json_arr_get(a, 4)));
    ASSERT_FALSE(kamak_json_is_integer(kamak_json_arr_get(a, 5)));
    kamak_json_doc_free(doc);
}

UTEST(json, strictness)
{
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[1,]"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("{\"a\":1,}"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[1] // c"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("/* c */ [1]"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[NaN]"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[Infinity]"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("['a']"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[01]"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("{} {}"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[1] x"));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("   "));
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("\xEF\xBB\xBF{}")); /* BOM */
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[\"\\ud800\"]"));  /* unpaired high surrogate */
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[\"\\udc00\"]"));  /* unpaired low surrogate */
    ASSERT_EQ(KAMAK_ERR_PARSE, parse_status("[\"a\x01\"]"));    /* raw control character */
    ASSERT_EQ(KAMAK_ERR_INVALID_UTF8, parse_status("[\"\xC0\x80\"]"));
    ASSERT_EQ(KAMAK_OK, parse_status("[\"\\ud83d\\ude00\"]")); /* valid pair */
    ASSERT_EQ(KAMAK_OK, parse_status(" \t\r\n[1] \n"));

    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak_json_parse("", 0, NULL, NULL, &doc, NULL));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_parse(NULL, 3, NULL, NULL, &doc, NULL));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_parse("[]", 2, NULL, NULL, NULL, NULL));
}

UTEST(json, embedded_nul_in_string)
{
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_OK, parse_lim("[\"a\\u0000b\"]", NULL, &doc));
    kamak_str s;
    ASSERT_EQ(KAMAK_OK, kamak_json_get_string(kamak_json_arr_get(kamak_json_doc_root(doc), 0), &s));
    ASSERT_EQ((size_t)3, s.len);
    ASSERT_EQ(0, memcmp(s.ptr, "a\0b", 3));
    kamak_json_doc_free(doc);
}

static char *nested(int depth, const char *inner)
{
    size_t n = (size_t)depth * 2 + strlen(inner) + 1;
    char *s = malloc(n);
    size_t o = 0;
    for (int i = 0; i < depth; i++) {
        s[o++] = '[';
    }
    memcpy(s + o, inner, strlen(inner));
    o += strlen(inner);
    for (int i = 0; i < depth; i++) {
        s[o++] = ']';
    }
    s[o] = '\0';
    return s;
}

UTEST(json, depth_limit)
{
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_json_doc *doc = NULL;
    char *ok = nested(64, "");
    ASSERT_EQ(KAMAK_OK, kamak_json_parse(ok, strlen(ok), NULL, NULL, &doc, &err));
    kamak_json_doc_free(doc);
    free(ok);

    char *deep = nested(65, "");
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED,
              kamak_json_parse(deep, strlen(deep), NULL, NULL, &doc, &err));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, err.status);
    ASSERT_EQ((size_t)64, err.offset);
    ASSERT_TRUE(doc == NULL);
    free(deep);

    /* Brackets inside strings do not count, including after escaped quotes. */
    char *str = nested(60, "\"[[[[[[[[[[\\\"[[[[[[[[[[\"");
    ASSERT_EQ(KAMAK_OK, kamak_json_parse(str, strlen(str), NULL, NULL, &doc, &err));
    kamak_json_doc_free(doc);
    free(str);

    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_depth = 1;
    ASSERT_EQ(KAMAK_OK, parse_lim("[1]", &lim, &doc));
    kamak_json_doc_free(doc);
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, parse_lim("[[]]", &lim, &doc));
}

UTEST(json, duplicate_keys)
{
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, parse_status("{\"a\":1,\"a\":2}"));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, parse_status("{\"x\":{\"b\":1,\"c\":2,\"b\":3}}"));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY,
              parse_status("[{\"\\u0061\":1,\"a\":2}]")); /* after unescaping */
    ASSERT_EQ(KAMAK_OK, parse_status("{\"a\":1,\"A\":2,\"ab\":3}"));

    /* Larger objects take the sort-based path. */
    char big[512] = "{";
    for (int i = 0; i < 20; i++) {
        char member[32];
        snprintf(member, sizeof member, "%s\"k%d\":%d", i ? "," : "", i, i);
        ASSERT_LT(strlen(big) + strlen(member) + 1, sizeof big);
        strcat(big, member);
    }
    strcat(big, "}");
    ASSERT_EQ(KAMAK_OK, parse_status(big));
    big[strlen(big) - 1] = '\0';
    strcat(big, ",\"k7\":0}");
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, parse_status(big));

    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.allow_duplicate_keys = true;
    ASSERT_EQ(KAMAK_OK, parse_lim("{\"a\":1,\"a\":2}", &lim, &doc));
    int64_t v;
    ASSERT_EQ(KAMAK_OK, kamak_json_get_int64(
                            kamak_json_obj_get(kamak_json_doc_root(doc), KAMAK_STR("a")), &v));
    ASSERT_EQ((int64_t)1, v); /* first wins */
    kamak_json_doc_free(doc);
}

UTEST(json, size_limits)
{
    kamak_json_doc *doc = NULL;
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_string_bytes = 4;
    ASSERT_EQ(KAMAK_OK, parse_lim("[\"abcd\"]", &lim, &doc));
    kamak_json_doc_free(doc);
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, parse_lim("[\"abcde\"]", &lim, &doc));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, parse_lim("{\"abcde\":1}", &lim, &doc)); /* keys too */

    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.max_container_items = 2;
    ASSERT_EQ(KAMAK_OK, parse_lim("[[1,2],{\"a\":1,\"b\":2}]", &lim, &doc));
    kamak_json_doc_free(doc);
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, parse_lim("[[1,2,3]]", &lim, &doc));
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, parse_lim("[{\"a\":1,\"b\":2,\"c\":3}]", &lim, &doc));

    lim = (kamak_json_limits)KAMAK_JSON_LIMITS_INIT;
    lim.max_input_bytes = 3;
    ASSERT_EQ(KAMAK_OK, parse_lim("[1]", &lim, &doc));
    kamak_json_doc_free(doc);
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, parse_lim("[12]", &lim, &doc));
}

UTEST(json, limits_struct_versioning)
{
    kamak_json_doc *doc = NULL;
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.struct_size = 2;
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, parse_lim("[]", &lim, &doc));
    lim.struct_size = (uint32_t)sizeof lim + 8;
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, parse_lim("[]", &lim, &doc));
    /* An older caller that only knew struct_size and max_depth: the rest default. */
    lim.struct_size = (uint32_t)(offsetof(kamak_json_limits, max_depth) + sizeof(uint32_t));
    lim.max_depth = 1;
    lim.max_input_bytes = 1; /* ignored: beyond struct_size */
    ASSERT_EQ(KAMAK_OK, parse_lim("[1,2]", &lim, &doc));
    kamak_json_doc_free(doc);
    ASSERT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, parse_lim("[[1]]", &lim, &doc));
}

/* A limit of 0 is its default. */
UTEST(json, zero_limits_are_the_defaults)
{
    const struct {
        const kamak_json_limits lim;
    } cases[] = {
        {KAMAK_JSON_LIMITS_INIT},
        {{.struct_size = (uint32_t)sizeof(kamak_json_limits), .max_depth = 64}},
        {{.struct_size = (uint32_t)sizeof(uint32_t)}}, /* only struct_size: nothing else is read */
    };
    size_t string_max = (size_t)1024 * 1024;
    size_t input_max = 4 * string_max;
    size_t items_max = 100000;
    char *buf = malloc(input_max + 1);
    ASSERT_TRUE(buf != NULL);
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(cases); i++) {
        const kamak_json_limits *lim = &cases[i].lim;
        kamak_json_doc *doc = NULL;
        for (size_t over = 0; over < 2; over++) {
            kamak_status want = over ? KAMAK_ERR_LIMIT_EXCEEDED : KAMAK_OK;
            size_t depth = 64 + over;
            memset(buf, '[', depth);
            memset(buf + depth, ']', depth);
            EXPECT_EQ(want, kamak_json_parse(buf, 2 * depth, lim, NULL, &doc, NULL));
            kamak_json_doc_free(doc);
            size_t len = string_max + over;
            memset(buf, 'a', len + 2);
            buf[0] = buf[len + 1] = '"';
            EXPECT_EQ(want, kamak_json_parse(buf, len + 2, lim, NULL, &doc, NULL));
            kamak_json_doc_free(doc);
            size_t items = items_max + over;
            buf[0] = '[';
            for (size_t k = 0; k < items; k++) {
                buf[1 + 2 * k] = '1';
                buf[2 + 2 * k] = k + 1 < items ? ',' : ']';
            }
            EXPECT_EQ(want, kamak_json_parse(buf, 1 + 2 * items, lim, NULL, &doc, NULL));
            kamak_json_doc_free(doc);
            memset(buf, ' ', input_max + over);
            buf[0] = '1';
            EXPECT_EQ(want, kamak_json_parse(buf, input_max + over, lim, NULL, &doc, NULL));
            kamak_json_doc_free(doc);
        }
    }
    free(buf);
}

/* A kamak_json_error that was not initialized is refused and not written to. */
UTEST(json, error_struct_versioning)
{
    struct {
        kamak_json_error err;
        unsigned char after[16];
    } box;
    kamak_json_doc *doc = NULL;
    kamak_json_partial *p = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_create(NULL, NULL, &p));
    ASSERT_EQ(KAMAK_OK, kamak_json_partial_append(p, "x", 1));
    static const uint32_t small[] = {0, 3, (uint32_t)offsetof(kamak_json_error, message),
                                     (uint32_t)offsetof(kamak_json_error, message) + 95};
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(small); i++) {
        memset(&box, 0xAB, sizeof box);
        box.err.struct_size = small[i];
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
                  kamak_json_parse("{}", 2, NULL, NULL, &doc, &box.err));
        EXPECT_TRUE(doc == NULL);
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_finish(p, &doc, &box.err));
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_partial_finish(NULL, &doc, &box.err));
        kamak_json_partial_error(p, &box.err);
        const unsigned char *bytes = (const unsigned char *)&box;
        for (size_t k = sizeof(uint32_t); k < sizeof box; k++) {
            ASSERT_EQ(0xAB, bytes[k]);
        }
    }
    /* A newer caller's longer struct: the members known here are filled in. */
    memset(&box, 0xAB, sizeof box);
    box.err.struct_size = (uint32_t)sizeof box;
    EXPECT_EQ(KAMAK_ERR_PARSE, kamak_json_parse("{", 1, NULL, NULL, &doc, &box.err));
    EXPECT_EQ(KAMAK_ERR_PARSE, box.err.status);
    EXPECT_NE('\0', box.err.message[0]);
    EXPECT_EQ(sizeof box, (size_t)box.err.struct_size);
    for (size_t k = 0; k < sizeof box.after; k++) {
        ASSERT_EQ(0xAB, box.after[k]);
    }
    kamak_json_partial_free(p);
}

UTEST(json, error_details)
{
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak_json_parse("[1,,2]", 6, NULL, NULL, &doc, &err));
    ASSERT_EQ(KAMAK_ERR_PARSE, err.status);
    ASSERT_EQ((size_t)3, err.offset);
    ASSERT_GT(strlen(err.message), (size_t)0);
}

static size_t error_offset(const char *text, const kamak_json_limits *lim, kamak_status want)
{
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_json_doc *doc = NULL;
    kamak_status st = kamak_json_parse(text, strlen(text), lim, NULL, &doc, &err);
    kamak_json_doc_free(doc);
    return st == want && err.status == want ? err.offset : SIZE_MAX;
}

UTEST(json, error_offsets)
{
    EXPECT_EQ((size_t)8, error_offset("[\"ok\", \"\xff\"]", NULL, KAMAK_ERR_INVALID_UTF8));
    EXPECT_EQ((size_t)12, error_offset("[\"01234567ab\xC3\"]", NULL, KAMAK_ERR_INVALID_UTF8));
    /* The object with the repeated name, after values of every kind. */
    EXPECT_EQ(
        (size_t)43,
        error_offset("{\"a\\\"[\":[1.5e3,true , null],\"b\" : \"]\", \"c\":{\"x\":1,\"x\":2}}",
                     NULL, KAMAK_ERR_DUPLICATE_KEY));
    EXPECT_EQ((size_t)0, error_offset("{\"x\":1,\"x\":2}", NULL, KAMAK_ERR_DUPLICATE_KEY));
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_string_bytes = 3;
    EXPECT_EQ((size_t)8, error_offset("{\"a\": [ \"four\"]}", &lim, KAMAK_ERR_LIMIT_EXCEEDED));
    EXPECT_EQ((size_t)8, error_offset("{\"a\":1, \"four\":1}", &lim, KAMAK_ERR_LIMIT_EXCEEDED));
    lim.max_container_items = 2;
    EXPECT_EQ((size_t)4, error_offset("[1, [1,2,3]]", &lim, KAMAK_ERR_LIMIT_EXCEEDED));
}

UTEST(json, duplicate_keys_among_many)
{
    /* More than eight members are sorted to find duplicates. */
    char text[512];
    size_t n = 0;
    text[n++] = '{';
    for (int i = 0; i < 40 && n < sizeof text; i++) {
        n += (size_t)snprintf(text + n, sizeof text - n, "\"k%d\":%d,", (i * 7) % 40, i);
    }
    ASSERT_LT(n + 9, sizeof text); /* room for what follows */
    memcpy(text + n - 1, "}", 2);
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_OK, parse_lim(text, NULL, &doc));
    kamak_json_doc_free(doc);
    memcpy(text + n - 1, ",\"k13\":0}", 10);
    EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, parse_lim(text, NULL, &doc));
}

UTEST(json, a_value_is_placed_once)
{
    kamak_json_builder *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_mut *arr = kamak_json_mut_array(b);
    kamak_json_mut *x = kamak_json_mut_int64(b, 1);
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_arr_push(b, arr, x));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_arr_push(b, arr, kamak_json_mut_int64(b, 2)));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_mut_arr_push(b, arr, x));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_builder_status(b));
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_mut *obj = kamak_json_mut_parse(b, KAMAK_STR("{\"a\":{\"b\":1}}"), NULL);
    kamak_json_mut *inner = kamak_json_mut_obj_get(obj, KAMAK_STR("a"));
    ASSERT_TRUE(inner != NULL);
    EXPECT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, obj, KAMAK_STR("a"), inner)); /* where it is */
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_mut_obj_put(b, obj, KAMAK_STR("c"), inner));
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    arr = kamak_json_mut_array(b);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_mut_arr_push(b, arr, arr));
    kamak_json_builder_free(b);
}

UTEST(json, equal_and_write)
{
    kamak_json_doc *a = NULL;
    kamak_json_doc *b = NULL;
    ASSERT_EQ(KAMAK_OK,
              parse_lim("{ \"a\" : [1, 2.5, \"x\\ny\"], \"b\": {\"c\": null} }", NULL, &a));
    ASSERT_EQ(KAMAK_OK, parse_lim("{\"b\":{\"c\":null},\"a\":[1,2.5,\"x\\ny\"]}", NULL, &b));
    ASSERT_TRUE(kamak_json_equal(kamak_json_doc_root(a), kamak_json_doc_root(b)));

    char *out = NULL;
    size_t len = 0;
    ASSERT_EQ(KAMAK_OK, kamak_json_write(kamak_json_doc_root(a), NULL, &out, &len));
    ASSERT_STREQ("{\"a\":[1,2.5,\"x\\ny\"],\"b\":{\"c\":null}}", out);
    ASSERT_EQ(strlen(out), len);
    ASSERT_TRUE(strchr(out, '\n') == NULL);
    kamak_free(NULL, out);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_write(NULL, NULL, &out, &len));
    EXPECT_TRUE(out == NULL); /* safe to free */

    ASSERT_FALSE(kamak_json_equal(kamak_json_doc_root(a),
                                  kamak_json_obj_get(kamak_json_doc_root(a), KAMAK_STR("a"))));
    ASSERT_TRUE(kamak_json_equal(NULL, NULL));
    ASSERT_FALSE(kamak_json_equal(kamak_json_doc_root(a), NULL));
    kamak_json_doc_free(a);
    kamak_json_doc_free(b);
}

UTEST(json, builder)
{
    kamak_json_builder *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_mut *root = kamak_json_mut_object(b);
    kamak_json_mut *arr = kamak_json_mut_array(b);
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_arr_push(b, arr, kamak_json_mut_int64(b, -1)));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_arr_push(b, arr, kamak_json_mut_double(b, 0.5)));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_arr_push(b, arr, kamak_json_mut_bool(b, false)));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_arr_push(b, arr, kamak_json_mut_null(b)));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, root, KAMAK_STR("jsonrpc"),
                                               kamak_json_mut_string(b, KAMAK_STR("2.0"))));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, root, KAMAK_STR("list"), arr));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(
                            b, root, KAMAK_STR("schema"),
                            kamak_json_mut_parse(b, KAMAK_STR("{\"type\":\"object\"}"), NULL)));
    /* Put replaces an existing member. */
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, root, KAMAK_STR("jsonrpc"),
                                               kamak_json_mut_string(b, KAMAK_STR("2.0"))));
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_status(b));

    char *out = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_write(b, root, NULL, &out, NULL));
    kamak_json_doc *doc = NULL;
    kamak_json_doc *want = NULL;
    ASSERT_EQ(KAMAK_OK, parse_lim(out, NULL, &doc));
    ASSERT_EQ(KAMAK_OK, parse_lim("{\"list\":[-1,0.5,false,null],\"schema\":{\"type\":\"object\"},"
                                  "\"jsonrpc\":\"2.0\"}",
                                  NULL, &want));
    ASSERT_TRUE(kamak_json_equal(kamak_json_doc_root(doc), kamak_json_doc_root(want)));
    ASSERT_EQ((size_t)3, kamak_json_size(kamak_json_doc_root(doc)));
    kamak_free(NULL, out);

    /* Deep copy of an immutable value. */
    kamak_json_mut *copy = kamak_json_mut_copy(b, kamak_json_doc_root(want));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_write(b, copy, NULL, &out, NULL));
    kamak_free(NULL, out);

    kamak_json_doc_free(doc);
    kamak_json_doc_free(want);
    kamak_json_builder_free(b);
}

UTEST(json, builder_sticky_errors)
{
    kamak_json_builder *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_mut *root = kamak_json_mut_object(b);
    kamak_str bad = {"\xFF", 1};
    ASSERT_TRUE(kamak_json_mut_string(b, bad) == NULL);
    ASSERT_EQ(KAMAK_ERR_INVALID_UTF8, kamak_json_builder_status(b));
    /* Later operations report the first error and do nothing. */
    ASSERT_TRUE(kamak_json_mut_int64(b, 1) == NULL);
    ASSERT_EQ(KAMAK_ERR_INVALID_UTF8, kamak_json_mut_obj_put(b, root, KAMAK_STR("k"), NULL));
    char *out = NULL;
    ASSERT_EQ(KAMAK_ERR_INVALID_UTF8, kamak_json_mut_write(b, root, NULL, &out, NULL));
    ASSERT_TRUE(out == NULL);
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    ASSERT_TRUE(kamak_json_mut_double(b, NAN) == NULL);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_builder_status(b));
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    ASSERT_TRUE(kamak_json_mut_double(b, INFINITY) == NULL);
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_mut *arr = kamak_json_mut_array(b);
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_json_mut_obj_put(b, arr, KAMAK_STR("k"), kamak_json_mut_null(b)));
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    ASSERT_TRUE(kamak_json_mut_parse(b, KAMAK_STR("{bad"), NULL) == NULL);
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak_json_builder_status(b));
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_builder_status(NULL));
    kamak_json_builder_free(NULL);
}

/* Every allocation failure point must be reported cleanly and leak nothing. */
UTEST(json, out_of_memory_sweep_parse)
{
    const char *text = "{\"a\":[1,2,3,{\"b\":\"ccccccccccccccccccccccccccccccc\"}],"
                       "\"k0\":0,\"k1\":1,\"k2\":2,\"k3\":3,\"k4\":4,\"k5\":5,\"k6\":6,\"k7\":7,"
                       "\"k8\":8,\"k9\":9}";
    for (long n = 0;; n++) {
        test_alloc t;
        test_alloc_init(&t, n);
        kamak_json_doc *doc = NULL;
        kamak_status st = kamak_json_parse(text, strlen(text), NULL, &t.base, &doc, NULL);
        if (st == KAMAK_OK) {
            char *out = NULL;
            kamak_status wst = kamak_json_write(kamak_json_doc_root(doc), &t.base, &out, NULL);
            ASSERT_TRUE(wst == KAMAK_OK || wst == KAMAK_ERR_NO_MEMORY);
            kamak_free(&t.base, out);
            kamak_json_doc_free(doc);
            ASSERT_EQ(0L, t.live);
            if (t.failures == 0) {
                break;
            }
            continue;
        }
        ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st);
        ASSERT_TRUE(doc == NULL);
        ASSERT_EQ(0L, t.live);
        ASSERT_LT(n, 1000L);
    }
}

UTEST(json, out_of_memory_sweep_build)
{
    for (long n = 0;; n++) {
        test_alloc t;
        test_alloc_init(&t, n);
        kamak_json_builder *b = NULL;
        kamak_status st = kamak_json_builder_create(&t.base, &b);
        if (st != KAMAK_OK) {
            ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st);
            ASSERT_EQ(0L, t.live);
            continue;
        }
        kamak_json_mut *root = kamak_json_mut_object(b);
        for (int i = 0; i < 50; i++) {
            char key[16];
            snprintf(key, sizeof key, "key%d", i);
            kamak_status put =
                kamak_json_mut_obj_put(b, root, kamak_str_from_cstr(key),
                                       kamak_json_mut_string(b, KAMAK_STR("some value text")));
            ASSERT_TRUE(put == KAMAK_OK || put == KAMAK_ERR_NO_MEMORY);
        }
        char *out = NULL;
        st = kamak_json_mut_write(b, root, &t.base, &out, NULL);
        ASSERT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
        kamak_free(&t.base, out);
        kamak_json_builder_free(b);
        ASSERT_EQ(0L, t.live);
        if (st == KAMAK_OK && t.failures == 0) {
            break;
        }
        ASSERT_LT(n, 1000L);
    }
}

static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    *len = got;
    return buf;
}

/* The official schema examples parse, serialise and re-parse to an equal value. */
UTEST(json, spec_examples_roundtrip)
{
    ASSERT_GT(KAMAK_SPEC_EXAMPLE_COUNT, (size_t)100);
    for (size_t i = 0; i < KAMAK_SPEC_EXAMPLE_COUNT; i++) {
        size_t len = 0;
        char *text = read_file(kamak_spec_examples[i], &len);
        ASSERT_TRUE(text != NULL);
        kamak_json_doc *doc = NULL;
        kamak_json_error err = KAMAK_JSON_ERROR_INIT;
        kamak_status st = kamak_json_parse(text, len, NULL, NULL, &doc, &err);
        if (st != KAMAK_OK) {
            printf("%s: %s at %zu\n", kamak_spec_examples[i], err.message, err.offset);
        }
        ASSERT_EQ(KAMAK_OK, st);
        char *out = NULL;
        size_t out_len = 0;
        ASSERT_EQ(KAMAK_OK, kamak_json_write(kamak_json_doc_root(doc), NULL, &out, &out_len));
        ASSERT_TRUE(memchr(out, '\n', out_len) == NULL);
        kamak_json_doc *again = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_json_parse(out, out_len, NULL, NULL, &again, NULL));
        ASSERT_TRUE(kamak_json_equal(kamak_json_doc_root(doc), kamak_json_doc_root(again)));
        kamak_json_doc_free(again);
        kamak_free(NULL, out);
        kamak_json_doc_free(doc);
        free(text);
    }
}

/* Writes v of b into a NUL-terminated heap string (NULL on failure). */
static char *mut_text(kamak_json_builder *b, const kamak_json_mut *v)
{
    char *out = NULL;
    return kamak_json_mut_write(b, v, NULL, &out, NULL) == KAMAK_OK ? out : NULL;
}

UTEST(json, raw_values_keep_their_bytes)
{
    kamak_json_builder *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    /* Interior whitespace (CR/LF included), non-default escapes and number spellings stay. */
    static const char input[] = "{ \"path\" :\r\n \"a\\/b\", \"name\":\"caf\\u00e9\",\"n\":1E2 }";
    kamak_json_mut *msgs = kamak_json_mut_array(b);
    kamak_json_mut *msg = kamak_json_mut_object(b);
    kamak_json_mut *content = kamak_json_mut_array(b);
    kamak_json_mut *block = kamak_json_mut_object(b);
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, block, KAMAK_STR("type"),
                                               kamak_json_mut_string(b, KAMAK_STR("tool_use"))));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(
                            b, block, KAMAK_STR("input"),
                            kamak_json_mut_raw(b, (kamak_str){input, sizeof input - 1}, NULL)));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_arr_push(b, content, block));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, msg, KAMAK_STR("content"), content));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_arr_push(b, msgs, msg));
    ASSERT_EQ(KAMAK_OK,
              kamak_json_mut_arr_push(b, msgs, kamak_json_mut_raw(b, KAMAK_STR(" 7 "), NULL)));
    char *out = mut_text(b, msgs);
    ASSERT_TRUE(out != NULL);
    ASSERT_STREQ("[{\"content\":[{\"type\":\"tool_use\",\"input\":"
                 "{ \"path\" :\r\n \"a\\/b\", \"name\":\"caf\\u00e9\",\"n\":1E2 }}]}, 7 ]",
                 out);
    /* The output is still valid JSON with the value the text holds. */
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_OK, parse_lim(out, NULL, &doc));
    const kamak_json *in = kamak_json_obj_get(
        kamak_json_arr_get(kamak_json_obj_get(kamak_json_arr_get(kamak_json_doc_root(doc), 0),
                                              KAMAK_STR("content")),
                           0),
        KAMAK_STR("input"));
    kamak_str s;
    ASSERT_EQ(KAMAK_OK, kamak_json_get_string(kamak_json_obj_get(in, KAMAK_STR("path")), &s));
    ASSERT_TRUE(kamak_str_eq(s, KAMAK_STR("a/b")));
    kamak_json_doc_free(doc);
    kamak_free(NULL, out);
    kamak_json_builder_free(b);
}

UTEST(json, raw_values_are_sealed)
{
    kamak_json_builder *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    static const struct {
        const char *text;
        kamak_json_type type;
    } kinds[] = {{"null", KAMAK_JSON_NULL},         {" true", KAMAK_JSON_BOOL},
                 {"\nfalse", KAMAK_JSON_BOOL},      {"-0.5", KAMAK_JSON_NUMBER},
                 {"\t\"s\"", KAMAK_JSON_STRING},    {"\r[1]", KAMAK_JSON_ARRAY},
                 {" {\"k\":1} ", KAMAK_JSON_OBJECT}};
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        kamak_json_mut *v = kamak_json_mut_raw(b, kamak_str_from_cstr(kinds[i].text), NULL);
        ASSERT_TRUE(v != NULL);
        EXPECT_EQ(kinds[i].type, kamak_json_mut_type_of(v));
    }
    kamak_json_mut *obj = kamak_json_mut_raw(b, KAMAK_STR("{\"k\":1}"), NULL);
    kamak_json_mut *str = kamak_json_mut_raw(b, KAMAK_STR("\"s\""), NULL);
    EXPECT_TRUE(kamak_json_mut_obj_get(obj, KAMAK_STR("k")) == NULL);
    kamak_str s;
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, kamak_json_mut_get_string(str, &s));
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_status(b));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_json_mut_obj_put(b, obj, KAMAK_STR("x"), kamak_json_mut_null(b)));
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_mut *arr = kamak_json_mut_raw(b, KAMAK_STR("[]"), NULL);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_mut_arr_push(b, arr, kamak_json_mut_null(b)));
    kamak_json_builder_free(b);
}

UTEST(json, raw_values_are_checked)
{
    kamak_json_limits small = KAMAK_JSON_LIMITS_INIT;
    small.max_input_bytes = 4;
    kamak_json_limits dup = KAMAK_JSON_LIMITS_INIT;
    dup.allow_duplicate_keys = true;
    kamak_json_limits bad_size = KAMAK_JSON_LIMITS_INIT;
    bad_size.struct_size = 1;
    static const kamak_str invalid_utf8 = {"\"\xFF\"", 3};
    const struct {
        kamak_str text;
        const kamak_json_limits *limits;
        kamak_status want;
    } cases[] = {
        {KAMAK_STR("{\"a\":1"), NULL, KAMAK_ERR_PARSE},
        {KAMAK_STR("1 2"), NULL, KAMAK_ERR_PARSE},
        {KAMAK_STR("  "), NULL, KAMAK_ERR_PARSE},
        {{NULL, 0}, NULL, KAMAK_ERR_PARSE},
        {{NULL, 3}, NULL, KAMAK_ERR_INVALID_ARGUMENT},
        {invalid_utf8, NULL, KAMAK_ERR_INVALID_UTF8},
        {KAMAK_STR("[1,2,3]"), &small, KAMAK_ERR_LIMIT_EXCEEDED},
        {KAMAK_STR("{\"a\":1,\"a\":2}"), NULL, KAMAK_ERR_DUPLICATE_KEY},
        {KAMAK_STR("{\"a\":1,\"a\":2}"), &dup, KAMAK_OK},
        {KAMAK_STR("1"), &bad_size, KAMAK_ERR_INVALID_ARGUMENT},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        kamak_json_builder *b = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
        kamak_json_mut *v = kamak_json_mut_raw(b, cases[i].text, cases[i].limits);
        EXPECT_EQ(cases[i].want, kamak_json_builder_status(b));
        EXPECT_EQ(cases[i].want == KAMAK_OK, v != NULL);
        /* Sticky: once failed, raw values are not created either. */
        if (cases[i].want != KAMAK_OK) {
            EXPECT_TRUE(kamak_json_mut_raw(b, KAMAK_STR("1"), NULL) == NULL);
            EXPECT_TRUE(kamak_json_mut_parse(b, KAMAK_STR("1"), NULL) == NULL);
        }
        kamak_json_builder_free(b);
    }
    EXPECT_TRUE(kamak_json_mut_raw(NULL, KAMAK_STR("1"), NULL) == NULL);
    EXPECT_TRUE(kamak_json_mut_parse(NULL, KAMAK_STR("1"), NULL) == NULL);
}

UTEST(json, parse_ex_applies_its_limits)
{
    kamak_json_builder *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_limits small = KAMAK_JSON_LIMITS_INIT;
    small.max_string_bytes = 2;
    EXPECT_TRUE(kamak_json_mut_parse(b, KAMAK_STR("\"abc\""), &small) == NULL);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_json_builder_status(b));
    kamak_json_builder_free(b);

    /* Larger than the default 4 MiB document limit. */
    size_t n = (size_t)5 * 1024 * 1024;
    char *big = malloc(n);
    ASSERT_TRUE(big != NULL);
    memset(big, ' ', n);
    big[0] = '[';
    big[n - 1] = ']';
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    EXPECT_TRUE(kamak_json_mut_parse(b, (kamak_str){big, n}, NULL) == NULL);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak_json_builder_status(b));
    kamak_json_builder_free(b);
    kamak_json_limits large = KAMAK_JSON_LIMITS_INIT;
    large.max_input_bytes = n;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_mut *v = kamak_json_mut_parse(b, (kamak_str){big, n}, &large);
    EXPECT_EQ(KAMAK_JSON_ARRAY, kamak_json_mut_type_of(v));
    char *out = mut_text(b, v);
    EXPECT_STREQ("[]", out);
    kamak_free(NULL, out);
    kamak_json_builder_free(b);
    free(big);
}

/* The output rules json.h promises, pinned so that a backend change cannot drift silently. */
UTEST(json, output_is_pinned)
{
    static const struct {
        const char *in;
        const char *out;
    } golden[] = {
        {"[1.0,1e2,1E+30,-0.0,0.1,1.5e-7,5e-324,1.7976931348623157e308,1e21,1e20,123.456]",
         "[1.0,100.0,1e30,-0.0,0.1,1.5e-7,5e-324,1.7976931348623157e308,1e21,"
         "100000000000000000000.0,123.456]"},
        {"[-9223372036854775808,18446744073709551615,123456789012345678901234567890,0,-1]",
         "[-9223372036854775808,18446744073709551615,1.2345678901234568e29,0,-1]"},
        {"[\"a\\/b\",\"\\u00e9\",\"\\u2028\",\"\\u007f\",\"\\ud83d\\ude00\"]",
         "[\"a/b\",\"\xC3\xA9\",\"\xE2\x80\xA8\",\"\x7F\",\"\xF0\x9F\x98\x80\"]"},
        {"[\"\\u0000\\u0001\\u001F\\b\\f\\n\\r\\t\\\"\\\\\"]",
         "[\"\\u0000\\u0001\\u001F\\b\\f\\n\\r\\t\\\"\\\\\"]"},
        {" { \"z\" : 1 , \"a\" : { \"y\" : [ ] , \"b\" : { } } } ",
         "{\"z\":1,\"a\":{\"y\":[],\"b\":{}}}"},
    };
    for (size_t i = 0; i < sizeof golden / sizeof golden[0]; i++) {
        kamak_json_doc *doc = NULL;
        ASSERT_EQ(KAMAK_OK, parse_lim(golden[i].in, NULL, &doc));
        char *out = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_json_write(kamak_json_doc_root(doc), NULL, &out, NULL));
        EXPECT_STREQ(golden[i].out, out);
        kamak_free(NULL, out);

        /* A builder copy writes the same bytes. */
        kamak_json_builder *b = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
        out = mut_text(b, kamak_json_mut_copy(b, kamak_json_doc_root(doc)));
        EXPECT_STREQ(golden[i].out, out);
        kamak_free(NULL, out);
        kamak_json_builder_free(b);
        kamak_json_doc_free(doc);
    }

    /* Built values: insertion order, and a replaced member keeps its place. */
    kamak_json_builder *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    kamak_json_mut *o = kamak_json_mut_object(b);
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, o, KAMAK_STR("b"), kamak_json_mut_int64(b, 1)));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, o, KAMAK_STR("a"), kamak_json_mut_int64(b, 2)));
    ASSERT_EQ(KAMAK_OK, kamak_json_mut_obj_put(b, o, KAMAK_STR("b"), kamak_json_mut_double(b, 3)));
    ASSERT_EQ(KAMAK_OK,
              kamak_json_mut_obj_put(b, o, KAMAK_STR("c"), kamak_json_mut_double(b, 1e300)));
    ASSERT_EQ(KAMAK_OK,
              kamak_json_mut_obj_put(b, o, KAMAK_STR("d"), kamak_json_mut_int64(b, INT64_MIN)));
    char *out = mut_text(b, o);
    EXPECT_STREQ("{\"b\":3.0,\"a\":2,\"c\":1e300,\"d\":-9223372036854775808}", out);
    kamak_free(NULL, out);
    kamak_json_builder_free(b);
}

UTEST(json, out_of_memory_sweep_raw)
{
    for (long n = 0;; n++) {
        test_alloc t;
        test_alloc_init(&t, n);
        kamak_json_builder *b = NULL;
        kamak_status st = kamak_json_builder_create(&t.base, &b);
        if (st != KAMAK_OK) {
            ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st);
            ASSERT_EQ(0L, t.live);
            continue;
        }
        kamak_json_mut *arr = kamak_json_mut_array(b);
        st = kamak_json_mut_arr_push(
            b, arr, kamak_json_mut_raw(b, KAMAK_STR("{\"k\":[1,2,{\"x\":\"yyyyyyyy\"}]}"), NULL));
        ASSERT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
        char *out = NULL;
        if (st == KAMAK_OK) {
            st = kamak_json_mut_write(b, arr, &t.base, &out, NULL);
            ASSERT_TRUE(st == KAMAK_OK || st == KAMAK_ERR_NO_MEMORY);
        }
        if (st == KAMAK_OK) {
            ASSERT_STREQ("[{\"k\":[1,2,{\"x\":\"yyyyyyyy\"}]}]", out);
        }
        kamak_free(&t.base, out);
        kamak_json_builder_free(b);
        ASSERT_EQ(0L, t.live);
        if (st == KAMAK_OK && t.failures == 0) {
            break;
        }
        ASSERT_LT(n, 1000L);
    }
}

/* NULL and values of another type: an error or "nothing", as the header says, and no crash. */
UTEST(json, accessors_take_null_and_other_types)
{
    kamak_json_doc *doc = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_parse("{\"s\":\"x\",\"n\":1}", 15, NULL, NULL, &doc, NULL));
    const kamak_json *root = kamak_json_doc_root(doc);
    const kamak_json *str = kamak_json_obj_get(root, KAMAK_STR("s"));
    const kamak_json *num = kamak_json_obj_get(root, KAMAK_STR("n"));
    bool b;
    int64_t i;
    double d;
    kamak_str t;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_get_bool(num, NULL));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_get_int64(num, NULL));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_get_double(num, NULL));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_get_string(str, NULL));
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, kamak_json_get_bool(num, &b));
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, kamak_json_get_int64(str, &i));
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, kamak_json_get_double(str, &d));
    EXPECT_EQ(KAMAK_ERR_TYPE_MISMATCH, kamak_json_get_string(num, &t));
    kamak_json_iter it;
    EXPECT_FALSE(kamak_json_arr_iter_init(root, &it));
    EXPECT_FALSE(kamak_json_arr_iter_init(root, NULL));
    EXPECT_FALSE(kamak_json_obj_iter_init(root, NULL));
    EXPECT_TRUE(kamak_json_arr_iter_next(NULL) == NULL);
    EXPECT_TRUE(kamak_json_obj_iter_next(NULL, &t) == NULL);
    char *text = NULL;
    size_t len = 0;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_write(NULL, NULL, &text, &len));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_write(root, NULL, NULL, &len));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_builder_create(NULL, NULL));
    kamak_json_doc_free(doc);
}

UTEST(json, builder_types_and_null_arguments)
{
    kamak_json_builder *b = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    EXPECT_EQ(KAMAK_JSON_NULL, kamak_json_mut_type_of(kamak_json_mut_null(b)));
    EXPECT_EQ(KAMAK_JSON_BOOL, kamak_json_mut_type_of(kamak_json_mut_bool(b, true)));
    EXPECT_EQ(KAMAK_JSON_NUMBER, kamak_json_mut_type_of(kamak_json_mut_int64(b, 1)));
    EXPECT_EQ(KAMAK_JSON_NUMBER, kamak_json_mut_type_of(kamak_json_mut_double(b, 1.5)));
    EXPECT_EQ(KAMAK_JSON_STRING, kamak_json_mut_type_of(kamak_json_mut_string(b, KAMAK_STR("x"))));
    EXPECT_EQ(KAMAK_JSON_ARRAY, kamak_json_mut_type_of(kamak_json_mut_array(b)));
    EXPECT_EQ(KAMAK_JSON_OBJECT, kamak_json_mut_type_of(kamak_json_mut_object(b)));
    EXPECT_EQ(KAMAK_JSON_INVALID, kamak_json_mut_type_of(NULL));
    EXPECT_EQ(KAMAK_OK, kamak_json_builder_status(b));

    /* A value that could not be made is an error that sticks: nothing incomplete is written. */
    kamak_json_mut *obj = kamak_json_mut_object(b);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_mut_obj_put(b, obj, KAMAK_STR("k"), NULL));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_builder_status(b));
    EXPECT_TRUE(kamak_json_mut_object(b) == NULL);
    EXPECT_TRUE(kamak_json_mut_null(b) == NULL);
    char *text = NULL;
    size_t len = 0;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_mut_write(b, obj, NULL, &text, &len));
    EXPECT_TRUE(text == NULL);
    kamak_json_builder_free(b);

    ASSERT_EQ(KAMAK_OK, kamak_json_builder_create(NULL, &b));
    obj = kamak_json_mut_object(b);
    EXPECT_EQ(KAMAK_ERR_INVALID_UTF8,
              kamak_json_mut_obj_put(b, obj, (kamak_str){"\xff", 1}, kamak_json_mut_null(b)));
    EXPECT_EQ(KAMAK_ERR_INVALID_UTF8, kamak_json_builder_status(b));
    kamak_json_builder_free(b);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_json_mut_obj_put(NULL, NULL, KAMAK_STR("k"), NULL));
    EXPECT_TRUE(kamak_json_mut_null(NULL) == NULL);
}
