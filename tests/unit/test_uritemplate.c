/* SPDX-License-Identifier: Apache-2.0 */
#include <stdlib.h>
#include <string.h>

#include "test_alloc.h"
#include "uritemplate.h"
#include "utest.h"

static kamak__uritemplate *compile(const char *t)
{
    kamak__uritemplate *ut = NULL;
    return kamak__uritemplate_compile(NULL, kamak_str_from_cstr(t), &ut) == KAMAK_OK ? ut : NULL;
}

/* Appends s and a terminator; false when they do not fit. */
static bool append(char *out, size_t cap, size_t *used, kamak_str s)
{
    if (s.len >= cap - *used) {
        return false;
    }
    if (s.len != 0) { /* s.ptr may be NULL */
        memcpy(out + *used, s.ptr, s.len);
    }
    *used += s.len;
    out[*used] = '\0';
    return true;
}

/* Matches uri against tmpl; writes "name=value;" for each defined variable. */
static bool match_str(const char *tmpl, const char *uri, char *out, size_t cap)
{
    kamak__uritemplate *t = compile(tmpl);
    if (t == NULL) {
        return false;
    }
    kamak__uri_var vars[KAMAK__URITEMPLATE_MAX_VARS];
    bool ok = kamak__uritemplate_match(t, kamak_str_from_cstr(uri), vars);
    out[0] = '\0';
    size_t used = 0;
    for (size_t i = 0; ok && i < kamak__uritemplate_var_count(t); i++) {
        if (!vars[i].defined) {
            continue;
        }
        ok = append(out, cap, &used, vars[i].name) && append(out, cap, &used, KAMAK_STR("=")) &&
             append(out, cap, &used, vars[i].value) && append(out, cap, &used, KAMAK_STR(";"));
    }
    kamak__uritemplate_free(t);
    return ok;
}

UTEST(uritemplate, compile_errors)
{
    kamak__uritemplate *t = NULL;
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR(""), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a{b"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a{}"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a{b{c}}"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a b"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a%zz"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("{a:0}"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("{a:10000}"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("{a.}"), &t));
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, kamak__uritemplate_compile(NULL, KAMAK_STR("{a*}"), &t));
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, kamak__uritemplate_compile(NULL, KAMAK_STR("{=a}"), &t));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, kamak__uritemplate_compile(NULL, KAMAK_STR("{a}/{a}"), &t));
    ASSERT_EQ(KAMAK_ERR_INVALID_UTF8, kamak__uritemplate_compile(NULL, KAMAK_STR("a\xff"), &t));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak__uritemplate_compile(NULL, KAMAK_STR("a"), NULL));
    ASSERT_TRUE(t == NULL);
}

UTEST(uritemplate, compile_oom_sweep)
{
    for (long fail = 0;; fail++) {
        test_alloc ta;
        test_alloc_init(&ta, fail);
        kamak__uritemplate *t = NULL;
        kamak_status st = kamak__uritemplate_compile(&ta.base, KAMAK_STR("file:///{a}/{b}"), &t);
        kamak__uritemplate_free(t);
        ASSERT_EQ(0, ta.live);
        if (st == KAMAK_OK) {
            break;
        }
        ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st);
    }
}

UTEST(uritemplate, operators)
{
    char out[256];
    ASSERT_TRUE(match_str("greeting://{name}", "greeting://Ada%20L", out, sizeof out));
    ASSERT_STREQ("name=Ada%20L;", out);
    ASSERT_FALSE(match_str("greeting://{name}", "greeting://a/b", out, sizeof out));
    ASSERT_TRUE(match_str("file:///{+path}", "file:///a/b/c.txt", out, sizeof out));
    ASSERT_STREQ("path=a/b/c.txt;", out);
    ASSERT_TRUE(match_str("x://h{/seg}", "x://h/one", out, sizeof out));
    ASSERT_STREQ("seg=one;", out);
    ASSERT_TRUE(match_str("x://h{/a,b}", "x://h/1/2", out, sizeof out));
    ASSERT_STREQ("a=1;b=2;", out);
    ASSERT_TRUE(match_str("x://h{/a,b}", "x://h/1", out, sizeof out));
    ASSERT_STREQ("a=1;", out);
    ASSERT_TRUE(match_str("x://h{/a}", "x://h", out, sizeof out));
    ASSERT_STREQ("", out);
    ASSERT_TRUE(match_str("x://f{.ext}", "x://f.txt", out, sizeof out));
    ASSERT_STREQ("ext=txt;", out);
    ASSERT_TRUE(match_str("x://p{;a,b}", "x://p;a=1;b", out, sizeof out));
    ASSERT_STREQ("a=1;b=;", out);
    ASSERT_TRUE(match_str("x://s{?q,lang}", "x://s?lang=en&q=cat", out, sizeof out));
    ASSERT_STREQ("q=cat;lang=en;", out);
    ASSERT_TRUE(match_str("x://s{?q}{&n}", "x://s?q=1&n=2", out, sizeof out));
    ASSERT_STREQ("q=1;n=2;", out);
    ASSERT_FALSE(match_str("x://s{?q}", "x://s?other=1", out, sizeof out));
    ASSERT_FALSE(match_str("x://s{?q}", "x://s?q=1&q=2", out, sizeof out));
    ASSERT_TRUE(match_str("x://d{#frag}", "x://d#a/b", out, sizeof out));
    ASSERT_STREQ("frag=a/b;", out);
    ASSERT_TRUE(match_str("x://{a}-{b}", "x://one-two", out, sizeof out)); /* backtracking */
    ASSERT_STREQ("a=one;b=two;", out);
    ASSERT_TRUE(match_str("x://{a:3}{b}", "x://abcdef", out, sizeof out));
    ASSERT_STREQ("a=abc;b=def;", out);
    ASSERT_FALSE(match_str("x://{a}", "y://z", out, sizeof out));
    ASSERT_TRUE(match_str("lit://only", "lit://only", out, sizeof out));
    ASSERT_FALSE(match_str("lit://only", "lit://only/", out, sizeof out));
}

