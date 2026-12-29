/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Tests for the JSON Schema validator (kamak/schema.h): the official JSON Schema Test Suite
 * (draft 2020-12), every keyword's messages and edge cases, compile errors, limits, allocation
 * failures, and agreement with the test-only validator (tests/support/schema_check.c) on the
 * vendored MCP schemas and their examples.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kamak/json.h"
#include "kamak/schema.h"
#include "schema_check.h"
#include "spec_examples.h"
#include "test_alloc.h"
#include "utest.h"

#ifndef KAMAK_JSTS_DIR
#  error "KAMAK_JSTS_DIR must name third_party/json-schema-test-suite/tests"
#endif

/* ---- helpers -------------------------------------------------------------- */

static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    size_t cap = 65536;
    size_t n = 0;
    char *buf = malloc(cap);
    for (;;) {
        if (buf == NULL) {
            (void)fclose(f);
            return NULL;
        }
        n += fread(buf + n, 1, cap - n - 1, f);
        if (n < cap - 1) {
            break;
        }
        cap *= 2;
        char *bigger = realloc(buf, cap);
        if (bigger == NULL) {
            free(buf);
        }
        buf = bigger;
    }
    (void)fclose(f);
    buf[n] = '\0';
    *len = n;
    return buf;
}

static kamak_json_doc *parse(const char *text)
{
    kamak_json_doc *doc = NULL;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    if (kamak_json_parse(text, strlen(text), NULL, NULL, &doc, &err) != KAMAK_OK) {
        printf("bad test JSON (%s): %s\n", err.message, text);
        return NULL;
    }
    return doc;
}

typedef struct reports {
    char text[8192];
    size_t len;
    int count;
} reports;

static void collect(void *user, kamak_str where, kamak_str message)
{
    reports *r = user;
    int n = snprintf(r->text + r->len, sizeof r->text - r->len, "[%.*s] %.*s\n", (int)where.len,
                     where.ptr, (int)message.len, message.ptr);
    if (n > 0 && r->len + (size_t)n < sizeof r->text) {
        r->len += (size_t)n;
    }
    /* Both slices are NUL-terminated. */
    if (where.ptr[where.len] != '\0' || message.ptr[message.len] != '\0') {
        printf("a report is not NUL-terminated\n");
        r->count += 1000;
    }
    r->count++;
}

/* A compiled schema with options; NULL (and a message) if it does not compile. */
static kamak_schema *compile_opts(const char *schema, const kamak_schema_options *o)
{
    kamak_json_doc *doc = parse(schema);
    if (doc == NULL) {
        return NULL;
    }
    kamak_schema *s = NULL;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_status st = kamak_schema_compile(kamak_json_doc_root(doc), o, NULL, &s, &err);
    kamak_json_doc_free(doc);
    if (st != KAMAK_OK) {
        printf("compile failed (%s): %s\n  schema: %s\n", kamak_status_str(st), err.message,
               schema);
    }
    return s;
}

static kamak_schema *compile(const char *schema)
{
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.assert_formats = true;
    return compile_opts(schema, &o);
}

/* Validates instance text; reports go to r (may be NULL). */
static kamak_status validate(const kamak_schema *s, const char *instance, reports *r)
{
    kamak_json_doc *doc = parse(instance);
    if (doc == NULL) {
        return KAMAK_ERR_INTERNAL;
    }
    kamak_status st =
        kamak_schema_validate(s, kamak_json_doc_root(doc), r != NULL ? collect : NULL, r);
    kamak_json_doc_free(doc);
    return st;
}

static bool valid(const kamak_schema *s, const char *instance)
{
    reports r;
    memset(&r, 0, sizeof r);
    kamak_status st = validate(s, instance, &r);
    if (st != KAMAK_OK || r.count != 0) {
        printf("invalid (%s): %s\n%s", kamak_status_str(st), instance, r.text);
        return false;
    }
    /* Without a report function the verdict is the same. */
    if (validate(s, instance, NULL) != KAMAK_OK) {
        printf("invalid without reports: %s\n", instance);
        return false;
    }
    return true;
}

/* The instance fails with `expect` among the reports. */
static bool fails_with(const kamak_schema *s, const char *instance, const char *expect)
{
    reports r;
    memset(&r, 0, sizeof r);
    kamak_status st = validate(s, instance, &r);
    if (st != KAMAK_ERR_SCHEMA_VIOLATION || r.count == 0 || strstr(r.text, expect) == NULL) {
        printf("%s for %s; reports lack \"%s\":\n%s", kamak_status_str(st), instance, expect,
               r.text);
        return false;
    }
    if (validate(s, instance, NULL) != KAMAK_ERR_SCHEMA_VIOLATION) {
        printf("valid without reports: %s\n", instance);
        return false;
    }
    return true;
}

/* The schema fails to compile with status st and `expect` in the message. */
static bool refused_opts(const char *schema, const kamak_schema_options *o, kamak_status st,
                         const char *expect)
{
    kamak_json_doc *doc = parse(schema);
    if (doc == NULL) {
        return false;
    }
    kamak_schema *s = (kamak_schema *)1;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_status got = kamak_schema_compile(kamak_json_doc_root(doc), o, NULL, &s, &err);
    kamak_json_doc_free(doc);
    if (got == KAMAK_OK) {
        kamak_schema_free(s);
        printf("compiled: %s\n", schema);
        return false;
    }
    if (s != NULL || got != st || err.status != st || strstr(err.message, expect) == NULL) {
        printf("%s (%s) for %s; wanted %s with \"%s\"\n", kamak_status_str(got), err.message,
               schema, kamak_status_str(st), expect);
        return false;
    }
    return true;
}

static bool refused(const char *schema, kamak_status st, const char *expect)
{
    return refused_opts(schema, NULL, st, expect);
}

/* ---- the official JSON Schema Test Suite ---------------------------------- */

static const char *const suite_files[] = {
    "additionalProperties",
    "allOf",
    "anchor",
    "anyOf",
    "boolean_schema",
    "const",
    "contains",
    "content",
    "default",
    "dependentRequired",
    "dependentSchemas",
    "enum",
    "format-date-time",
    "format-unknown",
    "format-uri",
    "format-uri-template",
    "if-then-else",
    "infinite-loop-detection",
    "items",
    "maxItems",
    "maxLength",
    "maxProperties",
    "maximum",
    "minItems",
    "minLength",
    "minProperties",
    "minimum",
    "multipleOf",
    "not",
    "oneOf",
    "properties",
    "propertyNames",
    "ref",
    "required",
    "type",
    "unevaluatedItems",
    "unevaluatedProperties",
    "uniqueItems",
    "optional/zero-terminated-floats",
};

/*
 * Compile errors that mean a case uses something this validator leaves out on purpose
 * (kamak/schema.h); such a case is skipped. Any other compile error fails the test.
 */
static const char *const unsupported_reasons[] = {
    "unsupported keyword \"pattern\"",
    "unsupported keyword \"patternProperties\"",
    "unsupported keyword \"$dynamicRef\"",
    "unsupported keyword \"$dynamicAnchor\"",
    "unsupported keyword \"$vocabulary\"",
    "$id below the root is not supported",
    "references to other documents are not supported",
    "unknown format",
    "unsupported dialect",
};

/* The "compatibility" algorithm of the suite's README, for draft 2020-12. */
static bool compatible(const kamak_json *comp)
{
    kamak_str s;
    if (comp == NULL) {
        return true;
    }
    if (kamak_json_get_string(comp, &s) != KAMAK_OK) {
        return false;
    }
    const long under_test = 2020;
    bool ok = true;
    size_t i = 0;
    while (i < s.len) {
        int op = 0; /* 0 ">=", 1 "<=", 2 "=" */
        if (i + 1 < s.len && s.ptr[i] == '<' && s.ptr[i + 1] == '=') {
            op = 1;
            i += 2;
        } else if (s.ptr[i] == '=') {
            op = 2;
            i++;
        }
        long version = 0;
        while (i < s.len && s.ptr[i] >= '0' && s.ptr[i] <= '9') {
            version = version * 10 + (s.ptr[i++] - '0');
        }
        ok = op == 0   ? under_test >= version
             : op == 1 ? under_test <= version
                       : under_test == version;
        if (under_test <= version) {
            break;
        }
        if (i < s.len && s.ptr[i] == ',') {
            i++;
        }
    }
    return ok;
}

static bool has_tag(const kamak_json *tc, const char *tag)
{
    kamak_json_iter it;
    if (!kamak_json_arr_iter_init(kamak_json_obj_get(tc, KAMAK_STR("tags")), &it)) {
        return false;
    }
    const kamak_json *t;
    while ((t = kamak_json_arr_iter_next(&it)) != NULL) {
        kamak_str s;
        if (kamak_json_get_string(t, &s) == KAMAK_OK && kamak_str_eq(s, kamak_str_from_cstr(tag))) {
            return true;
        }
    }
    return false;
}

typedef struct suite_stats {
    int tests;
    int passed;
    int skipped_cases;
    int failures;
} suite_stats;

static kamak_str desc_of(const kamak_json *v)
{
    kamak_str s = {"?", 1};
    if (kamak_json_get_string(kamak_json_obj_get(v, KAMAK_STR("description")), &s) != KAMAK_OK) {
        s = kamak_str_from_cstr("?");
    }
    return s;
}

static void run_case(const char *file, const kamak_json *tc, suite_stats *st)
{
    kamak_str cdesc = desc_of(tc);
    if (!compatible(kamak_json_obj_get(tc, KAMAK_STR("compatibility"))) ||
        kamak_json_obj_get(tc, KAMAK_STR("externalSchemas")) != NULL) {
        return;
    }
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.assert_formats = has_tag(tc, "format-assertion");
    const kamak_json *schema = kamak_json_obj_get(tc, KAMAK_STR("schema"));
    kamak_schema *s = NULL;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_status cs = kamak_schema_compile(schema, &o, NULL, &s, &err);
    if (cs == KAMAK_ERR_UNSUPPORTED && strncmp(err.message, "unknown keyword", 15) == 0) {
        /* 2020-12 ignores unknown keywords: what KAMAK_SCHEMA_UNKNOWN_IGNORE is for. */
        o.unknown_keywords = KAMAK_SCHEMA_UNKNOWN_IGNORE;
        cs = kamak_schema_compile(schema, &o, NULL, &s, &err);
    }
    if (cs == KAMAK_ERR_UNSUPPORTED) {
        for (size_t i = 0; i < sizeof unsupported_reasons / sizeof unsupported_reasons[0]; i++) {
            if (strstr(err.message, unsupported_reasons[i]) != NULL) {
                st->skipped_cases++;
                return;
            }
        }
    }
    if (cs != KAMAK_OK) {
        printf("%s: \"%.*s\": compile failed: %s (%s)\n", file, (int)cdesc.len, cdesc.ptr,
               kamak_status_str(cs), err.message);
        st->failures++;
        return;
    }
    kamak_json_iter it;
    (void)kamak_json_arr_iter_init(kamak_json_obj_get(tc, KAMAK_STR("tests")), &it);
    const kamak_json *t;
    while ((t = kamak_json_arr_iter_next(&it)) != NULL) {
        bool want = false;
        if (kamak_json_get_bool(kamak_json_obj_get(t, KAMAK_STR("valid")), &want) != KAMAK_OK) {
            want = false;
        }
        const kamak_json *data = kamak_json_obj_get(t, KAMAK_STR("data"));
        reports r;
        memset(&r, 0, sizeof r);
        kamak_status vs = kamak_schema_validate(s, data, collect, &r);
        kamak_status quiet = kamak_schema_validate(s, data, NULL, NULL);
        bool got = vs == KAMAK_OK;
        st->tests++;
        if ((vs != KAMAK_OK && vs != KAMAK_ERR_SCHEMA_VIOLATION) || got != want || quiet != vs ||
            (got && r.count != 0) || (!got && r.count == 0)) {
            kamak_str tdesc = desc_of(t);
            printf("%s: \"%.*s\" / \"%.*s\": %s (quiet %s), expected %s\n%s", file, (int)cdesc.len,
                   cdesc.ptr, (int)tdesc.len, tdesc.ptr, kamak_status_str(vs),
                   kamak_status_str(quiet), want ? "valid" : "invalid", r.text);
            st->failures++;
        } else {
            st->passed++;
        }
    }
    kamak_schema_free(s);
}