UTEST(uritemplate, long_values_and_adversarial_input_terminate)
{
    char uri[4200];
    char out[8192];
    memcpy(uri, "x://", 4);
    memset(uri + 4, 'a', 4000);
    memcpy(uri + 4004, "-z", 3);
    ASSERT_TRUE(match_str("x://{a}-{b}", uri, out, sizeof out)); /* split beyond 63 units */
    /* Many variables over a long ambiguous run: bounded, so it terminates (and fails). */
    memset(uri + 4, 'a', 4000);
    uri[4004] = '\0';
    ASSERT_FALSE(match_str("x://{a}{b}{c}{d}{e}{f}{g}{h}!", uri, out, sizeof out));
}

UTEST(uritemplate, pct_decode)
{
    char out[16];
    size_t n = 0;
    ASSERT_EQ(KAMAK_OK, kamak__pct_decode(KAMAK_STR("a%20b%2F"), out, &n));
    ASSERT_EQ((size_t)4, n);
    ASSERT_EQ(0, memcmp(out, "a b/", 4));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__pct_decode(KAMAK_STR("%2"), out, &n));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__pct_decode(KAMAK_STR("%zz"), out, &n));
}

UTEST(uritemplate, names_and_literals)
{
    char out[256];
    /* Percent-encoded names and literals; an uppercase value of a label list. */
    EXPECT_TRUE(match_str("x://%41/{a%20b}", "x://%41/v", out, sizeof out));
    EXPECT_STREQ("a%20b=v;", out);
    EXPECT_FALSE(match_str("x://%41/{a}", "x://A/v", out, sizeof out)); /* compared as written */
    EXPECT_TRUE(match_str("x://f{.a,b}", "x://f.one.two", out, sizeof out));
    EXPECT_STREQ("a=one;b=two;", out);
    EXPECT_TRUE(match_str("x://{a,b}", "x://1,2", out, sizeof out));
    EXPECT_STREQ("a=1;b=2;", out);
    EXPECT_TRUE(match_str("x://{+a,b}", "x://p/q,r", out, sizeof out));
    /* A parameter list: values and bare names, in order; other names do not match. */
    EXPECT_TRUE(match_str("x://p{;a,b}", "x://p;a;b=2", out, sizeof out));
    EXPECT_STREQ("a=;b=2;", out);
    EXPECT_TRUE(match_str("x://p{;a,b}", "x://p;a", out, sizeof out));
    EXPECT_STREQ("a=;", out);
    EXPECT_FALSE(match_str("x://p{;a}", "x://p;c=1", out, sizeof out));
    EXPECT_FALSE(match_str("x://p{;long}", "x://p;lo", out, sizeof out));
    /* A continued query whose '&' is not there, and incomplete percent-encoding. */
    EXPECT_TRUE(match_str("x://s{&n}", "x://s", out, sizeof out));
    EXPECT_STREQ("", out);
    EXPECT_FALSE(match_str("x://s{&n}", "x://s?n=1", out, sizeof out));
    EXPECT_FALSE(match_str("x://{a}", "x://%4", out, sizeof out));
    EXPECT_FALSE(match_str("x://s{?q}", "x://s?q=%zz", out, sizeof out));
}