UTEST(schema, official_test_suite)
{
    suite_stats st;
    memset(&st, 0, sizeof st);
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.allow_duplicate_keys = false;
    for (size_t f = 0; f < sizeof suite_files / sizeof suite_files[0]; f++) {
        char path[1024];
        (void)snprintf(path, sizeof path, "%s/%s.json", KAMAK_JSTS_DIR, suite_files[f]);
        size_t len;
        char *text = read_file(path, &len);
        ASSERT_TRUE_MSG(text != NULL, path);
        kamak_json_doc *doc = NULL;
        kamak_json_error err = KAMAK_JSON_ERROR_INIT;
        ASSERT_EQ(KAMAK_OK, kamak_json_parse(text, len, &lim, NULL, &doc, &err));
        free(text);
        kamak_json_iter it;
        ASSERT_TRUE(kamak_json_arr_iter_init(
            kamak_json_obj_get(kamak_json_doc_root(doc), KAMAK_STR("tests")), &it));
        const kamak_json *tc;
        while ((tc = kamak_json_arr_iter_next(&it)) != NULL) {
            run_case(suite_files[f], tc, &st);
        }
        kamak_json_doc_free(doc);
    }
    printf("JSON Schema Test Suite: %d of %d tests passed, %d cases skipped\n", st.passed, st.tests,
           st.skipped_cases);
    EXPECT_EQ(0, st.failures);
    EXPECT_GT(st.tests, 1000); /* the files were found and read */
}

/* ---- keywords and messages ------------------------------------------------ */

UTEST(schema, type)
{
    kamak_schema *s = compile("{\"type\":\"string\"}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "\"x\""));
    EXPECT_TRUE(fails_with(s, "1", "[] expected string, got integer"));
    EXPECT_TRUE(fails_with(s, "1.5", "expected string, got number"));
    kamak_schema_free(s);

    s = compile("{\"type\":[\"string\",\"null\"]}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "null"));
    EXPECT_TRUE(fails_with(s, "[]", "expected string or null, got array"));
    kamak_schema_free(s);

    s = compile("{\"type\":\"integer\"}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "-7"));
    EXPECT_TRUE(valid(s, "1.0"));
    EXPECT_TRUE(valid(s, "1e300"));
    EXPECT_TRUE(valid(s, "18446744073709551615"));
    EXPECT_TRUE(fails_with(s, "1.5", "expected integer, got number"));
    EXPECT_TRUE(fails_with(s, "true", "expected integer, got boolean"));
    EXPECT_TRUE(fails_with(s, "{}", "got object"));
    kamak_schema_free(s);
}

UTEST(schema, objects)
{
    kamak_schema *s = compile(
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"integer\"},\"a/b~\":{\"type\":"
        "\"string\"}},\"required\":[\"a\"],\"additionalProperties\":false,"
        "\"propertyNames\":{\"maxLength\":4},\"minProperties\":1,\"maxProperties\":2}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"a\":1,\"a/b~\":\"x\"}"));
    EXPECT_TRUE(fails_with(s, "{\"a/b~\":\"x\"}", "[] missing required property \"a\""));
    EXPECT_TRUE(fails_with(s, "{\"a\":\"1\"}", "[/a] expected integer, got string"));
    EXPECT_TRUE(fails_with(s, "{\"a\":1,\"a/b~\":2}", "[/a~1b~0] expected string"));
    EXPECT_TRUE(fails_with(s, "{\"a\":1,\"b\":2}", "[/b] unexpected property"));
    EXPECT_TRUE(fails_with(s, "{\"a\":1,\"bbbbb\":2}", "[/bbbbb] 5 characters, at most 4"));
    EXPECT_TRUE(fails_with(s, "{}", "0 properties, at least 1 allowed"));
    EXPECT_TRUE(fails_with(s, "{\"a\":1,\"b\":2,\"c\":3}", "3 properties, at most 2 allowed"));
    kamak_schema_free(s);

    s = compile("{\"additionalProperties\":{\"type\":\"string\"},"
                "\"dependentRequired\":{\"a\":[\"b\",\"c\"]},"
                "\"dependentSchemas\":{\"x\":{\"required\":[\"y\"]}}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"a\":\"1\",\"b\":\"2\",\"c\":\"3\"}"));
    EXPECT_TRUE(fails_with(s, "{\"z\":2}", "[/z] expected string"));
    EXPECT_TRUE(fails_with(s, "{\"a\":\"1\",\"b\":\"2\"}",
                           "missing required property \"c\", which \"a\" requires"));
    EXPECT_TRUE(valid(s, "{\"b\":\"2\"}"));
    EXPECT_TRUE(fails_with(s, "{\"x\":\"1\"}", "missing required property \"y\""));
    EXPECT_TRUE(valid(s, "{\"x\":\"1\",\"y\":\"2\"}"));
    kamak_schema_free(s);
}

UTEST(schema, arrays)
{
    kamak_schema *s = compile("{\"prefixItems\":[{\"type\":\"string\"}],\"items\":{\"type\":"
                              "\"boolean\"},\"minItems\":1,\"maxItems\":3}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[\"a\",true,false]"));
    EXPECT_TRUE(fails_with(s, "[1]", "[/0] expected string"));
    EXPECT_TRUE(fails_with(s, "[\"a\",1]", "[/1] expected boolean"));
    EXPECT_TRUE(fails_with(s, "[]", "0 items, at least 1 allowed"));
    EXPECT_TRUE(fails_with(s, "[\"a\",true,true,true]", "4 items, at most 3 allowed"));
    kamak_schema_free(s);

    s = compile("{\"prefixItems\":[{}],\"items\":false}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[1]"));
    EXPECT_TRUE(fails_with(s, "[1,2]", "[/1] unexpected item"));
    kamak_schema_free(s);

    s = compile("{\"contains\":{\"type\":\"integer\"}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[\"a\",1]"));
    EXPECT_TRUE(fails_with(s, "[\"a\"]", "no item matches the contains schema"));
    kamak_schema_free(s);

    s = compile("{\"contains\":{\"type\":\"integer\"},\"minContains\":2,\"maxContains\":3}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[1,2,\"a\"]"));
    EXPECT_TRUE(fails_with(s, "[1]", "1 items match the contains schema, at least 2 allowed"));
    EXPECT_TRUE(fails_with(s, "[1,2,3,4]", "4 items match the contains schema, at most 3 allowed"));
    kamak_schema_free(s);

    s = compile("{\"contains\":false,\"minContains\":0}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[1]"));
    kamak_schema_free(s);
}

UTEST(schema, unique_items)
{
    kamak_schema *s = compile("{\"uniqueItems\":true}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[1,\"1\",[1],{\"a\":1},true,null]"));
    EXPECT_TRUE(fails_with(s, "[1,2,1.0]", "items 0 and 2 are equal"));
    EXPECT_TRUE(fails_with(s, "[{\"a\":1,\"b\":[0]},{\"b\":[0.0],\"a\":1}]", "items 0 and 1"));
    EXPECT_TRUE(fails_with(s, "[0,-0.0]", "are equal"));
    /* More than a few items: hashed. */
    EXPECT_TRUE(
        valid(s, "[0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,\"0\",[0],{\"0\":0}]"));
    EXPECT_TRUE(fails_with(s,
                           "[0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,{\"x\":[1,{}]},"
                           "{\"x\":[1.0,{}]}]",
                           "items 19 and 20 are equal"));
    EXPECT_TRUE(fails_with(s, "[3,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,3.0]", "are equal"));
    EXPECT_TRUE(
        valid(s, "[9007199254740993,9007199254740992,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15]"));
    kamak_schema_free(s);
    s = compile("{\"uniqueItems\":false}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[1,1]"));
    kamak_schema_free(s);
}

UTEST(schema, numbers)
{
    kamak_schema *s =
        compile("{\"minimum\":0,\"maximum\":1,\"exclusiveMaximum\":1.5,\"exclusiveMinimum\":-1}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "0"));
    EXPECT_TRUE(valid(s, "1.0"));
    EXPECT_TRUE(fails_with(s, "-0.5", "-0.5 is less than the minimum 0"));
    EXPECT_TRUE(fails_with(s, "2", "2 is greater than the maximum 1"));
    EXPECT_TRUE(fails_with(s, "1.5", "1.5 is not less than the exclusive maximum 1.5"));
    EXPECT_TRUE(fails_with(s, "-1", "-1 is not greater than the exclusive minimum -1"));
    EXPECT_TRUE(valid(s, "\"x\"")); /* numeric keywords apply to numbers only */
    kamak_schema_free(s);

    /* Exact comparison beyond 2^53, where doubles cannot tell the values apart. */
    s = compile("{\"minimum\":9007199254740993}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "9007199254740993"));
    EXPECT_TRUE(fails_with(s, "9007199254740992", "is less than the minimum"));
    EXPECT_TRUE(fails_with(s, "9007199254740992.0", "is less than the minimum"));
    EXPECT_TRUE(valid(s, "9007199254740994.0"));
    kamak_schema_free(s);
    s = compile("{\"maximum\":-9223372036854775808,\"minimum\":-1e300}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "-9223372036854775808"));
    EXPECT_TRUE(valid(s, "-9223372036854775808.0"));
    EXPECT_TRUE(fails_with(s, "-9223372036854775807", "greater than the maximum"));
    EXPECT_TRUE(fails_with(s, "-1e301", "less than the minimum"));
    kamak_schema_free(s);
    s = compile("{\"exclusiveMaximum\":18446744073709551615,\"exclusiveMinimum\":0.5}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "18446744073709551614"));
    EXPECT_TRUE(valid(s, "1"));
    EXPECT_TRUE(fails_with(s, "18446744073709551615", "not less than"));
    EXPECT_TRUE(fails_with(s, "1e20", "not less than"));
    EXPECT_TRUE(fails_with(s, "0", "not greater than"));
    kamak_schema_free(s);
    s = compile("{\"minimum\":-0.5,\"maximum\":0.5}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "0"));
    EXPECT_TRUE(fails_with(s, "-1", "less than the minimum"));
    EXPECT_TRUE(fails_with(s, "1", "greater than the maximum"));
    kamak_schema_free(s);

    s = compile("{\"multipleOf\":3}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "-9"));
    EXPECT_TRUE(valid(s, "9.0"));
    EXPECT_TRUE(valid(s, "1.2e21")); /* exact: 1.2e21 = 3 * 4e20 */
    EXPECT_TRUE(fails_with(s, "1e20", "100000000000000000000.0 is not a multiple of 3"));
    EXPECT_TRUE(fails_with(s, "-9223372036854775808", "not a multiple"));
    EXPECT_TRUE(fails_with(s, "1.5", "not a multiple"));
    kamak_schema_free(s);
    s = compile("{\"multipleOf\":2.0}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "18446744073709551614"));
    EXPECT_TRUE(fails_with(s, "7", "not a multiple of 2.0"));
    kamak_schema_free(s);
    s = compile("{\"multipleOf\":0.1}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "0.5"));
    EXPECT_TRUE(valid(s, "1e308")); /* as decimals; the quotient of the doubles overflows */
    EXPECT_TRUE(fails_with(s, "0.25", "not a multiple"));
    kamak_schema_free(s);
}

UTEST(schema, strings)
{
    kamak_schema *s = compile("{\"minLength\":2,\"maxLength\":3}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "\"ab\""));
    EXPECT_TRUE(valid(s, "\"\xc3\xa9\xc3\xa9\xc3\xa9\"")); /* three characters, six bytes */
    EXPECT_TRUE(fails_with(s, "\"\xf0\x9f\x98\x80\"", "1 characters, at least 2 allowed"));
    EXPECT_TRUE(fails_with(s, "\"abcd\"", "4 characters, at most 3 allowed"));
    kamak_schema_free(s);
}

UTEST(schema, const_and_enum)
{
    kamak_schema *s = compile("{\"const\":{\"x\":[1,\"y\"],\"z\":null}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"z\":null,\"x\":[1.0,\"y\"]}"));
    EXPECT_TRUE(
        fails_with(s, "{\"x\":[1,\"y\"]}", "expected the constant {\"x\":[1,\"y\"],\"z\":null}"));
    EXPECT_TRUE(fails_with(s, "{\"x\":[1,\"y\"],\"z\":false}", "expected the constant"));
    EXPECT_TRUE(fails_with(s, "{\"x\":[1,\"y\",2],\"z\":null}", "expected the constant"));
    kamak_schema_free(s);

    s = compile("{\"enum\":[\"a\",1,null,true,[],{}]}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "null"));
    EXPECT_TRUE(valid(s, "1.0"));
    EXPECT_TRUE(valid(s, "true"));
    EXPECT_TRUE(valid(s, "{}"));
    EXPECT_TRUE(fails_with(s, "\"b\"", "\"b\" is not one of the allowed values"));
    EXPECT_TRUE(fails_with(s, "false", "false is not one of the allowed values"));
    EXPECT_TRUE(fails_with(s, "[1]", "[1] is not one of"));
    kamak_schema_free(s);
}

UTEST(schema, combinators)
{
    kamak_schema *s =
        compile("{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}],\"not\":{\"const\":7}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "\"s\""));
    EXPECT_TRUE(valid(s, "3"));
    EXPECT_TRUE(fails_with(s, "3.5", "[] matches none of the 2 anyOf alternatives"));
    EXPECT_TRUE(fails_with(s, "7", "[] matches a schema it must not match"));
    kamak_schema_free(s);

    s = compile("{\"oneOf\":[{\"type\":\"integer\"},{\"minimum\":2}]}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "1"));
    EXPECT_TRUE(valid(s, "2.5"));
    EXPECT_TRUE(fails_with(s, "3", "matches more than one of the 2 oneOf alternatives"));
    EXPECT_TRUE(fails_with(s, "1.5", "matches none of the 2 oneOf alternatives"));
    kamak_schema_free(s);

    s = compile("{\"allOf\":[{\"required\":[\"a\"]},{\"properties\":{\"b\":{\"const\":2}}}]}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"a\":1,\"b\":2}"));
    reports r;
    memset(&r, 0, sizeof r);
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION, validate(s, "{\"b\":3}", &r));
    EXPECT_EQ(2, r.count); /* every violation is reported */
    EXPECT_TRUE(strstr(r.text, "[] missing required property \"a\"") != NULL);
    EXPECT_TRUE(strstr(r.text, "[/b] expected the constant 2") != NULL);
    kamak_schema_free(s);

    s = compile("{\"if\":{\"properties\":{\"kind\":{\"const\":\"file\"}}},"
                "\"then\":{\"required\":[\"path\"]},\"else\":{\"required\":[\"url\"]}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"kind\":\"file\",\"path\":\"/x\"}"));
    EXPECT_TRUE(valid(s, "{\"kind\":\"web\",\"url\":\"u\"}"));
    EXPECT_TRUE(fails_with(s, "{\"kind\":\"file\"}", "missing required property \"path\""));
    EXPECT_TRUE(fails_with(s, "{\"kind\":\"web\"}", "missing required property \"url\""));
    kamak_schema_free(s);

    s = compile("{\"then\":false,\"else\":false}"); /* without "if", they do nothing */
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "1"));
    kamak_schema_free(s);
}

UTEST(schema, unevaluated)
{
    kamak_schema *s =
        compile("{\"properties\":{\"a\":true},\"allOf\":[{\"properties\":{\"b\":true}}],"
                "\"anyOf\":[{\"properties\":{\"c\":true},\"required\":[\"c\"]},{\"properties\":"
                "{\"d\":true},\"required\":[\"d\"]}],\"unevaluatedProperties\":false}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"a\":1,\"b\":2,\"c\":3}"));
    EXPECT_TRUE(valid(s, "{\"c\":3,\"d\":4}"));
    EXPECT_TRUE(fails_with(s, "{\"c\":3,\"e\":5}", "[/e] unexpected property"));
    kamak_schema_free(s);

    s = compile("{\"prefixItems\":[true],\"contains\":{\"type\":\"string\"},"
                "\"unevaluatedItems\":{\"type\":\"integer\"}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[null,\"a\",2,\"b\"]"));
    EXPECT_TRUE(fails_with(s, "[null,\"a\",2.5]", "[/2] expected integer"));
    kamak_schema_free(s);

    /* Annotations of a failed branch are dropped. */
    s = compile(
        "{\"anyOf\":[{\"properties\":{\"a\":{\"type\":\"string\"}}},{\"required\":[\"b\"]}],"
        "\"unevaluatedProperties\":false}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"a\":\"x\"}"));
    EXPECT_TRUE(fails_with(s, "{\"a\":1,\"b\":2}", "[/a] unexpected property"));
    kamak_schema_free(s);

    /* More members than fit in the bitmap on the stack. */
    char big[8192];
    size_t len = 0;
    big[len++] = '{';
    for (int i = 0; i < 300; i++) {
        len += (size_t)snprintf(big + len, sizeof big - len, "%s\"p%d\":%d", i ? "," : "", i, i);
    }
    (void)snprintf(big + len, sizeof big - len, "}");
    s = compile(
        "{\"$ref\":\"#/$defs/d\",\"$defs\":{\"d\":{\"propertyNames\":{\"minLength\":2},"
        "\"additionalProperties\":{\"type\":\"integer\"}}},\"unevaluatedProperties\":false}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, big));
    kamak_schema_free(s);
    s = compile("{\"properties\":{\"p299\":true},\"unevaluatedProperties\":{\"maximum\":298}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, big));
    kamak_schema_free(s);
}

UTEST(schema, booleans_and_recursion)
{
    kamak_schema *s = compile("true");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"anything\":[]}"));
    kamak_schema_free(s);
    s = compile("false");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(fails_with(s, "1", "[] no value is allowed here"));
    kamak_schema_free(s);

    s = compile("{\"type\":\"object\",\"properties\":{\"kids\":{\"type\":\"array\","
                "\"items\":{\"$ref\":\"#\"}}}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"kids\":[{\"kids\":[{}]},{}]}"));
    EXPECT_TRUE(fails_with(s, "{\"kids\":[{\"kids\":[1]}]}", "[/kids/0/kids/0] expected object"));
    kamak_schema_free(s);
}

UTEST(schema, references)
{
    /* $defs, an anchor, a percent-encoded pointer, the root's $id, and an array index. */
    kamak_schema *s = compile(
        "{\"$id\":\"https://example.com/tool.json#\",\"$defs\":{\"pos\":{\"$anchor\":\"Pos\","
        "\"minimum\":0},\"a b\":{\"type\":\"string\"},\"t~/\":{\"type\":\"null\"}},"
        "\"prefixItems\":[{\"$ref\":\"#Pos\"},{\"$ref\":\"#/$defs/a%20b\"},"
        "{\"$ref\":\"https://example.com/tool.json#/$defs/t~0~1\"},{\"$ref\":\"#/prefixItems/0\"},"
        "{\"$ref\":\"https://example.com/tool.json\",\"maxItems\":0}]}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "[1,\"x\",null,2,[]]"));
    EXPECT_TRUE(fails_with(s, "[-1]", "[/0] -1 is less than the minimum 0"));
    EXPECT_TRUE(fails_with(s, "[0,1]", "[/1] expected string"));
    EXPECT_TRUE(fails_with(s, "[0,\"\",1]", "[/2] expected null"));
    EXPECT_TRUE(fails_with(s, "[0,\"\",null,-2]", "[/3] -2 is less"));
    EXPECT_TRUE(fails_with(s, "[0,\"\",null,0,[1]]", "[/4] 1 items, at most 0 allowed"));
    kamak_schema_free(s);

    /* A target the walk does not reach: inside an ignored keyword (draft-07 "definitions"). */
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.unknown_keywords = KAMAK_SCHEMA_UNKNOWN_IGNORE;
    s = compile_opts("{\"definitions\":{\"n\":{\"type\":\"number\"}},\"$ref\":\"#/definitions/n\"}",
                     &o);
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "1"));
    EXPECT_TRUE(fails_with(s, "\"1\"", "expected number"));
    kamak_schema_free(s);
    EXPECT_TRUE(
        refused_opts("{\"definitions\":{\"n\":{\"minimum\":\"0\"}},\"$ref\":\"#/definitions/n\"}",
                     &o, KAMAK_ERR_PARSE, "must be a number at /definitions/n/minimum"));
    EXPECT_TRUE(refused_opts("{\"definitions\":{\"n\":1},\"$ref\":\"#/definitions/n\"}", &o,
                             KAMAK_ERR_PARSE, "a schema must be an object or a boolean"));
}