UTEST(uritemplate, more_compile_errors)
{
    static const char *const bad[] = {"{a!}", "{a", "x}", "a\"b", "a<b", "a\\b", "{a:}", "{,a}"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_TRUE_MSG(compile(bad[i]) == NULL, bad[i]);
    }
    /* One variable too many. */
    static const char entry[] = "{v00}/";
    const size_t len = sizeof entry - 1;
    char many[KAMAK__URITEMPLATE_MAX_VARS * (sizeof entry - 1) + sizeof "{z}"];
    for (size_t i = 0; i < KAMAK__URITEMPLATE_MAX_VARS; i++) {
        memcpy(many + i * len, entry, sizeof entry);
        many[i * len + 2] = (char)('0' + i / 10);
        many[i * len + 3] = (char)('0' + i % 10);
    }
    kamak__uritemplate *t = compile(many);
    ASSERT_TRUE(t != NULL);
    kamak_str last = kamak__uritemplate_var_name(t, KAMAK__URITEMPLATE_MAX_VARS - 1);
    EXPECT_EQ('v', last.ptr[0]);
    EXPECT_FALSE(kamak__uritemplate_match(t, (kamak_str){NULL, 3}, NULL));
    kamak__uritemplate_free(t);
    t = NULL;
    memcpy(many + KAMAK__URITEMPLATE_MAX_VARS * len, "{z}", sizeof "{z}");
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED,
              kamak__uritemplate_compile(NULL, kamak_str_from_cstr(many), &t));
    EXPECT_TRUE(t == NULL);
}

UTEST(uritemplate, label_values_hold_dots)
{
    char out[256];
    EXPECT_TRUE(match_str("x://f{.ext}", "x://f.tar.gz", out, sizeof out));
    EXPECT_STREQ("ext=tar.gz;", out);
    EXPECT_TRUE(match_str("x://f{.a,b}", "x://f.one.two", out, sizeof out));
    EXPECT_STREQ("a=one;b=two;", out);
    EXPECT_TRUE(match_str("x://f{.a,b}", "x://f.one.two.three", out, sizeof out));
    EXPECT_STREQ("a=one;b=two.three;", out);
    EXPECT_TRUE(match_str("x://f{.a}.txt", "x://f.tar.txt", out, sizeof out));
    EXPECT_STREQ("a=tar;", out);
}

UTEST(uritemplate, non_ascii_literals_match_their_expansion)
{
    char out[256];
    EXPECT_TRUE(match_str("x://caf\xC3\xA9/{id}", "x://caf%C3%A9/1", out, sizeof out));
    EXPECT_STREQ("id=1;", out);
    EXPECT_TRUE(match_str("x://caf\xC3\xA9/{id}", "x://caf%c3%a9/1", out, sizeof out));
    EXPECT_TRUE(match_str("x://caf\xC3\xA9/{id}", "x://caf\xC3\xA9/1", out, sizeof out));
    EXPECT_TRUE(match_str("x://caf%C3%A9/{id}", "x://caf\xC3\xA9/1", out, sizeof out));
    EXPECT_FALSE(match_str("x://caf\xC3\xA9/{id}", "x://caf%C3%A8/1", out, sizeof out));
    EXPECT_FALSE(match_str("x://caf\xC3\xA9", "x://caf%C3", out, sizeof out));
    EXPECT_FALSE(match_str("x://caf\xC3\xA9", "x://caf%C3%A", out, sizeof out));
}

UTEST(uritemplate, prefixes_count_characters)
{
    char out[256];
    EXPECT_TRUE(match_str("x://{a:3}", "x://%C3%A9%C3%A0%C3%BC", out, sizeof out));
    EXPECT_STREQ("a=%C3%A9%C3%A0%C3%BC;", out);
    EXPECT_FALSE(match_str("x://{a:2}", "x://%C3%A9%C3%A0%C3%BC", out, sizeof out));
    EXPECT_TRUE(match_str("x://{a:1}{b}", "x://%C3%A9%C3%A0", out, sizeof out));
    EXPECT_STREQ("a=%C3%A9;b=%C3%A0;", out);
    /* Backtracking does not split a character either. */
    EXPECT_FALSE(match_str("x://{a}%A9", "x://%C3%A9", out, sizeof out));
    /* Query parameters have the limit too. */
    EXPECT_TRUE(match_str("x://s{?q:3}", "x://s?q=abc", out, sizeof out));
    EXPECT_STREQ("q=abc;", out);
    EXPECT_FALSE(match_str("x://s{?q:3}", "x://s?q=abcd", out, sizeof out));
    EXPECT_TRUE(match_str("x://s{?q:3}", "x://s?q=%C3%A9%C3%A0%C3%BC", out, sizeof out));
    EXPECT_FALSE(match_str("x://s?a=1{&q:1}", "x://s?a=1&q=ab", out, sizeof out));
}

UTEST(uritemplate, a_query_after_a_reserved_value_is_not_rescanned)
{
    /* Every '?' starts a name that never ends. Each was scanned to the end of the URI. */
    enum { N = 1 << 20 };
    char *uri = malloc(N);
    ASSERT_TRUE(uri != NULL);
    memset(uri, '?', N);
    memcpy(uri, "x://", 4);
    kamak__uritemplate *t = compile("x://{+path}{?q}!");
    ASSERT_TRUE(t != NULL);
    kamak__uri_var vars[2];
    int64_t start = utest_ns();
    EXPECT_FALSE(kamak__uritemplate_match(t, (kamak_str){uri, N}, vars));
    EXPECT_LT(utest_ns() - start, (int64_t)2000000000); /* it took about 10^10 steps */
    kamak__uritemplate_free(t);
    free(uri);
}