/* ---- formats -------------------------------------------------------------- */

static bool format_ok(const char *format, const char *value)
{
    char schema[64];
    (void)snprintf(schema, sizeof schema, "{\"format\":\"%s\"}", format);
    kamak_schema *s = compile(schema);
    kamak_json_builder *b = NULL;
    if (s == NULL || kamak_json_builder_create(NULL, &b) != KAMAK_OK) {
        kamak_schema_free(s);
        return false;
    }
    char *text = NULL;
    kamak_status st = kamak_json_mut_write(b, kamak_json_mut_string(b, kamak_str_from_cstr(value)),
                                           NULL, &text, NULL);
    kamak_json_builder_free(b);
    bool ok = st == KAMAK_OK && validate(s, text, NULL) == KAMAK_OK;
    kamak_free(NULL, text);
    kamak_schema_free(s);
    /* The test-only validator agrees. */
    if (strcmp(format, "date-time") != 0 &&
        schema_check_format(format, value, strlen(value)) != ok) {
        printf("the validators disagree on %s \"%s\"\n", format, value);
        return !ok;
    }
    return ok;
}

UTEST(schema, formats)
{
    static const char *const uri_good[] = {
        "https://example.com/a?b=c#d", "file:///project/src/main.rs",
        "urn:isbn:0451450523",         "http://[::1]:8080/",
        "http://[::ffff:192.0.2.1]/",  "http://[v7.fe80::1]/",
        "http://user:pw@host:80/p",    "x:",
        "tel:+1-816-555-1212"};
    static const char *const uri_bad[] = {"",
                                          "/relative",
                                          "1http://x",
                                          "http://a b",
                                          "http://h/%zz",
                                          "http://[::1/",
                                          "http://[1::2::3]/",
                                          "http://[::1.2.3.256]/",
                                          "http://h:80a/",
                                          "http://h/#a#b",
                                          "http://a@b@c/",
                                          "http://\xc3\xbc.de/"};
    static const char *const template_good[] = {
        "",      "file:///{path}", "http://h/{+path}{?q,r}", "{#frag}", "{var:30}", "{list*}",
        "{a.b}", "{%41}",          "caf\xc3\xa9/{x}",        "a'b"};
    static const char *const template_bad[] = {
        "{", "}", "{}", "{=x}", "{a,}", "{a:0}", "{a:10000}", "a b", "x%zz", "{a..b}", "<x>"};
    static const char *const byte_good[] = {"", "Zg==", "Zm8=", "Zm9v", "UklGRiQAAAA+/w=="};
    static const char *const byte_bad[] = {"Zg", "Zg=", "Z===", "Zm9v!", "Zm=v", "Zm9v_-=="};
    static const char *const time_good[] = {
        "2026-12-15T10:20:30Z", "2026-12-15t10:20:30.123456z", "2024-02-29T00:00:00+14:00",
        "1998-12-31T23:59:60Z", "1998-12-31T15:59:60.5-08:00", "2000-02-29T23:59:59-23:59"};
    static const char *const time_bad[] = {
        "2026-12-15",
        "2026-12-15T10:20:30",
        "2026-12-15 10:20:30Z",
        "2023-02-29T00:00:00Z",
        "2100-02-29T00:00:00Z",
        "2026-13-01T00:00:00Z",
        "2026-04-31T00:00:00Z",
        "2026-12-15T24:00:00Z",
        "2026-12-15T10:60:00Z",
        "1998-12-31T23:59:61Z",
        "1998-12-31T23:58:60Z",
        "1998-12-31T22:59:60Z",
        "2026-12-15T10:20:30.Z",
        "2026-12-15T10:20:30+24:00",
        "2026-12-15T10:20:30+01:60",
        "2026-12-15T10:20:30+0100",
        "2026-12-15T10:20:30Z ",
        "202\xd9\xa2-12-15T10:20:30Z" /* an Arabic-Indic digit */};
    for (size_t i = 0; i < sizeof uri_good / sizeof uri_good[0]; i++) {
        EXPECT_TRUE_MSG(format_ok("uri", uri_good[i]), uri_good[i]);
    }
    for (size_t i = 0; i < sizeof uri_bad / sizeof uri_bad[0]; i++) {
        EXPECT_FALSE_MSG(format_ok("uri", uri_bad[i]), uri_bad[i]);
    }
    for (size_t i = 0; i < sizeof template_good / sizeof template_good[0]; i++) {
        EXPECT_TRUE_MSG(format_ok("uri-template", template_good[i]), template_good[i]);
    }
    for (size_t i = 0; i < sizeof template_bad / sizeof template_bad[0]; i++) {
        EXPECT_FALSE_MSG(format_ok("uri-template", template_bad[i]), template_bad[i]);
    }
    for (size_t i = 0; i < sizeof byte_good / sizeof byte_good[0]; i++) {
        EXPECT_TRUE_MSG(format_ok("byte", byte_good[i]), byte_good[i]);
    }
    for (size_t i = 0; i < sizeof byte_bad / sizeof byte_bad[0]; i++) {
        EXPECT_FALSE_MSG(format_ok("byte", byte_bad[i]), byte_bad[i]);
    }
    for (size_t i = 0; i < sizeof time_good / sizeof time_good[0]; i++) {
        EXPECT_TRUE_MSG(format_ok("date-time", time_good[i]), time_good[i]);
    }
    for (size_t i = 0; i < sizeof time_bad / sizeof time_bad[0]; i++) {
        EXPECT_FALSE_MSG(format_ok("date-time", time_bad[i]), time_bad[i]);
    }

    kamak_schema *s = compile("{\"format\":\"uri\"}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(fails_with(s, "\"not a uri\"", "\"not a uri\" is not a valid uri"));
    EXPECT_TRUE(valid(s, "7")); /* formats apply to strings only */
    kamak_schema_free(s);

    /* By default every format is an annotation, known or not. */
    s = compile_opts("{\"format\":\"uri\",\"properties\":{\"e\":{\"format\":\"email\"}}}", NULL);
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "\"not a uri\""));
    kamak_schema_free(s);
}

/* ---- compiling -------------------------------------------------------------- */

UTEST(schema, refuses_bad_schemas)
{
    EXPECT_TRUE(refused("{\"properties\":{\"a\":{\"foo\":1}}}", KAMAK_ERR_UNSUPPORTED,
                        "unknown keyword \"foo\" at /properties/a/foo"));
    EXPECT_TRUE(refused("{\"pattern\":\"a\"}", KAMAK_ERR_UNSUPPORTED,
                        "unsupported keyword \"pattern\" at /pattern"));
    EXPECT_TRUE(refused("{\"patternProperties\":{}}", KAMAK_ERR_UNSUPPORTED, "patternProperties"));
    EXPECT_TRUE(refused("{\"$dynamicRef\":\"#x\"}", KAMAK_ERR_UNSUPPORTED, "$dynamicRef"));
    EXPECT_TRUE(refused("{\"$vocabulary\":{}}", KAMAK_ERR_UNSUPPORTED, "$vocabulary"));
    EXPECT_TRUE(refused("{\"items\":{\"$id\":\"x\"}}", KAMAK_ERR_UNSUPPORTED,
                        "$id below the root is not supported at /items/$id"));
    EXPECT_TRUE(refused("{\"$ref\":\"other.json#/$defs/X\"}", KAMAK_ERR_UNSUPPORTED,
                        "references to other documents are not supported \"other.json#/$defs/X\""));
    EXPECT_TRUE(refused("{\"$id\":\"https://a/b\",\"$ref\":\"https://a/c\"}", KAMAK_ERR_UNSUPPORTED,
                        "other documents"));
    EXPECT_TRUE(refused("{\"$schema\":\"http://json-schema.org/draft-07/schema#\"}",
                        KAMAK_ERR_UNSUPPORTED, "unsupported dialect"));
    kamak_schema_options fmt = KAMAK_SCHEMA_OPTIONS_INIT;
    fmt.assert_formats = true;
    EXPECT_TRUE(refused_opts("{\"format\":\"email\"}", &fmt, KAMAK_ERR_UNSUPPORTED,
                             "unknown format \"email\" at /format"));

    EXPECT_TRUE(refused("{\"$ref\":\"#/$defs/Missing\"}", KAMAK_ERR_NOT_FOUND,
                        "nothing at the $ref target \"/$defs/Missing\" at /$ref"));
    EXPECT_TRUE(refused("{\"$ref\":\"#/prefixItems/1\",\"prefixItems\":[true]}",
                        KAMAK_ERR_NOT_FOUND, "nothing at"));
    EXPECT_TRUE(refused("{\"$ref\":\"#/prefixItems/01\",\"prefixItems\":[true,true]}",
                        KAMAK_ERR_NOT_FOUND, "nothing at"));
    EXPECT_TRUE(
        refused("{\"$ref\":\"#/type/x\",\"type\":\"null\"}", KAMAK_ERR_NOT_FOUND, "nothing at"));
    EXPECT_TRUE(refused("{\"items\":{\"$ref\":\"#nowhere\"}}", KAMAK_ERR_NOT_FOUND,
                        "no $anchor named \"nowhere\" at /items/$ref"));
    EXPECT_TRUE(refused("{\"$defs\":{},\"$ref\":\"#/$defs/a~2\"}", KAMAK_ERR_PARSE,
                        "invalid JSON Pointer"));
    EXPECT_TRUE(refused("{\"$ref\":\"#/%zz\"}", KAMAK_ERR_PARSE, "invalid percent-encoding"));
    EXPECT_TRUE(refused("{\"$ref\":\"#/%ff\"}", KAMAK_ERR_PARSE, "invalid percent-encoding"));
    EXPECT_TRUE(refused("{\"$ref\":\"#/type\",\"type\":\"null\"}", KAMAK_ERR_PARSE,
                        "a schema must be an object or a boolean at /type"));
    EXPECT_TRUE(refused("{\"$ref\":1}", KAMAK_ERR_PARSE, "must be a string at /$ref"));

    EXPECT_TRUE(refused("{\"$anchor\":\"1x\"}", KAMAK_ERR_PARSE, "must be a plain name"));
    EXPECT_TRUE(refused("{\"$anchor\":\"a\",\"items\":{\"$anchor\":\"a\"}}", KAMAK_ERR_PARSE,
                        "duplicate $anchor \"a\" at /items/$anchor"));
    EXPECT_TRUE(refused("{\"$id\":1}", KAMAK_ERR_PARSE, "must be a string at /$id"));
    EXPECT_TRUE(
        refused("{\"$id\":\"https://a/b#c\"}", KAMAK_ERR_PARSE, "must not have a fragment"));
    EXPECT_TRUE(refused("{\"$schema\":1}", KAMAK_ERR_PARSE, "must be a string"));
    EXPECT_TRUE(
        refused("{\"type\":\"float\"}", KAMAK_ERR_PARSE, "unknown type \"float\" at /type"));
    EXPECT_TRUE(refused("{\"type\":[]}", KAMAK_ERR_PARSE, "non-empty array"));
    EXPECT_TRUE(refused("{\"type\":[\"null\",\"null\"]}", KAMAK_ERR_PARSE, "distinct type names"));
    EXPECT_TRUE(refused("{\"type\":[\"null\",1]}", KAMAK_ERR_PARSE, "distinct type names"));
    EXPECT_TRUE(refused("{\"required\":\"a\"}", KAMAK_ERR_PARSE, "array of strings"));
    EXPECT_TRUE(refused("{\"required\":[1]}", KAMAK_ERR_PARSE, "array of strings"));
    EXPECT_TRUE(refused("{\"dependentRequired\":[]}", KAMAK_ERR_PARSE, "must be an object"));
    EXPECT_TRUE(refused("{\"dependentRequired\":{\"a\":[2]}}", KAMAK_ERR_PARSE,
                        "array of strings at /dependentRequired/a"));
    EXPECT_TRUE(refused("{\"anyOf\":[]}", KAMAK_ERR_PARSE, "non-empty array of schemas"));
    EXPECT_TRUE(refused("{\"allOf\":{}}", KAMAK_ERR_PARSE, "non-empty array of schemas"));
    EXPECT_TRUE(refused("{\"properties\":[]}", KAMAK_ERR_PARSE, "must be an object"));
    EXPECT_TRUE(refused("{\"maxItems\":-1}", KAMAK_ERR_PARSE, "non-negative integer"));
    EXPECT_TRUE(refused("{\"maxItems\":1.5}", KAMAK_ERR_PARSE, "non-negative integer"));
    EXPECT_TRUE(refused("{\"minLength\":-1.0}", KAMAK_ERR_PARSE, "non-negative integer"));
    EXPECT_TRUE(refused("{\"minLength\":\"1\"}", KAMAK_ERR_PARSE, "non-negative integer"));
    EXPECT_TRUE(refused("{\"minimum\":\"0\"}", KAMAK_ERR_PARSE, "must be a number"));
    EXPECT_TRUE(refused("{\"multipleOf\":0}", KAMAK_ERR_PARSE, "greater than 0"));
    EXPECT_TRUE(refused("{\"multipleOf\":-2}", KAMAK_ERR_PARSE, "greater than 0"));
    EXPECT_TRUE(refused("{\"multipleOf\":-0.5}", KAMAK_ERR_PARSE, "greater than 0"));
    EXPECT_TRUE(refused("{\"uniqueItems\":1}", KAMAK_ERR_PARSE, "must be a boolean"));
    EXPECT_TRUE(refused("{\"enum\":1}", KAMAK_ERR_PARSE, "must be an array"));
    EXPECT_TRUE(refused("{\"format\":1}", KAMAK_ERR_PARSE, "must be a string"));
    EXPECT_TRUE(refused("{\"items\":[{}]}", KAMAK_ERR_PARSE, "prefixItems"));
    EXPECT_TRUE(refused("{\"items\":1}", KAMAK_ERR_PARSE, "object or a boolean at /items"));
    EXPECT_TRUE(refused("[]", KAMAK_ERR_PARSE, "object or a boolean at the root"));

    /* Counts may be written as whole reals, and saturate. */
    kamak_schema *s = compile("{\"maxItems\":2.0,\"minItems\":0,\"maxLength\":1e300}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(fails_with(s, "[1,2,3]", "3 items, at most 2 allowed"));
    kamak_schema_free(s);

    /* A long name is cut in the message, which stays NUL-terminated. */
    kamak_json_doc *doc =
        parse("{\"properties\":{\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
              "aaaaaaaaaaaaaaaa\":{\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
              "bbbbbbbbbbbbb\":1}}}");
    ASSERT_TRUE(doc != NULL);
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    memset(&err, 'x', sizeof err);
    err.struct_size = (uint32_t)sizeof err;
    s = (kamak_schema *)1;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED,
              kamak_schema_compile(kamak_json_doc_root(doc), NULL, NULL, &s, &err));
    EXPECT_TRUE(s == NULL);
    EXPECT_EQ((size_t)0, err.offset);
    EXPECT_TRUE(memchr(err.message, '\0', sizeof err.message) != NULL);
    const char *cut = "unknown keyword at /properties/aaaaaaaaaaaaaaaaaaaa"; /* the place wins */
    EXPECT_TRUE_MSG(strncmp(err.message, cut, strlen(cut)) == 0, err.message);
    kamak_json_doc_free(doc);

    /* Duplicate member names in a document that allowed them. */
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.allow_duplicate_keys = true;
    const char dup[] = "{\"type\":\"string\",\"type\":\"null\"}";
    ASSERT_EQ(KAMAK_OK, kamak_json_parse(dup, sizeof dup - 1, &lim, NULL, &doc, NULL));
    EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY,
              kamak_schema_compile(kamak_json_doc_root(doc), NULL, NULL, &s, &err));
    EXPECT_EQ(KAMAK_ERR_DUPLICATE_KEY, err.status);
    kamak_json_doc_free(doc);
}

UTEST(schema, annotations_and_ignored_keywords)
{
    /* MCP's x-mcp-header and the annotation keywords compile under the defaults. */
    kamak_schema *s = compile_opts(
        "{\"$schema\":\"https://json-schema.org/draft/2020-12/schema\",\"type\":\"object\","
        "\"title\":\"t\",\"description\":\"d\",\"$comment\":\"c\",\"default\":{},"
        "\"examples\":[1],\"deprecated\":false,\"readOnly\":true,\"writeOnly\":false,"
        "\"properties\":{\"region\":{\"type\":\"string\",\"x-mcp-header\":\"Region\","
        "\"contentMediaType\":\"text/plain\",\"contentEncoding\":\"base64\","
        "\"contentSchema\":{\"type\":\"number\"}}},\"x-anything\":{\"foo\":1}}",
        NULL);
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"region\":\"eu\"}"));
    kamak_schema_free(s);

    /* Ignored keywords never reject: patternProperties takes additionalProperties along. */
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.unknown_keywords = KAMAK_SCHEMA_UNKNOWN_IGNORE;
    o.assert_formats = true;
    s = compile_opts("{\"properties\":{\"a\":{\"type\":\"integer\",\"pattern\":\"^x\"},"
                     "\"m\":{\"format\":\"email\"}},"
                     "\"patternProperties\":{\"^x-\":{\"type\":\"string\"}},"
                     "\"additionalProperties\":false,\"foo\":1}",
                     &o);
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"a\":1,\"x-b\":\"s\",\"m\":\"not an address\"}"));
    EXPECT_TRUE(fails_with(s, "{\"a\":\"1\"}", "[/a] expected integer"));
    kamak_schema_free(s);
    s = compile_opts("{\"allOf\":[{\"patternProperties\":{\"^x-\":true}}],"
                     "\"unevaluatedProperties\":false}",
                     &o);
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"x-a\":1,\"b\":2}"));
    kamak_schema_free(s);
}

/* ---- limits and arguments ----------------------------------------------------- */

UTEST(schema, limits)
{
    /* A reference loop never reaches a value: depth. */
    kamak_schema *s =
        compile("{\"$defs\":{\"a\":{\"$ref\":\"#/$defs/a\"}},\"$ref\":\"#/$defs/a\"}");
    ASSERT_TRUE(s != NULL);
    reports r;
    memset(&r, 0, sizeof r);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, validate(s, "1", &r));
    EXPECT_EQ(0, r.count);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, validate(s, "1", NULL));
    kamak_schema_free(s);

    /* A deep value under a recursive schema. */
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.max_depth = 14; /* each level of the value: items, then $ref */
    s = compile_opts("{\"items\":{\"$ref\":\"#\"}}", &o);
    ASSERT_TRUE(s != NULL);
    EXPECT_EQ(KAMAK_OK, validate(s, "[[[[[[[]]]]]]]", NULL));
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, validate(s, "[[[[[[[[]]]]]]]]", NULL));
    kamak_schema_free(s);
    /* A schema nested deeper than max_depth does not compile. */
    o.max_depth = 8;
    EXPECT_TRUE(refused_opts("{\"not\":{\"not\":{\"not\":{\"not\":{\"not\":{\"not\":{\"not\":"
                             "{\"not\":{\"not\":{}}}}}}}}}}",
                             &o, KAMAK_ERR_LIMIT_EXCEEDED, "nested too deeply at /not/not"));

    /* Alternatives that double at each level: steps. */
    o = (kamak_schema_options)KAMAK_SCHEMA_OPTIONS_INIT;
    o.max_steps = 10000;
    s = compile_opts("{\"anyOf\":[{\"items\":{\"$ref\":\"#\"},\"maxItems\":0},"
                     "{\"items\":{\"$ref\":\"#\"},\"minItems\":2}]}",
                     &o);
    ASSERT_TRUE(s != NULL);
    EXPECT_EQ(KAMAK_OK, validate(s, "[[],[]]", NULL));
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED,
              validate(s, "[[[[[[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]]]]]]]", NULL));
    kamak_schema_free(s);

    /* Violations found before a limit are still reported. */
    o.max_steps = 3;
    s = compile_opts("{\"prefixItems\":[{\"type\":\"string\"},true,{},{},{}]}", &o);
    ASSERT_TRUE(s != NULL);
    memset(&r, 0, sizeof r);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, validate(s, "[1,2,3,4,5]", &r));
    EXPECT_EQ(1, r.count);
    kamak_schema_free(s);
}

UTEST(schema, options_and_arguments)
{
    kamak_json_doc *doc = parse("{}");
    ASSERT_TRUE(doc != NULL);
    const kamak_json *root = kamak_json_doc_root(doc);
    kamak_schema *s = (kamak_schema *)1;
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;

    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_schema_compile(NULL, NULL, NULL, &s, NULL));
    EXPECT_TRUE(s == NULL);
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_schema_compile(root, NULL, NULL, NULL, NULL));
    o.struct_size = 2;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_schema_compile(root, &o, NULL, &s, NULL));
    o.struct_size = (uint32_t)sizeof o + 8;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_schema_compile(root, &o, NULL, &s, NULL));
    o = (kamak_schema_options)KAMAK_SCHEMA_OPTIONS_INIT;
    o.unknown_keywords = (kamak_schema_unknown)7;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_schema_compile(root, &o, NULL, &s, NULL));
    o = (kamak_schema_options)KAMAK_SCHEMA_OPTIONS_INIT;
    o.max_depth = 1025;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_schema_compile(root, &o, NULL, &s, NULL));
    o.max_depth = 1024;
    ASSERT_EQ(KAMAK_OK, kamak_schema_compile(root, &o, NULL, &s, NULL));
    /* An older caller's shorter struct: the fields it lacks take their defaults. */
    kamak_schema_free(s);
    o = (kamak_schema_options)KAMAK_SCHEMA_OPTIONS_INIT;
    o.struct_size = (uint32_t)offsetof(kamak_schema_options, max_steps);
    ASSERT_EQ(KAMAK_OK, kamak_schema_compile(root, &o, NULL, &s, NULL));

    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_schema_validate(NULL, root, NULL, NULL));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_schema_validate(s, NULL, NULL, NULL));
    EXPECT_EQ(KAMAK_OK, kamak_schema_validate(s, root, NULL, NULL));
    kamak_schema_free(s);
    kamak_schema_free(NULL);

    /* The schema is copied: its document may go first. */
    ASSERT_EQ(KAMAK_OK, kamak_schema_compile(root, NULL, NULL, &s, NULL));
    kamak_json_doc_free(doc);
    doc = parse("{\"properties\":{\"a\":{\"const\":[1,{\"b\":\"c\"}]}}}");
    ASSERT_TRUE(doc != NULL);
    kamak_schema_free(s);
    ASSERT_EQ(KAMAK_OK, kamak_schema_compile(kamak_json_doc_root(doc), NULL, NULL, &s, NULL));
    kamak_json_doc_free(doc);
    EXPECT_TRUE(valid(s, "{\"a\":[1,{\"b\":\"c\"}]}"));
    EXPECT_TRUE(fails_with(s, "{\"a\":[1,{\"b\":\"d\"}]}", "expected the constant"));
    kamak_schema_free(s);
}

UTEST(schema, message_values_are_cut)
{
    kamak_schema *s = compile("{\"const\":0}");
    ASSERT_TRUE(s != NULL);
    reports r;
    memset(&r, 0, sizeof r);
    /* 40 two-byte characters: the cut must not split one. */
    char inst[256] = "\"";
    for (int i = 0; i < 40; i++) {
        strcat(inst, "\xc3\xa9");
    }
    strcat(inst, "\"");
    kamak_schema_free(s);
    s = compile("{\"enum\":[0]}");
    ASSERT_TRUE(s != NULL);
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION, validate(s, inst, &r));
    const char *msg = strstr(r.text, "] ") + 2;
    const char *dots = strstr(msg, "... is not one of the allowed values");
    ASSERT_TRUE(dots != NULL);
    EXPECT_EQ((ptrdiff_t)71, dots - msg); /* the quote and 35 characters: 71 bytes */
    kamak_str shown = {msg, (size_t)(dots - msg)};
    EXPECT_TRUE(kamak_utf8_valid(shown));
    kamak_schema_free(s);
}

static void count_only(void *user, kamak_str where, kamak_str message)
{
    (void)where;
    (void)message;
    (*(int *)user)++;
}

UTEST(schema, allocation_failures)
{
    char big[4096];
    size_t len = 0;
    big[len++] = '[';
    for (int i = 0; i < 300; i++) {
        len += (size_t)snprintf(big + len, sizeof big - len, "%s{\"k\":%d}", i ? "," : "", i % 299);
    }
    (void)snprintf(big + len, sizeof big - len, "]");
    const char *schema =
        "{\"$id\":\"https://x/y\",\"$defs\":{\"e\":{\"$anchor\":\"E\",\"type\":\"object\"},"
        "\"f\":{\"$ref\":\"https://x/y#E\"}},"
        "\"allOf\":[{\"$ref\":\"#/$defs/f\"},{\"$ref\":\"#/allOf/0\"}],"
        "\"anyOf\":[{\"$ref\":\"#E\"},true],\"uniqueItems\":true,"
        "\"prefixItems\":[{\"properties\":{\"k\":{\"const\":1}}}],"
        "\"items\":{\"required\":[\"k\"]},\"unevaluatedItems\":false}";
    kamak_json_doc *sdoc = parse(schema);
    kamak_json_doc *idoc = parse(big);
    ASSERT_TRUE(sdoc != NULL && idoc != NULL);
    bool compiled_once = false;
    bool validated_once = false;
    for (long fail_at = 0; fail_at < 2000; fail_at++) {
        test_alloc ta;
        test_alloc_init(&ta, fail_at);
        kamak_schema *s = NULL;
        kamak_json_error err = KAMAK_JSON_ERROR_INIT;
        kamak_status st = kamak_schema_compile(kamak_json_doc_root(sdoc), NULL, &ta.base, &s, &err);
        if (st == KAMAK_OK) {
            compiled_once = true;
            int n = 0;
            st = kamak_schema_validate(s, kamak_json_doc_root(idoc), count_only, &n);
            EXPECT_TRUE(st == KAMAK_ERR_SCHEMA_VIOLATION || st == KAMAK_ERR_NO_MEMORY);
            if (st == KAMAK_ERR_SCHEMA_VIOLATION) {
                validated_once = true;
                EXPECT_EQ(4,
                          n); /* not an object (twice), /0/k is not 1, items 0 and 299 are equal */
            }
            kamak_schema_free(s);
        } else {
            EXPECT_EQ(KAMAK_ERR_NO_MEMORY, st);
            EXPECT_EQ(KAMAK_ERR_NO_MEMORY, err.status);
            EXPECT_TRUE(s == NULL);
        }
        EXPECT_EQ(0, ta.live);
        if (ta.failures == 0) {
            break; /* every allocation succeeded */
        }
    }
    EXPECT_TRUE(compiled_once);
    EXPECT_TRUE(validated_once);
    kamak_json_doc_free(sdoc);
    kamak_json_doc_free(idoc);
}

/* ---- agreement with the test-only validator on the MCP schemas ----------------- */

static void ignore_report(void *ctx, const char *where, const char *message)
{
    (void)ctx;
    (void)where;
    (void)message;
}

/* Compiles the spec schema with "$ref":"#/$defs/<def>" added at its root. */
static kamak_schema *compile_def(const kamak_json *spec, const char *def)
{
    kamak_json_builder *b = NULL;
    if (kamak_json_builder_create(NULL, &b) != KAMAK_OK) {
        return NULL;
    }
    char ref[256];
    (void)snprintf(ref, sizeof ref, "#/$defs/%s", def);
    kamak_json_mut *root = kamak_json_mut_copy(b, spec);
    kamak_status st = kamak_json_mut_obj_put(b, root, KAMAK_STR("$ref"),
                                             kamak_json_mut_string(b, kamak_str_from_cstr(ref)));
    char *text = NULL;
    size_t len = 0;
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(b, root, NULL, &text, &len);
    }
    kamak_json_builder_free(b);
    kamak_json_doc *doc = NULL;
    if (st == KAMAK_OK) {
        st = kamak_json_parse(text, len, NULL, NULL, &doc, NULL);
    }
    kamak_free(NULL, text);
    kamak_schema *s = NULL;
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.assert_formats = true;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    if (st == KAMAK_OK &&
        kamak_schema_compile(kamak_json_doc_root(doc), &o, NULL, &s, &err) != KAMAK_OK) {
        printf("%s: %s\n", def, err.message);
    }
    kamak_json_doc_free(doc);
    return s;
}

/* The definition an example belongs to: the name of its directory. */
static void def_of(const char *path, char *out, size_t cap)
{
    const char *end = strrchr(path, '/');
    const char *start = end;
    while (start > path && start[-1] != '/') {
        start--;
    }
    (void)snprintf(out, cap, "%.*s", (int)(end - start), start);
}

UTEST(schema, agrees_on_the_mcp_schemas)
{
    static const char *const versions[] = {"2026-07-28", "2025-11-25", "ext-tasks/2026-07-28"};
    for (size_t v = 0; v < sizeof versions / sizeof versions[0]; v++) {
        char path[1024];
        (void)snprintf(path, sizeof path, "%s/%s/schema.json", KAMAK_SPEC_DIR, versions[v]);
        size_t len;
        char *text = read_file(path, &len);
        ASSERT_TRUE(text != NULL);
        kamak_json_doc *doc = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_json_parse(text, len, NULL, NULL, &doc, NULL));
        free(text);
        kamak_schema *s = NULL;
        kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
        o.assert_formats = true;
        kamak_json_error err = KAMAK_JSON_ERROR_INIT;
        EXPECT_EQ_MSG(KAMAK_OK, kamak_schema_compile(kamak_json_doc_root(doc), &o, NULL, &s, &err),
                      err.message);
        kamak_schema_free(s);
        kamak_json_doc_free(doc);
    }

    char path[1024];
    (void)snprintf(path, sizeof path, "%s/2026-07-28/schema.json", KAMAK_SPEC_DIR);
    size_t len;
    char *text = read_file(path, &len);
    ASSERT_TRUE(text != NULL);
    kamak_json_doc *spec = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_json_parse(text, len, NULL, NULL, &spec, NULL));
    char err[256];
    schema_check *sc = schema_check_load(text, len, err, sizeof err);
    free(text);
    ASSERT_TRUE(sc != NULL);

    /* Each example against its own definition and a few others: the verdicts must agree. */
    static const char *const others[] = {"JSONRPCMessage", "CallToolRequest", "Tool",
                                         "ContentBlock",   "Resource",        "PromptMessage"};
    int checked = 0;
    int invalid = 0;
    for (size_t i = 0; i < KAMAK_SPEC_EXAMPLE_COUNT; i++) {
        char def[128];
        def_of(kamak_spec_examples[i], def, sizeof def);
        size_t n;
        char *ex = read_file(kamak_spec_examples[i], &n);
        ASSERT_TRUE(ex != NULL);
        kamak_json_doc *inst = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_json_parse(ex, n, NULL, NULL, &inst, NULL));
        for (size_t k = 0; k <= sizeof others / sizeof others[0]; k++) {
            const char *d = k == 0 ? def : others[k - 1];
            if (!schema_check_has_def(sc, d)) {
                continue;
            }
            kamak_schema *s = compile_def(kamak_json_doc_root(spec), d);
            ASSERT_TRUE(s != NULL);
            bool ours = kamak_schema_validate(s, kamak_json_doc_root(inst), NULL, NULL) == KAMAK_OK;
            bool theirs = schema_check_text(sc, d, ex, n, ignore_report, NULL);
            if (ours != theirs || (k == 0 && !ours)) {
                printf("%s as %s: kamak_schema %s, schema_check %s\n", kamak_spec_examples[i], d,
                       ours ? "valid" : "invalid", theirs ? "valid" : "invalid");
                EXPECT_TRUE(false);
            }
            invalid += !ours;
            checked++;
            kamak_schema_free(s);
        }
        kamak_json_doc_free(inst);
        free(ex);
    }
    printf("%d verdicts agree (%d invalid)\n", checked, invalid);
    EXPECT_GT(checked, (int)KAMAK_SPEC_EXAMPLE_COUNT);
    EXPECT_GT(invalid, 100);
    schema_check_free(sc);
    kamak_json_doc_free(spec);
}

/* ---- fractional multiples, ignored keywords, and the cost of large schemas and values ---- */

UTEST(schema, multiple_of_goes_by_the_decimal_text)
{
    static const struct {
        const char *divisor;
        const char *value;
        bool multiple;
    } cases[] = {
        {"0.1", "0.3", true},
        {"0.1", "0.7", true},
        {"0.1", "0.35", false},
        {"0.1", "-0.3", true},
        {"0.1", "0", true},
        {"0.1", "0.0", true},
        {"0.1", "12", true},
        {"0.1", "1e300", true},
        {"0.01", "19.99", true},
        {"0.01", "4.35", true},
        {"0.01", "4.355", false},
        {"0.5", "1234567890123456.75", false}, /* one ulp from a multiple */
        {"0.5", "1234567890123456.5", true},
        {"1e-7", "3e-7", true},
        {"1e-7", "3.5e-7", false},
        {"0.3", "1", false},
        {"2.5e20", "1e21", true},
        {"2.5e20", "1.1e21", false},
        {"0.123456789", "1e308", false},
        {"0.0001", "18446744073709551615", true},
        {"5e-324", "1.7976931348623157e308", true},
        {"1.7976931348623157e308", "5e-324", false},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char text[64];
        (void)snprintf(text, sizeof text, "{\"multipleOf\":%s}", cases[i].divisor);
        kamak_schema *s = compile(text);
        ASSERT_TRUE(s != NULL);
        kamak_status want = cases[i].multiple ? KAMAK_OK : KAMAK_ERR_SCHEMA_VIOLATION;
        EXPECT_EQ_MSG(want, validate(s, cases[i].value, NULL), cases[i].value);
        kamak_schema_free(s);
    }
}

/* What an ignoring schema says about a value: 1 valid, 0 not, -1 anything else. */
static int ignoring(const char *schema, const char *value)
{
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.unknown_keywords = KAMAK_SCHEMA_UNKNOWN_IGNORE;
    o.assert_formats = true;
    kamak_schema *s = compile_opts(schema, &o);
    kamak_status st = s != NULL ? validate(s, value, NULL) : KAMAK_ERR_INTERNAL;
    kamak_schema_free(s);
    return st == KAMAK_OK ? 1 : (st == KAMAK_ERR_SCHEMA_VIOLATION ? 0 : -1);
}

UTEST(schema, ignored_keywords_never_reject)
{
    /* The outcome depends on what was ignored: the value passes. */
    EXPECT_EQ(1, ignoring("{\"not\":{\"pattern\":\"^x\"}}", "\"a\""));
    EXPECT_EQ(1, ignoring("{\"oneOf\":[{\"pattern\":\"^a\"},{\"pattern\":\"^b\"}]}", "\"a\""));
    EXPECT_EQ(1, ignoring("{\"not\":{\"patternProperties\":{\"^x\":false}}}", "{\"a\":1}"));
    EXPECT_EQ(1, ignoring("{\"not\":{\"format\":\"unheard-of\"}}", "\"a\""));
    EXPECT_EQ(1, ignoring("{\"if\":{\"pattern\":\"^x\"},\"then\":{\"maxLength\":1}}", "\"abc\""));
    EXPECT_EQ(1, ignoring("{\"if\":{\"pattern\":\"^x\"},\"then\":{\"maxLength\":1},"
                          "\"else\":{\"minLength\":2}}",
                          "\"abc\""));
    EXPECT_EQ(1,
              ignoring("{\"contains\":{\"pattern\":\"^x\"},\"maxContains\":1}", "[\"a\",\"b\"]"));
    EXPECT_EQ(1, ignoring("{\"not\":{\"contains\":{\"pattern\":\"^x\"}}}", "[\"a\"]"));
    EXPECT_EQ(
        1, ignoring("{\"not\":{\"anyOf\":[{\"pattern\":\"^x\"},{\"type\":\"null\"}]}}", "\"a\""));
    EXPECT_EQ(1, ignoring("{\"not\":{\"not\":{\"pattern\":\"^x\"}}}", "\"a\""));
    /* Annotations of every branch that may match count. */
    EXPECT_EQ(1, ignoring("{\"oneOf\":[{\"properties\":{\"a\":{\"pattern\":\"^x\"}}},"
                          "{\"properties\":{\"b\":{\"pattern\":\"^y\"}}}],"
                          "\"unevaluatedProperties\":false}",
                          "{\"a\":\"1\",\"b\":\"2\"}"));
#define KIND                                                                                       \
    "\"properties\":{\"kind\":true},\"if\":{\"properties\":{\"kind\":{\"pattern\":\"^f\"}}},"
#define THEN "\"then\":{\"properties\":{\"path\":{\"type\":\"string\"}}},"
#define ELSE "\"else\":{\"properties\":{\"url\":{\"type\":\"string\"}}},"
#define CLOSED "\"unevaluatedProperties\":false}"
    EXPECT_EQ(1, ignoring("{" KIND THEN CLOSED, "{\"kind\":\"file\",\"path\":\"/x\"}"));
    EXPECT_EQ(1, ignoring("{" KIND ELSE CLOSED, "{\"kind\":\"web\",\"url\":\"x\"}"));
    EXPECT_EQ(1, ignoring("{" KIND THEN ELSE CLOSED, "{\"kind\":\"file\",\"path\":\"/x\"}"));
    EXPECT_EQ(1, ignoring("{" KIND THEN ELSE CLOSED, "{\"kind\":\"web\",\"url\":\"x\"}"));
    EXPECT_EQ(0, ignoring("{" KIND THEN ELSE CLOSED, "{\"kind\":\"web\",\"other\":\"x\"}"));
    EXPECT_EQ(0, ignoring("{" KIND THEN ELSE CLOSED, "{\"kind\":\"web\",\"url\":1,\"path\":1}"));
    EXPECT_EQ(
        1, ignoring("{\"if\":{\"contains\":{\"pattern\":\"^x\"}},\"then\":{\"prefixItems\":[true]},"
                    "\"unevaluatedItems\":false}",
                    "[\"a\"]"));
    /* ... next to a branch or an item that matches for certain, too. */
    EXPECT_EQ(1, ignoring("{\"not\":{\"anyOf\":[{\"properties\":{\"a\":true}},"
                          "{\"properties\":{\"b\":{\"pattern\":\"^x\"}}}],"
                          "\"unevaluatedProperties\":false}}",
                          "{\"a\":1,\"b\":\"y\"}"));
    EXPECT_EQ(1,
              ignoring("{\"not\":{\"contains\":{\"pattern\":\"^x\"},\"unevaluatedItems\":false}}",
                       "[1,\"a\"]"));
#undef KIND
#undef THEN
#undef ELSE
#undef CLOSED

    /* It does not depend on it: the value is refused as before. */
    EXPECT_EQ(0, ignoring("{\"not\":{\"pattern\":\"^x\"}}", "7")); /* applies to strings only */
    EXPECT_EQ(0, ignoring("{\"not\":{\"patternProperties\":{\"^x\":false}}}", "{}"));
    EXPECT_EQ(
        0, ignoring("{\"not\":{\"anyOf\":[{\"pattern\":\"^x\"},{\"type\":\"string\"}]}}", "\"a\""));
    EXPECT_EQ(0, ignoring("{\"oneOf\":[{\"pattern\":\"^a\"},{\"minLength\":1},{\"maxLength\":9}]}",
                          "\"a\""));
    EXPECT_EQ(0, ignoring("{\"oneOf\":[{\"pattern\":\"^a\",\"type\":\"null\"}]}", "\"a\""));
    EXPECT_EQ(0, ignoring("{\"if\":{\"pattern\":\"^x\"},\"then\":{\"maxLength\":1},"
                          "\"else\":{\"minLength\":9}}",
                          "\"abc\""));
    EXPECT_EQ(0, ignoring("{\"contains\":{\"pattern\":\"^x\"}}", "[]"));
    EXPECT_EQ(0, ignoring("{\"contains\":{\"pattern\":\"^x\"},\"maxContains\":1}", "[1,2]"));
}

/* Repeats @p item, with "%d" replaced by the index, between @p head and @p tail. */
static char *repeated(const char *head, const char *item, size_t n, const char *tail)
{
    size_t cap = strlen(head) + n * (strlen(item) + 24) + strlen(tail) + 1;
    char *text = malloc(cap);
    if (text == NULL) {
        return NULL;
    }
    size_t len = (size_t)snprintf(text, cap, "%s", head);
    for (size_t i = 0; i < n; i++) {
        if (i > 0) {
            text[len++] = ',';
        }
        for (const char *p = item; *p != '\0'; p++) {
            if (*p == '#') {
                int k = snprintf(text + len, cap - len, "%zu", i);
                if (k < 0 || (size_t)k >= cap - len) {
                    free(text);
                    return NULL;
                }
                len += (size_t)k;
            } else {
                text[len++] = *p;
            }
        }
    }
    memcpy(text + len, tail, strlen(tail) + 1);
    return text;
}

UTEST(schema, comparisons_count_as_steps)
{
    char *schema = repeated("{\"items\":{\"enum\":[", "#", 20000, "]}}");
    char *value = repeated("[", "-1", 20000, "]");
    ASSERT_TRUE(schema != NULL && value != NULL);
    kamak_schema *s = compile(schema);
    ASSERT_TRUE(s != NULL);
    reports r;
    memset(&r, 0, sizeof r);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, validate(s, value, &r)); /* not 4 * 10^8 comparisons */
    kamak_schema_free(s);
    free(schema);
    free(value);

    /* Objects compare in either member order, and a large one costs more. */
    s = compile("{\"const\":{\"a\":1,\"b\":[2,{}]}}");
    ASSERT_TRUE(s != NULL);
    EXPECT_TRUE(valid(s, "{\"b\":[2.0,{}],\"a\":1.0}"));
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION, validate(s, "{\"b\":[2,{}],\"c\":1}", NULL));
    kamak_schema_free(s);
}

UTEST(schema, unique_items_with_large_integers)
{
    /* 2^64 - 2048 and up share one double. They do not share a hash. */
    enum { N = 2000 };
    char *value = malloc(N * 24);
    ASSERT_TRUE(value != NULL);
    size_t len = 0;
    for (unsigned i = 0; i < N; i++) {
        len += (size_t)snprintf(value + len, 24, "%c%llu", i == 0 ? '[' : ',',
                                18446744073709549600ULL + i);
    }
    memcpy(value + len, "]", 2);
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.max_steps = 3 * N;
    kamak_schema *s = compile_opts("{\"uniqueItems\":true}", &o);
    ASSERT_TRUE(s != NULL);
    EXPECT_EQ(KAMAK_OK, validate(s, value, NULL));
    free(value);
    /* Equal values in different forms still collide, in a list long enough to be hashed. */
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION,
              validate(s, "[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,-7,-7.0]", NULL));
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION,
              validate(s, "[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,0,-0.0]", NULL));
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION,
              validate(s, "[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,1.5,1.5]", NULL));
    EXPECT_EQ(KAMAK_OK, validate(s, "[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,-1,1e30]", NULL));
    kamak_schema_free(s);
}

UTEST(schema, quoted_values_match_the_writer)
{
    static const char *const values[] = {
        "[]",
        "{}",
        "[1,-2,3.5,1e300,true,false,null]",
        "{\"a\":{\"b\":[{}]},\"c\":\"d\"}",
        "\"\\\"\\\\\\/\\b\\f\\n\\r\\t\\u0001\\u001f\\u007f\"",
        "\"\xc3\xa9\"",
    };
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        kamak_schema *s = compile("{\"enum\":[\"other\"]}");
        ASSERT_TRUE(s != NULL);
        kamak_json_doc *doc = parse(values[i]);
        char *text = NULL;
        ASSERT_EQ(KAMAK_OK, kamak_json_write(kamak_json_doc_root(doc), NULL, &text, NULL));
        EXPECT_TRUE_MSG(fails_with(s, values[i], text), text);
        kamak_free(NULL, text);
        kamak_json_doc_free(doc);
        kamak_schema_free(s);
    }
}

/* The time to report 2000 values that differ from a constant of n numbers. */
static void report_time(int *utest_result, size_t n, int64_t *took)
{
    char *schema = repeated("{\"items\":{\"const\":[", "#", n, "]}}");
    char *value = repeated("[", "0", 2000, "]");
    kamak_schema *s = schema != NULL ? compile(schema) : NULL;
    kamak_json_doc *doc = value != NULL ? parse(value) : NULL;
    int count = 0;
    int64_t start = utest_ns();
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION,
              kamak_schema_validate(s, kamak_json_doc_root(doc), count_only, &count));
    *took = utest_ns() - start;
    EXPECT_EQ(2000, count);
    kamak_json_doc_free(doc);
    kamak_schema_free(s);
    free(schema);
    free(value);
}

UTEST(schema, a_report_does_not_write_the_whole_value)
{
    /* Compared with each other: a sanitizer makes both many times slower. */
    int64_t small = 0;
    int64_t big = 0;
    report_time(utest_result, 100, &small);
    report_time(utest_result, 100000, &big);
    EXPECT_LT(big, small * 10 + (int64_t)200000000);
}

static kamak_status compile_status(const char *schema, kamak_json_error *err)
{
    kamak_json_doc *doc = parse(schema);
    kamak_schema *s = NULL;
    kamak_status st = kamak_schema_compile(kamak_json_doc_root(doc), NULL, NULL, &s, err);
    kamak_schema_free(s);
    kamak_json_doc_free(doc);
    return st;
}

UTEST(schema, large_schemas)
{
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    char *many =
        repeated("{\"$ref\":\"#a9999\",\"$defs\":{", "\"d#\":{\"$anchor\":\"a#\"}", 10000, "}}");
    ASSERT_TRUE(many != NULL);
    EXPECT_EQ(KAMAK_OK, compile_status(many, &err));
    free(many);
    many = repeated("{\"allOf\":[", "true", 40000, "]}");
    ASSERT_TRUE(many != NULL);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, compile_status(many, &err));
    EXPECT_TRUE(strstr(err.message, "too many subschemas at /allOf/") != NULL);
    free(many);
}

UTEST(schema, compile_errors_keep_the_place)
{
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED,
              compile_status(
                  "{\"properties\":{\"address\":{\"$ref\":\"https://example.com/schemas/a/very/"
                  "long/path/to/address.json\"}}}",
                  &err));
    EXPECT_TRUE_MSG(strstr(err.message, " at /properties/address/$ref") != NULL, err.message);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED,
              compile_status(
                  "{\"properties\":{\"a\":{\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
                  "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\":1}}}",
                  &err));
    EXPECT_TRUE_MSG(strstr(err.message, " at /properties/a/bbbbbbbb") != NULL, err.message);
    /* An index no array has, which is 0 modulo 2^32. */
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND,
              compile_status("{\"$ref\":\"#/allOf/4294967296\",\"allOf\":[true]}", &err));
}

/* @p head, @p n times 'n', then @p tail. */
static char *with_long_name(const char *head, size_t n, const char *tail)
{
    size_t h = strlen(head);
    size_t t = strlen(tail);
    char *text = malloc(h + n + t + 1);
    if (text != NULL) {
        memcpy(text, head, h);
        memset(text + h, 'n', n);
        memcpy(text + h + n, tail, t + 1);
    }
    return text;
}

static kamak_status status_within(const char *schema, const char *value, uint32_t max_steps)
{
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.max_steps = max_steps;
    kamak_schema *s = compile_opts(schema, &o);
    kamak_status st = s != NULL ? validate(s, value, NULL) : KAMAK_ERR_INTERNAL;
    kamak_schema_free(s);
    return st;
}

UTEST(schema, long_names_and_strings_count_as_steps)
{
    enum { LONG = 100000 }; /* some 390 steps */

    /* Hashing a member name for uniqueItems. */
    static const char unique[] =
        "{\"allOf\":[{\"uniqueItems\":true},{\"uniqueItems\":true},{\"uniqueItems\":true}]}";
    char *value = with_long_name("[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,{\"", LONG, "\":1}]");
    ASSERT_TRUE(value != NULL);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, status_within(unique, value, 1000));
    EXPECT_EQ(KAMAK_OK, status_within(unique, value, 2000));
    free(value);

    /* Comparing equal strings, and member names. */
    static const char *const heads[] = {"\"", "{\""};
    static const char *const tails[] = {"\"", "\":1}"};
    for (size_t i = 0; i < 2; i++) {
        value = with_long_name(heads[i], LONG, tails[i]);
        ASSERT_TRUE(value != NULL);
        size_t cap = 3 * strlen(value) + 100;
        char *schema = malloc(cap);
        ASSERT_TRUE(schema != NULL);
        (void)snprintf(schema, cap, "{\"allOf\":[{\"const\":%s},{\"const\":%s},{\"const\":%s}]}",
                       value, value, value);
        EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, status_within(schema, value, 1000));
        EXPECT_EQ(KAMAK_OK, status_within(schema, value, 2000));
        free(schema);
        free(value);
    }

    /* Looking a member up by a long name, in required and in properties. */
    value = with_long_name("{\"", LONG, "\":1}");
    char *schema = with_long_name("{\"required\":[\"", LONG, "\"]}");
    ASSERT_TRUE(value != NULL && schema != NULL);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, status_within(schema, value, 300));
    EXPECT_EQ(KAMAK_OK, status_within(schema, value, 1000));
    free(schema);
    schema = with_long_name("{\"properties\":{\"", LONG, "\":true}}");
    ASSERT_TRUE(schema != NULL);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, status_within(schema, value, 300));
    EXPECT_EQ(KAMAK_OK, status_within(schema, value, 1000));
    free(schema);
    free(value);

    /* An enum's values of another type. */
    schema = repeated("{\"enum\":[", "#", 2000, "]}");
    ASSERT_TRUE(schema != NULL);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, status_within(schema, "\"a\"", 1000));
    EXPECT_EQ(KAMAK_ERR_SCHEMA_VIOLATION, status_within(schema, "\"a\"", 3000));
    free(schema);
}

UTEST(schema, reports_below_long_names_count_as_steps)
{
    kamak_schema *s =
        compile("{\"additionalProperties\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}}");
    char *head = with_long_name("{\"", 100000, "\":[");
    ASSERT_TRUE(s != NULL && head != NULL);
    char *value = repeated(head, "#", 20000, "]}");
    ASSERT_TRUE(value != NULL);
    kamak_json_doc *doc = parse(value);
    ASSERT_TRUE(doc != NULL);
    int count = 0;
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED,
              kamak_schema_validate(s, kamak_json_doc_root(doc), count_only, &count));
    EXPECT_GT(count, 1000);
    EXPECT_LT(count, 3000); /* 1000000 steps of 256 bytes, not 20000 pointers */
    kamak_json_doc_free(doc);
    free(value);
    free(head);
    kamak_schema_free(s);
}

UTEST(schema, resolving_refs_is_bounded)
{
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    char *refs = repeated("{\"allOf\":[", "{\"$ref\":\"\\u0023/x-a/m99999\"}", 2000, "],\"x-a\":{");
    ASSERT_TRUE(refs != NULL);
    char *schema = repeated(refs, "\"m#\":true", 100000, "}}");
    ASSERT_TRUE(schema != NULL);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, compile_status(schema, &err));
    EXPECT_TRUE_MSG(strstr(err.message, "too much work to resolve every $ref at /allOf/") != NULL,
                    err.message);
    free(schema);
    free(refs);

    /* A large schema that is not hostile compiles. */
    refs = repeated("{\"allOf\":[", "{\"$ref\":\"\\u0023/$defs/d#\"}", 5000, "],\"$defs\":{");
    ASSERT_TRUE(refs != NULL);
    schema = repeated(refs, "\"d#\":{\"type\":\"object\"}", 5000, "}}");
    ASSERT_TRUE(schema != NULL);
    EXPECT_EQ_MSG(KAMAK_OK, compile_status(schema, &err), err.message);
    free(schema);
    free(refs);
}

/* The time to compile 10000 references to an anchor below a name of n bytes. */
static void anchor_time(int *utest_result, size_t n, int64_t *took)
{
    char *head = with_long_name("{\"$defs\":{\"t\":{\"$anchor\":\"a\"},\"", n, "\":{\"allOf\":[");
    char *schema = head != NULL ? repeated(head, "{\"$ref\":\"\\u0023a\"}", 10000, "]}}}") : NULL;
    ASSERT_TRUE(schema != NULL);
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    int64_t start = utest_ns();
    EXPECT_EQ(KAMAK_OK, compile_status(schema, &err));
    *took = utest_ns() - start;
    free(schema);
    free(head);
}

UTEST(schema, places_below_long_names_are_not_scanned_whole)
{
    /* Compared with each other: a sanitizer makes both many times slower. */
    int64_t small = 0;
    int64_t big = 0;
    anchor_time(utest_result, 10, &small);
    anchor_time(utest_result, 1000000, &big);
    EXPECT_LT(big, small * 10 + (int64_t)200000000);

    /* A cut place ends between characters, and nothing follows the cut. */
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    char *schema = repeated("{\"$defs\":{\"", "\xe2\x82\xac", 300, "~\":{\"$ref\":\"#none\"}}}");
    ASSERT_TRUE(schema != NULL);
    char *to = schema; /* repeated() puts commas */
    for (const char *p = schema; *p != '\0'; p++) {
        if (*p != ',') {
            *to++ = *p;
        }
    }
    *to = '\0';
    EXPECT_EQ(KAMAK_ERR_NOT_FOUND, compile_status(schema, &err));
    EXPECT_TRUE_MSG(kamak_utf8_valid(kamak_str_from_cstr(err.message)), err.message);
    EXPECT_TRUE_MSG(strcmp(err.message + strlen(err.message) - 3, "\xe2\x82\xac") == 0,
                    err.message);
    free(schema);
}
