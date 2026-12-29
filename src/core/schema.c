/* SPDX-License-Identifier: Apache-2.0 */
/*
 * JSON Schema draft 2020-12 validator (kamak/schema.h).
 *
 * Compiling copies the schema into a document of its own and walks it once, building a node for
 * each schema the keywords reach. A $ref is resolved to a value of the copy during the walk, and
 * to that value's node after it; a target the walk did not reach (inside an ignored keyword, for
 * example) is compiled then.
 *
 * Validation walks the nodes and the value together. unevaluatedProperties and unevaluatedItems
 * need to know which members and items the other keywords of their schema evaluated, including
 * through subschemas applied in place ($ref, allOf, anyOf, oneOf, if/then/else,
 * dependentSchemas). A node that has either keyword, or whose caller asks for it, collects a
 * bitmap over the value's members or items; a subschema that succeeds ORs its bitmap into its
 * caller's, and one that fails drops it, as the specification drops the annotations of a failed
 * schema.
 *
 * The code makes no system calls and uses no floating-point library: numbers compare exactly
 * (see num_cmp), and messages are assembled by hand.
 */
#include "kamak/schema.h"

#include "buf.h"
#include "internal.h"
#include "kamak/json.h"
#include "sort.h"
#include "uritemplate.h" /* kamak__pct_decode */

enum {
    DEPTH_DEFAULT = 256,
    DEPTH_LIMIT = 1024,
    STEPS_DEFAULT = 1000000,
    NODES_LIMIT = 32768,  /* subschemas in one schema: a node takes a few hundred bytes */
    BYTES_PER_STEP = 256, /* what scanning a string costs */
    ITEMS_PER_STEP = 64,  /* what passing over members or items costs */
    REF_STEPS = 2000000,  /* the most work to find the targets of a schema's $refs */
    PUT_CHUNK = 256,      /* a name is written to a pointer in pieces of about this size */
    SHORT_CAP = 72,       /* values quoted in messages are cut to this many bytes */
    MSG_CAP = 320,        /* one violation message */
    SMALL_MARKS = 256,    /* bitmaps for up to this many members or items live on the stack */
    SMALL_UNIQUE = 16,    /* uniqueItems compares every pair up to this many items */
    ANCHOR_NAME_CUT = 40, /* names and keywords quoted in compile errors */
};

/* ------------------------------------------------------------------------- */
/* Text                                                                      */
/* ------------------------------------------------------------------------- */

/* A NUL-terminated message in a fixed buffer. What does not fit is cut at a character boundary. */
typedef struct text {
    char *p;
    size_t cap; /* bytes, including the NUL */
    size_t len;
} text;

static void text_init(text *t, char *p, size_t cap)
{
    t->p = p;
    t->cap = cap;
    t->len = 0;
    p[0] = '\0';
}

/* False if not all of it fits. */
static bool text_put(text *t, const char *s, size_t len)
{
    kamak_str all = {s, len};
    size_t n = kamak__utf8_cut(all, t->cap - 1 - t->len);
    if (n > 0) {
        memcpy(t->p + t->len, s, n);
    }
    t->len += n;
    t->p[t->len] = '\0';
    return n == len;
}

static void text_cstr(text *t, const char *s)
{
    (void)text_put(t, s, strlen(s));
}

static void text_size(text *t, size_t v)
{
    char digits[24];
    size_t i = sizeof digits;
    do {
        digits[--i] = (char)('0' + (v % 10));
        v /= 10;
    } while (v > 0);
    (void)text_put(t, digits + i, sizeof digits - i);
}

/* Appends at most @p cap bytes of @p s, cut at a character boundary, with "..." if cut. */
static void text_short(text *t, kamak_str s, size_t cap)
{
    size_t n = kamak__utf8_cut(s, cap);
    (void)text_put(t, s.ptr, n);
    if (n < s.len) {
        text_cstr(t, "...");
    }
}

/* ------------------------------------------------------------------------- */
/* Locations                                                                 */
/* ------------------------------------------------------------------------- */

/* One step of a JSON Pointer, kept on the C stack while a subtree is walked. */
typedef enum seg_kind { SEG_NAME, SEG_INDEX, SEG_RAW } seg_kind;
typedef struct seg {
    const struct seg *up;
    seg_kind kind;
    kamak_str name; /* SEG_NAME: a member name; SEG_RAW: pointer text written as it is */
    size_t index;   /* SEG_INDEX */
} seg;

/* Takes a piece of a pointer; false to be given no more. */
typedef bool (*put_fn)(void *ctx, const char *p, size_t n);

/* In pieces that end between characters, so that a full buffer ends the scan of a long name. */
static bool put_escaped(put_fn put, void *ctx, kamak_str s)
{
    size_t from = 0;
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] == '~' || s.ptr[i] == '/') {
            if (!put(ctx, s.ptr + from, i - from) || !put(ctx, s.ptr[i] == '~' ? "~0" : "~1", 2)) {
                return false;
            }
            from = i + 1;
        } else if (i - from >= PUT_CHUNK && ((unsigned char)s.ptr[i] & 0xC0u) != 0x80u) {
            if (!put(ctx, s.ptr + from, i - from)) {
                return false;
            }
            from = i;
        }
    }
    return put(ctx, s.ptr + from, s.len - from);
}

/* Writes the pointer of @p s, root first. */
static bool path_write(const seg *s, put_fn put, void *ctx)
{
    if (s == NULL) {
        return true;
    }
    if (!path_write(s->up, put, ctx)) {
        return false;
    }
    if (s->kind == SEG_RAW) {
        return put(ctx, s->name.ptr, s->name.len);
    }
    if (!put(ctx, "/", 1)) {
        return false;
    }
    if (s->kind == SEG_NAME) {
        return put_escaped(put, ctx, s->name);
    }
    char digits[24];
    text t;
    text_init(&t, digits, sizeof digits);
    text_size(&t, s->index);
    return put(ctx, t.p, t.len);
}

static bool put_text(void *ctx, const char *p, size_t n)
{
    return text_put((text *)ctx, p, n);
}

static bool put_buf(void *ctx, const char *p, size_t n)
{
    return kamak__buf_append((kamak__buf *)ctx, p, n) == KAMAK_OK;
}

/* ------------------------------------------------------------------------- */
/* Values                                                                    */
/* ------------------------------------------------------------------------- */

static kamak_str str_of(const kamak_json *v)
{
    kamak_str s = {NULL, 0};
    if (kamak_json_get_string(v, &s) != KAMAK_OK) {
        s.ptr = "";
        s.len = 0;
    }
    return s;
}

static bool bool_of(const kamak_json *v)
{
    bool b = false;
    return kamak_json_get_bool(v, &b) == KAMAK_OK && b;
}

static int cmp_u64(uint64_t a, uint64_t b)
{
    return a < b ? -1 : (a > b ? 1 : 0);
}

/* Compares an integer with a finite double, exactly. */
static int cmp_int_real(const kamak__num *a, double d)
{
    if (a->kind == KAMAK__NUM_UINT) {
        if (d < 0.0) {
            return 1;
        }
        if (d >= 18446744073709551616.0) { /* 2^64 */
            return -1;
        }
        uint64_t t = (uint64_t)d; /* d truncated; (double)t is exact, see below */
        if (a->u != t) {
            return cmp_u64(a->u, t);
        }
        /* Below 2^53 every integer is a double; at or above it d has no fraction. */
        return d - (double)t > 0.0 ? -1 : 0;
    }
    /* a->i < 0 */
    if (d >= 0.0) {
        return -1;
    }
    if (d < -9223372036854775808.0) { /* -2^63 */
        return 1;
    }
    int64_t t = (int64_t)d;
    if (a->i != t) {
        return a->i < t ? -1 : 1;
    }
    return d - (double)t < 0.0 ? 1 : 0;
}

/* Compares two numbers by their exact values. */
static int num_cmp(const kamak__num *a, const kamak__num *b)
{
    if (a->kind == KAMAK__NUM_REAL && b->kind == KAMAK__NUM_REAL) {
        return a->d < b->d ? -1 : (a->d > b->d ? 1 : 0);
    }
    if (b->kind == KAMAK__NUM_REAL) {
        return cmp_int_real(a, b->d);
    }
    if (a->kind == KAMAK__NUM_REAL) {
        return -cmp_int_real(b, a->d);
    }
    if (a->kind != b->kind) {
        return a->kind == KAMAK__NUM_SINT ? -1 : 1;
    }
    if (a->kind == KAMAK__NUM_SINT) {
        return a->i < b->i ? -1 : (a->i > b->i ? 1 : 0);
    }
    return cmp_u64(a->u, b->u);
}

static bool real_is_integral(double d)
{
    if (d >= 4503599627370496.0 || d <= -4503599627370496.0) { /* 2^52: no fraction bits left */
        return true;
    }
    return d == (double)(int64_t)d;
}

static bool num_is_integral(const kamak__num *n)
{
    return n->kind != KAMAK__NUM_REAL || real_is_integral(n->d);
}

/* @p a, a whole double >= 0 of any size, modulo @p m > 0, exactly: a = mantissa * 2^exp. */
static uint64_t real_mod(double a, uint64_t m)
{
    if (a < 18446744073709551616.0) { /* 2^64 */
        return (uint64_t)a % m;
    }
    uint64_t bits;
    memcpy(&bits, &a, sizeof bits);
    unsigned exp = (unsigned)((bits >> 52) & 0x7FFu) - 1075u; /* > 11 here */
    uint64_t r = ((bits & 0xFFFFFFFFFFFFFu) | 0x10000000000000u) % m;
    while (exp-- > 0) {
        r = r >= m - r ? r - (m - r) : r + r; /* 2r mod m, without overflow */
    }
    return r;
}

/* The magnitude of a number as it is written: digits * 10^exp. */
typedef struct decimal {
    uint64_t digits;
    int exp;
} decimal;

/* Reads number @p v from its shortest text, so that 0.1 is one tenth and not the double nearest
 * to it. That text has at most 20 digits, and none lost: they fit 64 bits. */
static bool decimal_of(const kamak_json *v, decimal *out)
{
    char s[KAMAK__NUM_TEXT];
    size_t n = kamak__json_num_text(v, s, sizeof s);
    size_t i = n > 0 && s[0] == '-' ? 1 : 0;
    out->digits = 0;
    out->exp = 0;
    bool fraction = false;
    for (; i < n && s[i] != 'e' && s[i] != 'E'; i++) {
        if (s[i] == '.') {
            fraction = true;
            continue;
        }
        uint64_t d = (uint64_t)(s[i] - '0');
        if (out->digits > (UINT64_MAX - d) / 10u) {
            if (d != 0) {
                return false;
            }
            out->exp += fraction ? 0 : 1; /* a zero that only scales */
            continue;
        }
        out->digits = out->digits * 10u + d;
        out->exp -= fraction ? 1 : 0;
    }
    if (i < n) { /* the exponent: at most three digits */
        i++;
        bool negative = i < n && s[i] == '-';
        int e = 0;
        for (i += (i < n && (s[i] == '-' || s[i] == '+')) ? 1 : 0; i < n; i++) {
            e = e * 10 + (s[i] - '0');
        }
        out->exp += negative ? -e : e;
    }
    return n > 0;
}

/* a * 10 mod m, for a < m. */
static uint64_t mul10_mod(uint64_t a, uint64_t m)
{
    uint64_t r = 0;
    for (int bit = 3; bit >= 0; bit--) { /* 10 = 0b1010 */
        r = r >= m - r ? r - (m - r) : r + r;
        if ((10u >> bit) & 1u) {
            r = r >= m - a ? r - (m - a) : r + a;
        }
    }
    return r;
}

/* x is a multiple of m > 0, as decimals. */
static bool decimal_multiple_of(decimal x, decimal m)
{
    if (x.digits == 0) {
        return true;
    }
    if (x.exp >= m.exp) {
        uint64_t r = x.digits % m.digits;
        for (int e = x.exp - m.exp; e > 0 && r != 0; e--) {
            r = mul10_mod(r, m.digits);
        }
        return r == 0;
    }
    uint64_t scaled = m.digits;
    for (int e = m.exp - x.exp; e > 0; e--) {
        if (scaled > x.digits / 10u) {
            return false; /* m, in units of x's last digit, is larger than x */
        }
        scaled *= 10u;
    }
    return x.digits % scaled == 0;
}

/* @p x is a multiple of @p m (> 0). With a whole divisor below 2^64 this uses the exact value of
 * x; otherwise both numbers count as they are written, so 0.3 is a multiple of 0.1. */
static bool num_multiple_of(const kamak_json *xv, const kamak__num *x, const kamak_json *mv,
                            const kamak__num *m)
{
    uint64_t mi = 0;
    if (m->kind == KAMAK__NUM_UINT) {
        mi = m->u;
    } else if (real_is_integral(m->d) && m->d < 18446744073709551616.0) {
        mi = (uint64_t)m->d;
    }
    if (mi != 0) {
        switch (x->kind) {
        case KAMAK__NUM_UINT:
            return x->u % mi == 0;
        case KAMAK__NUM_SINT:
            return ((uint64_t)(-(x->i + 1)) + 1u) % mi == 0;
        case KAMAK__NUM_REAL:
            break;
        }
        return real_is_integral(x->d) && real_mod(x->d < 0.0 ? -x->d : x->d, mi) == 0;
    }
    decimal dx;
    decimal dm;
    return decimal_of(xv, &dx) && decimal_of(mv, &dm) && decimal_multiple_of(dx, dm);
}

static kamak__num num_of(const kamak_json *v)
{
    kamak__num n;
    (void)kamak__json_get_num(v, &n);
    return n;
}

/* ------------------------------------------------------------------------- */
/* Formats                                                                   */
/* ------------------------------------------------------------------------- */

typedef enum format { FMT_NONE, FMT_DATE_TIME, FMT_URI, FMT_URI_TEMPLATE, FMT_BYTE } format;

static bool is_alpha(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

static bool is_hex(unsigned char c)
{
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool in_set(const char *set, unsigned char c)
{
    return c != '\0' && strchr(set, c) != NULL;
}

static bool is_unreserved(unsigned char c)
{
    return is_alpha(c) || is_digit(c) || c == '-' || c == '.' || c == '_' || c == '~';
}

static bool is_sub_delim(unsigned char c)
{
    return in_set("!$&'()*+,;=", c);
}

static size_t find_char(const char *s, size_t from, size_t to, char c)
{
    while (from < to && s[from] != c) {
        from++;
    }
    return from;
}

/* Every byte is unreserved, a sub-delim, listed in extra, or part of "%HH". */
static bool uri_run(const char *s, size_t n, const char *extra)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '%') {
            if (i + 2 >= n || !is_hex((unsigned char)s[i + 1]) ||
                !is_hex((unsigned char)s[i + 2])) {
                return false;
            }
            i += 2;
        } else if (!is_unreserved(c) && !is_sub_delim(c) && !in_set(extra, c)) {
            return false;
        }
    }
    return true;
}

static bool all_digits(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (!is_digit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

/* dec-octet "." dec-octet "." dec-octet "." dec-octet (RFC 3986 section 3.2.2) */
static bool valid_ipv4(const char *s, size_t n)
{
    size_t i = 0;
    for (int part = 0; part < 4; part++) {
        if (part > 0) {
            if (i >= n || s[i] != '.') {
                return false;
            }
            i++;
        }
        size_t start = i;
        unsigned v = 0;
        while (i < n && is_digit((unsigned char)s[i]) && i - start < 3) {
            v = v * 10 + (unsigned)(s[i] - '0');
            i++;
        }
        if (i == start || v > 255 || (i - start > 1 && s[start] == '0')) {
            return false;
        }
    }
    return i == n;
}

static bool valid_ipv6(const char *s, size_t n)
{
    unsigned groups = 0;
    bool gap = false;
    size_t i = 0;
    if (n >= 2 && s[0] == ':' && s[1] == ':') {
        gap = true;
        i = 2;
    } else if (n > 0 && s[0] == ':') {
        return false;
    }
    while (i < n) {
        size_t j = i;
        while (j < n && is_hex((unsigned char)s[j])) {
            j++;
        }
        if (j < n && s[j] == '.') { /* a trailing IPv4 address: two groups */
            if (!valid_ipv4(s + i, n - i)) {
                return false;
            }
            groups += 2;
            break;
        }
        if (j == i || j - i > 4) {
            return false;
        }
        groups++;
        i = j;
        if (i == n) {
            break;
        }
        if (s[i] != ':') {
            return false;
        }
        i++;
        if (i < n && s[i] == ':') {
            if (gap) {
                return false;
            }
            gap = true;
            i++;
        } else if (i == n) {
            return false; /* a single trailing ':' */
        }
    }
    return gap ? groups <= 7 : groups == 8;
}

/* "[" ( IPv6address / IPvFuture ) "]" without the brackets */
static bool valid_ip_literal(const char *s, size_t n)
{
    if (n > 0 && (s[0] == 'v' || s[0] == 'V')) {
        size_t i = 1;
        while (i < n && is_hex((unsigned char)s[i])) {
            i++;
        }
        if (i == 1 || i >= n || s[i] != '.' || i + 1 == n) {
            return false;
        }
        for (i++; i < n; i++) {
            unsigned char c = (unsigned char)s[i];
            if (!is_unreserved(c) && !is_sub_delim(c) && c != ':') {
                return false;
            }
        }
        return true;
    }
    return valid_ipv6(s, n);
}

/* [ userinfo "@" ] host [ ":" port ] */
static bool valid_authority(const char *s, size_t n)
{
    size_t h = 0;
    size_t at = find_char(s, 0, n, '@');
    if (at < n) {
        if (!uri_run(s, at, ":")) {
            return false;
        }
        h = at + 1;
    }
    size_t port;
    if (h < n && s[h] == '[') {
        size_t close = find_char(s, h, n, ']');
        if (close == n || !valid_ip_literal(s + h + 1, close - h - 1)) {
            return false;
        }
        port = close + 1;
        if (port < n && s[port] != ':') {
            return false;
        }
    } else {
        port = find_char(s, h, n, ':');
        if (!uri_run(s + h, port - h, "")) {
            return false;
        }
    }
    return port >= n || all_digits(s + port + 1, n - port - 1);
}

/* RFC 3986 section 3: scheme ":" hier-part [ "?" query ] [ "#" fragment ] */
static bool format_uri(const char *s, size_t n)
{
    if (n == 0 || !is_alpha((unsigned char)s[0])) {
        return false;
    }
    size_t i = 1;
    while (i < n && (is_alpha((unsigned char)s[i]) || is_digit((unsigned char)s[i]) ||
                     s[i] == '+' || s[i] == '-' || s[i] == '.')) {
        i++;
    }
    if (i == n || s[i] != ':') {
        return false;
    }
    i++;
    size_t hash = find_char(s, i, n, '#');
    if (hash < n && !uri_run(s + hash + 1, n - hash - 1, ":@/?")) {
        return false;
    }
    n = hash;
    size_t query = find_char(s, i, n, '?');
    if (query < n && !uri_run(s + query + 1, n - query - 1, ":@/?")) {
        return false;
    }
    n = query;
    if (n - i >= 2 && s[i] == '/' && s[i + 1] == '/') {
        size_t start = i + 2;
        size_t end = find_char(s, start, n, '/');
        if (!valid_authority(s + start, end - start)) {
            return false;
        }
        i = end;
    }
    return uri_run(s + i, n - i, ":@/");
}

/* varchar = ALPHA / DIGIT / "_" / pct-encoded */
static bool template_varchar(const char *e, size_t n, size_t *i)
{
    unsigned char c = (unsigned char)e[*i];
    if (is_alpha(c) || is_digit(c) || c == '_') {
        (*i)++;
        return true;
    }
    if (c == '%' && *i + 2 < n && is_hex((unsigned char)e[*i + 1]) &&
        is_hex((unsigned char)e[*i + 2])) {
        *i += 3;
        return true;
    }
    return false;
}

/* RFC 6570 section 2.2: [ operator ] variable-list, without the braces */
static bool template_expression(const char *e, size_t n)
{
    size_t i = 0;
    if (n == 0) {
        return false;
    }
    if (in_set("+#./;?&", (unsigned char)e[0])) {
        i++; /* the reserved operators "=,!@|" then fail as a varchar */
    }
    for (;;) {
        if (i >= n || !template_varchar(e, n, &i)) {
            return false;
        }
        while (i < n) {
            if (e[i] == '.') {
                i++;
                if (i >= n || !template_varchar(e, n, &i)) {
                    return false;
                }
            } else if (!template_varchar(e, n, &i)) {
                break;
            }
        }
        if (i < n && e[i] == ':') { /* prefix: 1-9 followed by up to three digits */
            size_t start = ++i;
            if (i >= n || e[i] < '1' || e[i] > '9') {
                return false;
            }
            while (i < n && is_digit((unsigned char)e[i]) && i - start < 4) {
                i++;
            }
        } else if (i < n && e[i] == '*') {
            i++;
        }
        if (i == n) {
            return true;
        }
        if (e[i] != ',') {
            return false;
        }
        i++;
    }
}

/* RFC 6570 section 2: literals and expressions. Literals may hold "'" (erratum 6937). */
static bool format_uri_template(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == '{') {
            size_t close = find_char(s, i + 1, n, '}');
            if (close == n || !template_expression(s + i + 1, close - i - 1)) {
                return false;
            }
            i = close + 1;
        } else if (c == '%') {
            if (i + 2 >= n || !is_hex((unsigned char)s[i + 1]) ||
                !is_hex((unsigned char)s[i + 2])) {
                return false;
            }
            i += 3;
        } else if (c < 0x80 && (c <= 0x20 || c == 0x7F || in_set("\"<>\\^`{|}", c))) {
            return false;
        } else {
            i++; /* bytes >= 0x80 are ucschar / iprivate, and the string is valid UTF-8 */
        }
    }
    return true;
}

/* RFC 4648 section 4: the standard alphabet, padded */
static bool format_byte(const char *s, size_t n)
{
    if (n % 4 != 0) {
        return false;
    }
    size_t pad = 0;
    if (n > 0 && s[n - 1] == '=') {
        pad = s[n - 2] == '=' ? 2 : 1;
    }
    for (size_t i = 0; i < n - pad; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!is_alpha(c) && !is_digit(c) && c != '+' && c != '/') {
            return false;
        }
    }
    return true;
}

/* Exactly @p n digits at @p s, as a number. */
static bool fixed_digits(const char *s, size_t n, unsigned *out)
{
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        if (!is_digit((unsigned char)s[i])) {
            return false;
        }
        v = v * 10 + (unsigned)(s[i] - '0');
    }
    *out = v;
    return true;
}

static unsigned days_in_month(unsigned year, unsigned month)
{
    static const unsigned char days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) {
        return 29;
    }
    return days[month - 1];
}

/* RFC 3339 section 5.6 date-time. A leap second (:60) is valid only at 23:59 UTC. */
static bool format_date_time(const char *s, size_t n)
{
    unsigned y;
    unsigned mo;
    unsigned d;
    unsigned h;
    unsigned mi;
    unsigned sec;
    if (n < 20 || !fixed_digits(s, 4, &y) || s[4] != '-' || !fixed_digits(s + 5, 2, &mo) ||
        s[7] != '-' || !fixed_digits(s + 8, 2, &d) || (s[10] != 'T' && s[10] != 't') ||
        !fixed_digits(s + 11, 2, &h) || s[13] != ':' || !fixed_digits(s + 14, 2, &mi) ||
        s[16] != ':' || !fixed_digits(s + 17, 2, &sec)) {
        return false;
    }
    size_t i = 19;
    if (s[i] == '.') {
        size_t start = ++i;
        while (i < n && is_digit((unsigned char)s[i])) {
            i++;
        }
        if (i == start) {
            return false;
        }
    }
    long offset = 0; /* minutes east of UTC */
    if (i + 1 == n && (s[i] == 'Z' || s[i] == 'z')) {
        offset = 0;
    } else if (i + 6 == n && (s[i] == '+' || s[i] == '-')) {
        unsigned oh;
        unsigned om;
        if (!fixed_digits(s + i + 1, 2, &oh) || s[i + 3] != ':' ||
            !fixed_digits(s + i + 4, 2, &om) || oh > 23 || om > 59) {
            return false;
        }
        offset = (long)(oh * 60 + om) * (s[i] == '-' ? -1 : 1);
    } else {
        return false;
    }
    if (mo < 1 || mo > 12 || d < 1 || d > days_in_month(y, mo) || h > 23 || mi > 59 || sec > 60) {
        return false;
    }
    if (sec == 60) {
        long utc = ((long)(h * 60 + mi) - offset) % 1440;
        if (utc < 0) {
            utc += 1440;
        }
        return utc == 23 * 60 + 59;
    }
    return true;
}

static bool format_check(format f, kamak_str s)
{
    switch (f) {
    case FMT_DATE_TIME:
        return format_date_time(s.ptr, s.len);
    case FMT_URI:
        return format_uri(s.ptr, s.len);
    case FMT_URI_TEMPLATE:
        return format_uri_template(s.ptr, s.len);
    case FMT_BYTE:
        return format_byte(s.ptr, s.len);
    case FMT_NONE:
        break;
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Compiled schemas                                                          */
/* ------------------------------------------------------------------------- */

enum type_bit {
    TB_NULL = 1u << 0,
    TB_BOOLEAN = 1u << 1,
    TB_OBJECT = 1u << 2,
    TB_ARRAY = 1u << 3,
    TB_NUMBER = 1u << 4,
    TB_STRING = 1u << 5,
    TB_INTEGER = 1u << 6,
};

typedef struct node node;

typedef struct named_node {
    kamak_str name;
    node *schema;
} named_node;

typedef struct named_list {
    kamak_str name;
    const kamak_json *names; /* an array of strings */
} named_list;

typedef struct node_list {
    node **items;
    size_t count;
} node_list;

struct node {
    const kamak_json *src; /* the schema in the compiled copy */
    bool is_bool;
    bool bool_value;
    bool tracks;          /* has unevaluatedProperties or unevaluatedItems */
    bool skip_additional; /* patternProperties was ignored: see kamak/schema.h */
    bool skip_pattern;    /* pattern, or an unknown format, was ignored */
    bool unique_items;
    uint8_t types; /* enum type_bit; 0 without a type keyword */
    format fmt;
    const kamak_json *type_kw;
    const kamak_json *format_kw;
    node *ref;

    named_node *props; /* sorted by name */
    size_t nprops;
    node *additional;
    node *property_names;
    node *unevaluated_props;
    const kamak_json *required;
    named_list *dep_required;
    size_t ndep_required;
    named_node *dep_schemas;
    size_t ndep_schemas;
    size_t min_props;
    size_t max_props;

    node_list prefix;
    node *items;
    node *contains;
    size_t min_contains;
    size_t max_contains;
    node *unevaluated_items;
    size_t min_items;
    size_t max_items;

    size_t min_len;
    size_t max_len;

    const kamak_json *minimum;
    const kamak_json *maximum;
    const kamak_json *ex_minimum;
    const kamak_json *ex_maximum;
    const kamak_json *multiple_of;
    const kamak_json *const_v;
    const kamak_json *enum_v;

    node_list all_of;
    node_list any_of;
    node_list one_of;
    node *not_;
    node *if_;
    node *then_;
    node *else_;
};

struct kamak_schema {
    const kamak_allocator *alloc;
    kamak_json_doc *doc; /* the copy the nodes point into */
    kamak__arena *arena; /* every node */
    node *root;
    uint32_t max_depth;
    uint32_t max_steps;
};

/* ------------------------------------------------------------------------- */
/* Keywords                                                                  */
/* ------------------------------------------------------------------------- */

typedef enum kw {
    K_UNKNOWN,
    K_SCHEMA,
    K_ID,
    K_ANCHOR,
    K_REF,
    K_DEFS,
    K_UNSUPPORTED, /* $dynamicRef, $dynamicAnchor, $vocabulary */
    K_ANNOTATION,
    K_TYPE,
    K_ENUM,
    K_CONST,
    K_MULTIPLE_OF,
    K_MAXIMUM,
    K_EX_MAXIMUM,
    K_MINIMUM,
    K_EX_MINIMUM,
    K_MAX_LENGTH,
    K_MIN_LENGTH,
    K_PATTERN,
    K_MAX_ITEMS,
    K_MIN_ITEMS,
    K_UNIQUE_ITEMS,
    K_MAX_CONTAINS,
    K_MIN_CONTAINS,
    K_MAX_PROPS,
    K_MIN_PROPS,
    K_REQUIRED,
    K_DEP_REQUIRED,
    K_PROPERTIES,
    K_PATTERN_PROPS,
    K_ADDITIONAL,
    K_PROPERTY_NAMES,
    K_UNEVAL_PROPS,
    K_PREFIX_ITEMS,
    K_ITEMS,
    K_CONTAINS,
    K_UNEVAL_ITEMS,
    K_ALL_OF,
    K_ANY_OF,
    K_ONE_OF,
    K_NOT,
    K_IF,
    K_THEN,
    K_ELSE,
    K_DEP_SCHEMAS,
    K_FORMAT,
} kw;

static const struct {
    const char *name;
    kw id;
} keywords[] = {
    {"$schema", K_SCHEMA},
    {"$id", K_ID},
    {"$anchor", K_ANCHOR},
    {"$ref", K_REF},
    {"$defs", K_DEFS},
    {"$dynamicRef", K_UNSUPPORTED},
    {"$dynamicAnchor", K_UNSUPPORTED},
    {"$vocabulary", K_UNSUPPORTED},
    {"$comment", K_ANNOTATION},
    {"title", K_ANNOTATION},
    {"description", K_ANNOTATION},
    {"default", K_ANNOTATION},
    {"examples", K_ANNOTATION},
    {"deprecated", K_ANNOTATION},
    {"readOnly", K_ANNOTATION},
    {"writeOnly", K_ANNOTATION},
    {"contentEncoding", K_ANNOTATION},
    {"contentMediaType", K_ANNOTATION},
    {"contentSchema", K_ANNOTATION},
    {"type", K_TYPE},
    {"enum", K_ENUM},
    {"const", K_CONST},
    {"multipleOf", K_MULTIPLE_OF},
    {"maximum", K_MAXIMUM},
    {"exclusiveMaximum", K_EX_MAXIMUM},
    {"minimum", K_MINIMUM},
    {"exclusiveMinimum", K_EX_MINIMUM},
    {"maxLength", K_MAX_LENGTH},
    {"minLength", K_MIN_LENGTH},
    {"pattern", K_PATTERN},
    {"maxItems", K_MAX_ITEMS},
    {"minItems", K_MIN_ITEMS},
    {"uniqueItems", K_UNIQUE_ITEMS},
    {"maxContains", K_MAX_CONTAINS},
    {"minContains", K_MIN_CONTAINS},
    {"maxProperties", K_MAX_PROPS},
    {"minProperties", K_MIN_PROPS},
    {"required", K_REQUIRED},
    {"dependentRequired", K_DEP_REQUIRED},
    {"properties", K_PROPERTIES},
    {"patternProperties", K_PATTERN_PROPS},
    {"additionalProperties", K_ADDITIONAL},
    {"propertyNames", K_PROPERTY_NAMES},
    {"unevaluatedProperties", K_UNEVAL_PROPS},
    {"prefixItems", K_PREFIX_ITEMS},
    {"items", K_ITEMS},
    {"contains", K_CONTAINS},
    {"unevaluatedItems", K_UNEVAL_ITEMS},
    {"allOf", K_ALL_OF},
    {"anyOf", K_ANY_OF},
    {"oneOf", K_ONE_OF},
    {"not", K_NOT},
    {"if", K_IF},
    {"then", K_THEN},
    {"else", K_ELSE},
    {"dependentSchemas", K_DEP_SCHEMAS},
    {"format", K_FORMAT},
};

static bool str_is(kamak_str s, const char *lit)
{
    size_t n = strlen(lit);
    return s.len == n && memcmp(s.ptr, lit, n) == 0;
}

static kw keyword_of(kamak_str name)
{
    if (name.len >= 2 && name.ptr[0] == 'x' && name.ptr[1] == '-') {
        return K_ANNOTATION;
    }
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(keywords); i++) {
        if (str_is(name, keywords[i].name)) {
            return keywords[i].id;
        }
    }
    return K_UNKNOWN;
}

static const struct {
    const char *name;
    uint8_t bit;
} type_names[] = {
    {"null", TB_NULL},     {"boolean", TB_BOOLEAN}, {"object", TB_OBJECT},   {"array", TB_ARRAY},
    {"number", TB_NUMBER}, {"string", TB_STRING},   {"integer", TB_INTEGER},
};

static uint8_t type_bit_of(const kamak_json *v)
{
    kamak_str s;
    if (kamak_json_get_string(v, &s) != KAMAK_OK) {
        return 0;
    }
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(type_names); i++) {
        if (str_is(s, type_names[i].name)) {
            return type_names[i].bit;
        }
    }
    return 0;
}

static bool dialect_ok(kamak_str s)
{
    return str_is(s, "https://json-schema.org/draft/2020-12/schema") ||
           str_is(s, "https://json-schema.org/draft/2020-12/schema#");
}

/* ^[A-Za-z_][-A-Za-z0-9._]*$ (draft 2020-12 section 8.2.2) */
static bool anchor_name_ok(kamak_str s)
{
    if (s.len == 0 || !(is_alpha((unsigned char)s.ptr[0]) || s.ptr[0] == '_')) {
        return false;
    }
    for (size_t i = 1; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if (!is_alpha(c) && !is_digit(c) && c != '-' && c != '.' && c != '_') {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Compiling                                                                 */
/* ------------------------------------------------------------------------- */

typedef struct slot {
    const kamak_json *src;
    node *n;
} slot;

typedef struct fixup {
    node *n;
    const kamak_json *target;
    kamak_str pointer; /* the decoded fragment, for messages from compiling the target */
} fixup;

typedef struct anchor {
    kamak_str name;
    node *n;
    kamak_str where; /* the pointer of the $anchor, for the message */
} anchor;

typedef struct anchor_ref {
    node *n;
    kamak_str name;
    kamak_str where; /* the pointer of the $ref, for the message */
} anchor_ref;

typedef struct cc {
    kamak_schema *s;
    kamak_schema_options opt;
    kamak_json_error *err;
    kamak_status status;
    const kamak_json *root;
    kamak_str root_id;
    slot *map; /* open addressing over src, never full */
    size_t map_cap;
    size_t map_count;
    fixup *fix;
    size_t nfix;
    size_t fix_cap;
    anchor *anchors;
    size_t nanchors;
    size_t anchor_cap;
    anchor_ref *arefs;
    size_t narefs;
    size_t aref_cap;
    size_t ref_steps; /* spent on finding the targets of $refs, at most REF_STEPS */
} cc;

/* Records a compile error; returns NULL for the caller to pass on. */
static node *cfail(cc *c, const seg *at, kamak_status st, const char *what, kamak_str quoted)
{
    if (c->status != KAMAK_OK) {
        return NULL;
    }
    c->status = st;
    if (c->err != NULL) {
        c->err->status = st;
        c->err->offset = 0;
        char path[sizeof c->err->message];
        text p;
        text_init(&p, path, sizeof path);
        (void)path_write(at, put_text, &p);
        text t;
        text_init(&t, c->err->message, sizeof c->err->message);
        text_cstr(&t, what);
        /* The place matters more than the name: a long name leaves room for it. */
        size_t used = t.len + sizeof " \"...\" at " + p.len;
        size_t room = used < sizeof c->err->message ? sizeof c->err->message - used : 0;
        if (quoted.len > 0 && (room > 0 || quoted.len <= room + 3)) {
            text_cstr(&t, " \"");
            text_short(&t, quoted, room < ANCHOR_NAME_CUT ? room : ANCHOR_NAME_CUT);
            text_cstr(&t, "\"");
        }
        text_cstr(&t, at != NULL ? " at " : " at the root");
        (void)path_write(at, put_text, &t);
    }
    return NULL;
}

static node *cfail0(cc *c, const seg *at, kamak_status st, const char *what)
{
    kamak_str none = {NULL, 0};
    return cfail(c, at, st, what, none);
}

static void set_err(kamak_json_error *err, kamak_status st, const char *msg)
{
    if (err != NULL) {
        err->status = st;
        err->offset = 0;
        text t;
        text_init(&t, err->message, sizeof err->message);
        text_cstr(&t, msg);
    }
}

static bool nomem(cc *c)
{
    if (c->status == KAMAK_OK) {
        c->status = KAMAK_ERR_NO_MEMORY;
        set_err(c->err, KAMAK_ERR_NO_MEMORY, "out of memory");
    }
    return false;
}

/* Grows a dynamic array of @p size-byte elements to hold one more. Returns the array, which may
 * have moved, or NULL. */
static void *grow(cc *c, void *items, size_t count, size_t *cap, size_t size)
{
    if (count < *cap) {
        return items;
    }
    size_t new_cap = *cap != 0 ? *cap * 2 : 16;
    size_t old_bytes;
    size_t new_bytes;
    if (kamak__mul_overflow(*cap, size, &old_bytes) ||
        kamak__mul_overflow(new_cap, size, &new_bytes)) {
        (void)nomem(c);
        return NULL;
    }
    void *p = kamak__realloc(c->s->alloc, items, old_bytes, new_bytes);
    if (p == NULL) {
        (void)nomem(c);
        return NULL;
    }
    *cap = new_cap;
    return p;
}

static size_t ptr_hash(const kamak_json *p, size_t cap)
{
    uint64_t h = (uint64_t)(uintptr_t)p;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (size_t)h & (cap - 1);
}

static node *map_get(const cc *c, const kamak_json *src)
{
    if (c->map_cap == 0) {
        return NULL;
    }
    for (size_t i = ptr_hash(src, c->map_cap);; i = (i + 1) & (c->map_cap - 1)) {
        if (c->map[i].src == src) {
            return c->map[i].n;
        }
        if (c->map[i].src == NULL) {
            return NULL;
        }
    }
}

static bool map_put(cc *c, node *n)
{
    if ((c->map_count + 1) * 2 > c->map_cap) {
        size_t cap = c->map_cap != 0 ? c->map_cap * 2 : 64;
        slot *map = (slot *)kamak__calloc(c->s->alloc, cap, sizeof *map);
        if (map == NULL) {
            return nomem(c);
        }
        for (size_t i = 0; i < c->map_cap; i++) {
            if (c->map[i].src != NULL) {
                size_t j = ptr_hash(c->map[i].src, cap);
                while (map[j].src != NULL) {
                    j = (j + 1) & (cap - 1);
                }
                map[j] = c->map[i];
            }
        }
        kamak__free(c->s->alloc, c->map);
        c->map = map;
        c->map_cap = cap;
    }
    size_t i = ptr_hash(n->src, c->map_cap);
    while (c->map[i].src != NULL) {
        i = (i + 1) & (c->map_cap - 1);
    }
    c->map[i].src = n->src;
    c->map[i].n = n;
    c->map_count++;
    return true;
}

static void *arena_n(cc *c, size_t count, size_t size)
{
    void *p = kamak__arena_alloc_n(c->s->arena, count, size);
    if (p == NULL) {
        (void)nomem(c);
    }
    return p;
}

static kamak_str arena_str(cc *c, kamak_str s)
{
    kamak_str copy = {"", 0};
    if (s.len == 0) {
        return copy;
    }
    copy = kamak__arena_strdup(c->s->arena, s);
    if (copy.ptr == NULL) {
        (void)nomem(c);
    }
    return copy;
}

static node *compile(cc *c, const kamak_json *json, const seg *at, uint32_t depth);

/* A non-negative integer (2.0 counts), capped at SIZE_MAX. */
static bool get_count(cc *c, const kamak_json *v, const seg *at, size_t *out)
{
    kamak__num n;
    if (!kamak__json_get_num(v, &n) || !num_is_integral(&n) || (n.kind == KAMAK__NUM_SINT) ||
        (n.kind == KAMAK__NUM_REAL && n.d < 0.0)) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a non-negative integer");
        return false;
    }
    if (n.kind == KAMAK__NUM_REAL) {
        *out = n.d >= (double)SIZE_MAX ? SIZE_MAX : (size_t)n.d;
    } else {
        *out = n.u > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)n.u;
    }
    return true;
}

static bool get_number(cc *c, const kamak_json *v, const seg *at, const kamak_json **out)
{
    if (kamak_json_type_of(v) != KAMAK_JSON_NUMBER) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a number");
        return false;
    }
    *out = v;
    return true;
}

static bool string_array(cc *c, const kamak_json *v, const seg *at)
{
    kamak_json_iter it;
    if (!kamak_json_arr_iter_init(v, &it)) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be an array of strings");
        return false;
    }
    const kamak_json *x;
    while ((x = kamak_json_arr_iter_next(&it)) != NULL) {
        if (kamak_json_type_of(x) != KAMAK_JSON_STRING) {
            (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be an array of strings");
            return false;
        }
    }
    return true;
}

static int name_cmp(kamak_str a, kamak_str b)
{
    size_t n = a.len < b.len ? a.len : b.len;
    int r = n > 0 ? memcmp(a.ptr, b.ptr, n) : 0;
    if (r != 0) {
        return r;
    }
    return a.len < b.len ? -1 : (a.len > b.len ? 1 : 0);
}

/* Heapsort by name. */
static void sift_down(named_node *a, size_t root, size_t n)
{
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= n) {
            return;
        }
        if (child + 1 < n && name_cmp(a[child].name, a[child + 1].name) < 0) {
            child++;
        }
        if (name_cmp(a[root].name, a[child].name) >= 0) {
            return;
        }
        named_node tmp = a[root];
        a[root] = a[child];
        a[child] = tmp;
        root = child;
    }
}

static void sort_named(named_node *a, size_t n)
{
    for (size_t i = n / 2; i-- > 0;) {
        sift_down(a, i, n);
    }
    for (size_t end = n; end-- > 1;) {
        named_node tmp = a[0];
        a[0] = a[end];
        a[end] = tmp;
        sift_down(a, 0, end);
    }
}

static node *find_named(const named_node *a, size_t n, kamak_str name)
{
    size_t lo = 0;
    size_t hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int r = name_cmp(a[mid].name, name);
        if (r == 0) {
            return a[mid].schema;
        }
        if (r < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

/* An object whose every member is a schema. */
static bool schema_map(cc *c, const kamak_json *v, const seg *at, uint32_t depth, named_node **out,
                       size_t *count)
{
    if (kamak_json_type_of(v) != KAMAK_JSON_OBJECT) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be an object");
        return false;
    }
    size_t n = kamak_json_size(v);
    named_node *items = NULL;
    if (n > 0 && (items = (named_node *)arena_n(c, n, sizeof *items)) == NULL) {
        return false;
    }
    kamak_json_iter it;
    (void)kamak_json_obj_iter_init(v, &it);
    kamak_str name;
    const kamak_json *x;
    size_t i = 0;
    while (i < n && (x = kamak_json_obj_iter_next(&it, &name)) != NULL) {
        seg child = {at, SEG_NAME, name, 0};
        items[i].name = name;
        if ((items[i].schema = compile(c, x, &child, depth + 1)) == NULL) {
            return false;
        }
        i++;
    }
    sort_named(items, n);
    *out = items;
    *count = n;
    return true;
}

/* A non-empty array of schemas. */
static bool schema_list(cc *c, const kamak_json *v, const seg *at, uint32_t depth, node_list *out)
{
    size_t n = kamak_json_size(v);
    if (kamak_json_type_of(v) != KAMAK_JSON_ARRAY || n == 0) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a non-empty array of schemas");
        return false;
    }
    if ((out->items = (node **)arena_n(c, n, sizeof *out->items)) == NULL) {
        return false;
    }
    kamak_json_iter it;
    (void)kamak_json_arr_iter_init(v, &it);
    const kamak_json *x;
    size_t i = 0;
    while ((x = kamak_json_arr_iter_next(&it)) != NULL) {
        seg child = {at, SEG_INDEX, {NULL, 0}, i};
        if ((out->items[i] = compile(c, x, &child, depth + 1)) == NULL) {
            return false;
        }
        i++;
    }
    out->count = n;
    return true;
}

static bool sub(cc *c, const kamak_json *v, const seg *at, uint32_t depth, node **out)
{
    *out = compile(c, v, at, depth + 1);
    return *out != NULL;
}

/* Unescapes one JSON Pointer token (~0, ~1) into @p out (room for tok.len bytes). */
static bool unescape_token(kamak_str tok, char *out, size_t *len)
{
    size_t o = 0;
    for (size_t i = 0; i < tok.len; i++) {
        if (tok.ptr[i] == '~') {
            if (i + 1 == tok.len || (tok.ptr[i + 1] != '0' && tok.ptr[i + 1] != '1')) {
                return false;
            }
            out[o++] = tok.ptr[i + 1] == '0' ? '~' : '/';
            i++;
        } else {
            out[o++] = tok.ptr[i];
        }
    }
    *len = o;
    return true;
}

/* Counts the search for member or item @p name in @p v, which is linear and may compare the name
 * with each member's. */
static bool charge_search(cc *c, const kamak_json *v, kamak_str name, const seg *at)
{
    size_t passes = kamak_json_size(v) / ITEMS_PER_STEP + 1;
    size_t weight = name.len / BYTES_PER_STEP + 1;
    if (passes > (REF_STEPS - c->ref_steps) / weight) {
        (void)cfail0(c, at, KAMAK_ERR_LIMIT_EXCEEDED, "too much work to resolve every $ref");
        return false;
    }
    c->ref_steps += passes * weight;
    return true;
}

/* Follows JSON Pointer @p ptr (not empty, starts with '/') from the root. */
static const kamak_json *follow_pointer(cc *c, kamak_str ptr, const seg *at)
{
    char *tok_buf = (char *)arena_n(c, ptr.len, 1);
    if (tok_buf == NULL) {
        return NULL;
    }
    const kamak_json *cur = c->root;
    size_t i = 1;
    for (;;) {
        size_t end = i;
        while (end < ptr.len && ptr.ptr[end] != '/') {
            end++;
        }
        kamak_str tok = {ptr.ptr + i, end - i};
        kamak_str name = {tok_buf, 0};
        if (!unescape_token(tok, tok_buf, &name.len)) {
            (void)cfail(c, at, KAMAK_ERR_PARSE, "invalid JSON Pointer in $ref", ptr);
            return NULL;
        }
        if (!charge_search(c, cur, name, at)) {
            return NULL;
        }
        if (kamak_json_type_of(cur) == KAMAK_JSON_OBJECT) {
            cur = kamak_json_obj_get(cur, name);
        } else if (kamak_json_type_of(cur) == KAMAK_JSON_ARRAY && name.len > 0 && name.len <= 18 &&
                   all_digits(name.ptr, name.len) && (name.len == 1 || name.ptr[0] != '0')) {
            uint64_t index = 0; /* 18 digits fit; a 32-bit size_t would wrap */
            for (size_t k = 0; k < name.len; k++) {
                index = index * 10 + (uint64_t)(name.ptr[k] - '0');
            }
            cur = index < kamak_json_size(cur) ? kamak_json_arr_get(cur, (size_t)index) : NULL;
        } else {
            cur = NULL;
        }
        if (cur == NULL) {
            (void)cfail(c, at, KAMAK_ERR_NOT_FOUND, "nothing at the $ref target", ptr);
            return NULL;
        }
        if (end == ptr.len) {
            return cur;
        }
        i = end + 1;
    }
}

/* A copy of the pointer of @p at, for a message, cut if it is long. */
static kamak_str keep_path(cc *c, const seg *at)
{
    char where[256];
    text t;
    text_init(&t, where, sizeof where);
    (void)path_write(at, put_text, &t);
    kamak_str w = {t.p, t.len};
    return arena_str(c, w);
}

/* Records where the $ref of @p n points; anchors are looked up once every one is known. */
static bool add_ref(cc *c, node *n, const kamak_json *v, const seg *at)
{
    kamak_str ref;
    if (kamak_json_get_string(v, &ref) != KAMAK_OK) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a string");
        return false;
    }
    kamak_str s = ref;
    if (c->root_id.len > 0 && s.len >= c->root_id.len &&
        memcmp(s.ptr, c->root_id.ptr, c->root_id.len) == 0 &&
        (s.len == c->root_id.len || s.ptr[c->root_id.len] == '#')) {
        s.ptr += c->root_id.len;
        s.len -= c->root_id.len;
    }
    if (s.len > 0 && s.ptr[0] != '#') {
        (void)cfail(c, at, KAMAK_ERR_UNSUPPORTED, "references to other documents are not supported",
                    ref);
        return false;
    }
    kamak_str frag = {"", 0};
    if (s.len > 1) {
        char *buf = (char *)arena_n(c, s.len - 1, 1);
        if (buf == NULL) {
            return false;
        }
        kamak_str enc = {s.ptr + 1, s.len - 1};
        frag.ptr = buf;
        if (kamak__pct_decode(enc, buf, &frag.len) != KAMAK_OK || !kamak_utf8_valid(frag)) {
            (void)cfail(c, at, KAMAK_ERR_PARSE, "invalid percent-encoding in $ref", ref);
            return false;
        }
    }
    const kamak_json *target = c->root;
    if (frag.len > 0 && frag.ptr[0] == '/') {
        if ((target = follow_pointer(c, frag, at)) == NULL) {
            return false;
        }
    } else if (frag.len > 0) {
        anchor_ref *arefs =
            (anchor_ref *)grow(c, c->arefs, c->narefs, &c->aref_cap, sizeof *c->arefs);
        if (arefs == NULL) {
            return false;
        }
        c->arefs = arefs;
        anchor_ref *r = &c->arefs[c->narefs];
        r->n = n;
        r->name = frag;
        r->where = keep_path(c, at);
        if (c->status != KAMAK_OK) {
            return false;
        }
        c->narefs++;
        return true;
    }
    fixup *fix = (fixup *)grow(c, c->fix, c->nfix, &c->fix_cap, sizeof *c->fix);
    if (fix == NULL) {
        return false;
    }
    c->fix = fix;
    c->fix[c->nfix].n = n;
    c->fix[c->nfix].target = target;
    c->fix[c->nfix].pointer = frag;
    c->nfix++;
    return true;
}

static bool add_anchor(cc *c, node *n, const kamak_json *v, const seg *at)
{
    kamak_str name;
    if (kamak_json_get_string(v, &name) != KAMAK_OK || !anchor_name_ok(name)) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a plain name");
        return false;
    }
    anchor *anchors = (anchor *)grow(c, c->anchors, c->nanchors, &c->anchor_cap, sizeof *anchors);
    if (anchors == NULL) {
        return false;
    }
    c->anchors = anchors;
    c->anchors[c->nanchors].name = name;
    c->anchors[c->nanchors].n = n;
    c->anchors[c->nanchors].where = keep_path(c, at);
    if (c->status != KAMAK_OK) {
        return false;
    }
    c->nanchors++;
    return true;
}

/* What an unknown keyword does: fail closed, or nothing. */
static bool unknown(cc *c, const seg *at, const char *what, kamak_str name)
{
    if (c->opt.unknown_keywords == KAMAK_SCHEMA_UNKNOWN_IGNORE) {
        return true;
    }
    (void)cfail(c, at, KAMAK_ERR_UNSUPPORTED, what, name);
    return false;
}

static bool compile_format(cc *c, node *n, const kamak_json *v, const seg *at)
{
    kamak_str f;
    if (kamak_json_get_string(v, &f) != KAMAK_OK) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a string");
        return false;
    }
    if (!c->opt.assert_formats) {
        return true;
    }
    static const struct {
        const char *name;
        format f;
    } formats[] = {
        {"date-time", FMT_DATE_TIME},
        {"uri", FMT_URI},
        {"uri-template", FMT_URI_TEMPLATE},
        {"byte", FMT_BYTE},
    };
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(formats); i++) {
        if (str_is(f, formats[i].name)) {
            n->fmt = formats[i].f;
            n->format_kw = v;
            return true;
        }
    }
    n->skip_pattern = true; /* like a pattern: some strings may not match */
    return unknown(c, at, "unknown format", f);
}

static bool compile_type(cc *c, node *n, const kamak_json *v, const seg *at)
{
    n->type_kw = v;
    if (kamak_json_type_of(v) == KAMAK_JSON_STRING) {
        n->types = type_bit_of(v);
        if (n->types == 0) {
            (void)cfail(c, at, KAMAK_ERR_PARSE, "unknown type", str_of(v));
            return false;
        }
        return true;
    }
    if (kamak_json_type_of(v) != KAMAK_JSON_ARRAY || kamak_json_size(v) == 0) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a type name or a non-empty array of them");
        return false;
    }
    kamak_json_iter it;
    (void)kamak_json_arr_iter_init(v, &it);
    const kamak_json *x;
    while ((x = kamak_json_arr_iter_next(&it)) != NULL) {
        uint8_t bit = type_bit_of(x);
        if (bit == 0 || (n->types & bit) != 0) {
            (void)cfail0(c, at, KAMAK_ERR_PARSE, "must list distinct type names");
            return false;
        }
        n->types = (uint8_t)(n->types | bit);
    }
    return true;
}

static bool compile_dep_required(cc *c, node *n, const kamak_json *v, const seg *at)
{
    if (kamak_json_type_of(v) != KAMAK_JSON_OBJECT) {
        (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be an object");
        return false;
    }
    size_t count = kamak_json_size(v);
    if (count > 0 &&
        (n->dep_required = (named_list *)arena_n(c, count, sizeof(named_list))) == NULL) {
        return false;
    }
    kamak_json_iter it;
    (void)kamak_json_obj_iter_init(v, &it);
    kamak_str name;
    const kamak_json *x;
    while ((x = kamak_json_obj_iter_next(&it, &name)) != NULL) {
        seg child = {at, SEG_NAME, name, 0};
        if (!string_array(c, x, &child)) {
            return false;
        }
        n->dep_required[n->ndep_required].name = name;
        n->dep_required[n->ndep_required].names = x;
        n->ndep_required++;
    }
    return true;
}

static bool compile_keyword(cc *c, node *n, kamak_str name, const kamak_json *v, const seg *at,
                            uint32_t depth, bool is_root)
{
    switch (keyword_of(name)) {
    case K_SCHEMA: {
        kamak_str d;
        if (kamak_json_get_string(v, &d) != KAMAK_OK) {
            (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a string");
            return false;
        }
        if (!dialect_ok(d)) {
            (void)cfail(c, at, KAMAK_ERR_UNSUPPORTED, "unsupported dialect", d);
            return false;
        }
        return true;
    }
    case K_ID:
        if (is_root) {
            return true; /* read before the walk */
        }
        (void)cfail0(c, at, KAMAK_ERR_UNSUPPORTED, "$id below the root is not supported");
        return false;
    case K_ANCHOR:
        return add_anchor(c, n, v, at);
    case K_REF:
        return add_ref(c, n, v, at);
    case K_DEFS: {
        named_node *defs;
        size_t count;
        return schema_map(c, v, at, depth, &defs, &count);
    }
    case K_UNSUPPORTED:
        (void)cfail(c, at, KAMAK_ERR_UNSUPPORTED, "unsupported keyword", name);
        return false;
    case K_ANNOTATION:
        return true;
    case K_TYPE:
        return compile_type(c, n, v, at);
    case K_ENUM:
        if (kamak_json_type_of(v) != KAMAK_JSON_ARRAY) {
            (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be an array");
            return false;
        }
        n->enum_v = v;
        return true;
    case K_CONST:
        n->const_v = v;
        return true;
    case K_MULTIPLE_OF: {
        kamak__num m;
        if (!kamak__json_get_num(v, &m) || m.kind == KAMAK__NUM_SINT ||
            (m.kind == KAMAK__NUM_UINT && m.u == 0) ||
            (m.kind == KAMAK__NUM_REAL && !(m.d > 0.0))) {
            (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a number greater than 0");
            return false;
        }
        n->multiple_of = v;
        return true;
    }
    case K_MAXIMUM:
        return get_number(c, v, at, &n->maximum);
    case K_EX_MAXIMUM:
        return get_number(c, v, at, &n->ex_maximum);
    case K_MINIMUM:
        return get_number(c, v, at, &n->minimum);
    case K_EX_MINIMUM:
        return get_number(c, v, at, &n->ex_minimum);
    case K_MAX_LENGTH:
        return get_count(c, v, at, &n->max_len);
    case K_MIN_LENGTH:
        return get_count(c, v, at, &n->min_len);
    case K_MAX_ITEMS:
        return get_count(c, v, at, &n->max_items);
    case K_MIN_ITEMS:
        return get_count(c, v, at, &n->min_items);
    case K_MAX_CONTAINS:
        return get_count(c, v, at, &n->max_contains);
    case K_MIN_CONTAINS:
        return get_count(c, v, at, &n->min_contains);
    case K_MAX_PROPS:
        return get_count(c, v, at, &n->max_props);
    case K_MIN_PROPS:
        return get_count(c, v, at, &n->min_props);
    case K_UNIQUE_ITEMS:
        if (kamak_json_get_bool(v, &n->unique_items) != KAMAK_OK) {
            (void)cfail0(c, at, KAMAK_ERR_PARSE, "must be a boolean");
            return false;
        }
        return true;
    case K_REQUIRED:
        if (!string_array(c, v, at)) {
            return false;
        }
        n->required = v;
        return true;
    case K_DEP_REQUIRED:
        return compile_dep_required(c, n, v, at);
    case K_PROPERTIES:
        return schema_map(c, v, at, depth, &n->props, &n->nprops);
    case K_DEP_SCHEMAS:
        return schema_map(c, v, at, depth, &n->dep_schemas, &n->ndep_schemas);
    case K_PATTERN:
        n->skip_pattern = true;
        return unknown(c, at, "unsupported keyword", name);
    case K_PATTERN_PROPS:
        n->skip_additional = true;
        return unknown(c, at, "unsupported keyword", name);
    case K_ADDITIONAL:
        return sub(c, v, at, depth, &n->additional);
    case K_PROPERTY_NAMES:
        return sub(c, v, at, depth, &n->property_names);
    case K_UNEVAL_PROPS:
        n->tracks = true;
        return sub(c, v, at, depth, &n->unevaluated_props);
    case K_PREFIX_ITEMS:
        return schema_list(c, v, at, depth, &n->prefix);
    case K_ITEMS:
        if (kamak_json_type_of(v) == KAMAK_JSON_ARRAY) {
            (void)cfail0(c, at, KAMAK_ERR_PARSE,
                         "must be a schema (draft 2020-12 lists item schemas in prefixItems)");
            return false;
        }
        return sub(c, v, at, depth, &n->items);
    case K_CONTAINS:
        return sub(c, v, at, depth, &n->contains);
    case K_UNEVAL_ITEMS:
        n->tracks = true;
        return sub(c, v, at, depth, &n->unevaluated_items);
    case K_ALL_OF:
        return schema_list(c, v, at, depth, &n->all_of);
    case K_ANY_OF:
        return schema_list(c, v, at, depth, &n->any_of);
    case K_ONE_OF:
        return schema_list(c, v, at, depth, &n->one_of);
    case K_NOT:
        return sub(c, v, at, depth, &n->not_);
    case K_IF:
        return sub(c, v, at, depth, &n->if_);
    case K_THEN:
        return sub(c, v, at, depth, &n->then_);
    case K_ELSE:
        return sub(c, v, at, depth, &n->else_);
    case K_FORMAT:
        return compile_format(c, n, v, at);
    case K_UNKNOWN:
        break;
    }
    return unknown(c, at, "unknown keyword", name);
}

static node *compile(cc *c, const kamak_json *json, const seg *at, uint32_t depth)
{
    if (depth > c->opt.max_depth) {
        return cfail0(c, at, KAMAK_ERR_LIMIT_EXCEEDED, "schema nested too deeply");
    }
    kamak_json_type t = kamak_json_type_of(json);
    if (t != KAMAK_JSON_OBJECT && t != KAMAK_JSON_BOOL) {
        return cfail0(c, at, KAMAK_ERR_PARSE, "a schema must be an object or a boolean");
    }
    if (c->map_count == NODES_LIMIT) {
        return cfail0(c, at, KAMAK_ERR_LIMIT_EXCEEDED, "too many subschemas");
    }
    node *n = (node *)arena_n(c, 1, sizeof *n);
    if (n == NULL) {
        return NULL;
    }
    memset(n, 0, sizeof *n);
    n->src = json;
    n->max_props = SIZE_MAX;
    n->max_items = SIZE_MAX;
    n->max_len = SIZE_MAX;
    n->min_contains = 1;
    n->max_contains = SIZE_MAX;
    if (!map_put(c, n)) {
        return NULL;
    }
    if (t == KAMAK_JSON_BOOL) {
        n->is_bool = true;
        n->bool_value = bool_of(json);
        return n;
    }
    kamak_json_iter it;
    (void)kamak_json_obj_iter_init(json, &it);
    kamak_str name;
    const kamak_json *v;
    while ((v = kamak_json_obj_iter_next(&it, &name)) != NULL) {
        seg child = {at, SEG_NAME, name, 0};
        if (!compile_keyword(c, n, name, v, &child, depth, at == NULL)) {
            return NULL;
        }
    }
    if (n->skip_additional) {
        n->additional = NULL; /* see kamak/schema.h: never reject what the patterns might allow */
    }
    return n;
}

/* The root's $id, without an empty fragment: references that start with it are local. */
static bool read_root_id(cc *c)
{
    const kamak_json *id = kamak_json_obj_get(c->root, KAMAK_STR("$id"));
    if (id == NULL) {
        return true;
    }
    seg at = {NULL, SEG_NAME, KAMAK_STR_INIT("$id"), 0};
    kamak_str s;
    if (kamak_json_get_string(id, &s) != KAMAK_OK) {
        (void)cfail0(c, &at, KAMAK_ERR_PARSE, "must be a string");
        return false;
    }
    if (s.len > 0 && s.ptr[s.len - 1] == '#') {
        s.len--;
    }
    if (memchr(s.ptr, '#', s.len) != NULL) {
        (void)cfail0(c, &at, KAMAK_ERR_PARSE, "must not have a fragment");
        return false;
    }
    c->root_id = s;
    return true;
}

/* By name, then in the order they were found. */
static int anchor_cmp(const void *pa, const void *pb, void *ctx)
{
    (void)ctx;
    const anchor *a = (const anchor *)pa;
    const anchor *b = (const anchor *)pb;
    int r = name_cmp(a->name, b->name);
    return r != 0 ? r : (a < b ? -1 : (a > b ? 1 : 0));
}

static int anchor_name_cmp(const void *key, const void *item, void *ctx)
{
    (void)ctx;
    return name_cmp(*(const kamak_str *)key, ((const anchor *)item)->name);
}

/* Refuses repeated $anchors and points each reference to one at its node. */
static bool resolve_anchors(cc *c)
{
    if (c->nanchors == 0 && c->narefs == 0) {
        return true;
    }
    const void **sorted =
        (const void **)arena_n(c, c->nanchors != 0 ? c->nanchors : 1, sizeof *sorted);
    if (sorted == NULL) {
        return false;
    }
    for (size_t i = 0; i < c->nanchors; i++) {
        sorted[i] = &c->anchors[i];
    }
    kamak__sort_ptrs(sorted, c->nanchors, anchor_cmp, NULL);
    for (size_t i = 1; i < c->nanchors; i++) {
        const anchor *a = (const anchor *)sorted[i];
        if (kamak_str_eq(a->name, ((const anchor *)sorted[i - 1])->name)) {
            seg at = {NULL, SEG_RAW, a->where, 0};
            (void)cfail(c, &at, KAMAK_ERR_PARSE, "duplicate $anchor", a->name);
            return false;
        }
    }
    for (size_t i = 0; i < c->narefs; i++) {
        const anchor_ref *r = &c->arefs[i];
        size_t k = kamak__bsearch_ptrs(&r->name, sorted, c->nanchors, anchor_name_cmp, NULL);
        if (k == SIZE_MAX) {
            seg at = {NULL, SEG_RAW, r->where, 0};
            (void)cfail(c, &at, KAMAK_ERR_NOT_FOUND, "no $anchor named", r->name);
            return false;
        }
        r->n->ref = ((const anchor *)sorted[k])->n;
    }
    return true;
}

/* Points every $ref at its node, compiling targets the walk did not reach. */
static bool resolve_refs(cc *c)
{
    for (size_t i = 0; i < c->nfix; i++) {
        fixup f = c->fix[i]; /* compiling may move the array */
        node *t = map_get(c, f.target);
        if (t == NULL) {
            seg at = {NULL, SEG_RAW, f.pointer, 0};
            if ((t = compile(c, f.target, &at, 0)) == NULL) {
                return false;
            }
        }
        f.n->ref = t;
    }
    return resolve_anchors(c);
}

static kamak_status resolve_options(const kamak_schema_options *in, kamak_schema_options *out)
{
    kamak_schema_options defaults = KAMAK_SCHEMA_OPTIONS_INIT;
    *out = defaults;
    if (in != NULL) {
        if (!KAMAK__OPTS_VALID(in, kamak_schema_options)) {
            return KAMAK__OPTS_ERROR(in, kamak_schema_options);
        }
        memcpy(out, in, in->struct_size);
        out->struct_size = (uint32_t)sizeof *out;
    }
    if (out->unknown_keywords != KAMAK_SCHEMA_UNKNOWN_REJECT &&
        out->unknown_keywords != KAMAK_SCHEMA_UNKNOWN_IGNORE) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (out->max_depth > DEPTH_LIMIT) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (out->max_depth == 0) {
        out->max_depth = DEPTH_DEFAULT;
    }
    if (out->max_steps == 0) {
        out->max_steps = STEPS_DEFAULT;
    }
    return KAMAK_OK;
}

/* Copies @p schema into a document of the schema's own. */
static kamak_status copy_schema(kamak_schema *s, const kamak_json *schema, kamak_json_error *err)
{
    char *text_out = NULL;
    size_t len = 0;
    kamak_status st = kamak_json_write(schema, s->alloc, &text_out, &len);
    if (st != KAMAK_OK) {
        set_err(err, st, st == KAMAK_ERR_NO_MEMORY ? "out of memory" : "cannot copy the schema");
        return st;
    }
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_depth = UINT32_MAX;
    lim.max_input_bytes = SIZE_MAX;
    lim.max_string_bytes = SIZE_MAX;
    lim.max_container_items = SIZE_MAX;
    st = kamak_json_parse(text_out, len, &lim, s->alloc, &s->doc, NULL);
    kamak_free(s->alloc, text_out);
    if (st != KAMAK_OK) {
        set_err(err, st,
                st == KAMAK_ERR_DUPLICATE_KEY ? "an object in the schema has a member name twice"
                : st == KAMAK_ERR_NO_MEMORY   ? "out of memory"
                                              : "cannot copy the schema");
    }
    return st;
}

void kamak_schema_free(kamak_schema *s)
{
    if (s == NULL) {
        return;
    }
    kamak__arena_destroy(s->arena);
    kamak_json_doc_free(s->doc);
    kamak__free(s->alloc, s);
}

kamak_status kamak_schema_compile(const kamak_json *schema, const kamak_schema_options *options,
                                  const kamak_allocator *alloc, kamak_schema **out,
                                  kamak_json_error *err)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (!KAMAK__JSON_ERROR_OK(err)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (schema == NULL || out == NULL) {
        set_err(err, KAMAK_ERR_INVALID_ARGUMENT, "invalid argument");
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    cc c;
    memset(&c, 0, sizeof c);
    kamak_status st = resolve_options(options, &c.opt);
    if (st != KAMAK_OK) {
        set_err(err, st, "invalid options");
        return st;
    }
    alloc = kamak__alloc_or_default(alloc);
    kamak_schema *s = (kamak_schema *)kamak__calloc(alloc, 1, sizeof *s);
    if (s == NULL) {
        set_err(err, KAMAK_ERR_NO_MEMORY, "out of memory");
        return KAMAK_ERR_NO_MEMORY;
    }
    s->alloc = alloc;
    s->max_depth = c.opt.max_depth;
    s->max_steps = c.opt.max_steps;
    c.s = s;
    c.err = err;
    if ((st = copy_schema(s, schema, err)) == KAMAK_OK &&
        (st = kamak__arena_create(alloc, 16384, 0, &s->arena)) != KAMAK_OK) {
        set_err(err, st, "out of memory");
    }
    if (st == KAMAK_OK) {
        c.root = kamak_json_doc_root(s->doc);
        if (kamak_json_type_of(c.root) == KAMAK_JSON_OBJECT) {
            (void)read_root_id(&c);
        }
        if (c.status == KAMAK_OK && (s->root = compile(&c, c.root, NULL, 0)) != NULL) {
            (void)resolve_refs(&c);
        }
        st = c.status;
    }
    kamak__free(alloc, c.map);
    kamak__free(alloc, c.fix);
    kamak__free(alloc, c.anchors);
    kamak__free(alloc, c.arefs);
    if (st != KAMAK_OK) {
        kamak_schema_free(s);
        return st;
    }
    *out = s;
    return KAMAK_OK;
}

/* ------------------------------------------------------------------------- */
/* Validating                                                                */
/* ------------------------------------------------------------------------- */

/* Which members (in document order) or items of the value at hand have been evaluated. */
typedef struct marks {
    uint8_t *bits;
    size_t n;
} marks;

static void mark(marks *m, size_t i)
{
    if (m != NULL) {
        m->bits[i / 8] = (uint8_t)(m->bits[i / 8] | (1u << (i % 8)));
    }
}

static bool marked(const marks *m, size_t i)
{
    return (m->bits[i / 8] & (1u << (i % 8))) != 0;
}

typedef struct vctx {
    const kamak_schema *s;
    kamak_schema_report_fn report;
    void *user;
    unsigned quiet; /* > 0: failures are not reported (inside anyOf, oneOf, not, if) */
    /* An ignored keyword (KAMAK_SCHEMA_UNKNOWN_IGNORE) applied: a success so far might have been
     * a failure. Failures are always certain. See probe(). */
    bool unsure;
    kamak_status fatal;
    uint32_t steps;
    uint32_t depth;
    kamak__buf where;
    text msg;
    char msg_buf[MSG_CAP];
} vctx;

static bool reporting(const vctx *vc)
{
    return vc->quiet == 0 && vc->fatal == KAMAK_OK;
}

static bool fatal(vctx *vc, kamak_status st)
{
    if (vc->fatal == KAMAK_OK) {
        vc->fatal = st;
    }
    return false;
}

/* Counts @p n steps of work; false (and a fatal error) once the limit is reached. */
static bool charge(vctx *vc, size_t n)
{
    if (vc->fatal != KAMAK_OK) {
        return false;
    }
    if (n > vc->s->max_steps - vc->steps) {
        return fatal(vc, KAMAK_ERR_LIMIT_EXCEEDED);
    }
    vc->steps += (uint32_t)n;
    return true;
}

/* Whether two strings are equal. Comparing long ones costs steps. */
static bool same_str(vctx *vc, kamak_str a, kamak_str b)
{
    return a.len == b.len && charge(vc, a.len / BYTES_PER_STEP) && kamak_str_eq(a, b);
}

/* Member @p name of @p obj. The search is linear, so in a large object it costs steps. */
static const kamak_json *find_member(vctx *vc, const kamak_json *obj, kamak_str name)
{
    if (!charge(vc, kamak_json_size(obj) / ITEMS_PER_STEP)) {
        return NULL;
    }
    if (name.len < BYTES_PER_STEP) {
        return kamak_json_obj_get(obj, name);
    }
    /* Many members may have names of this length: each comparison costs steps. */
    kamak_json_iter it;
    kamak_str other;
    const kamak_json *v;
    (void)kamak_json_obj_iter_init(obj, &it);
    while (vc->fatal == KAMAK_OK && (v = kamak_json_obj_iter_next(&it, &other)) != NULL) {
        if (same_str(vc, name, other)) {
            return v;
        }
    }
    return NULL;
}

static void msg_begin(vctx *vc, const char *s)
{
    text_init(&vc->msg, vc->msg_buf, sizeof vc->msg_buf);
    text_cstr(&vc->msg, s);
}

static void msg_str(vctx *vc, const char *s)
{
    text_cstr(&vc->msg, s);
}

static void msg_size(vctx *vc, size_t v)
{
    text_size(&vc->msg, v);
}

/* The start of a value as JSON: writing stops once there is more than a message shows. */
typedef struct excerpt {
    char p[SHORT_CAP + 8];
    size_t len;
} excerpt;

/* False when the excerpt is full. */
static bool excerpt_put(excerpt *e, const char *s, size_t n)
{
    size_t room = sizeof e->p - e->len;
    size_t take = n < room ? n : room;
    memcpy(e->p + e->len, s, take);
    e->len += take;
    return e->len < sizeof e->p;
}

static bool excerpt_string(excerpt *e, kamak_str s)
{
    static const char hex[] = "0123456789ABCDEF";
    static const char from[] = "\"\\\b\f\n\r\t";
    static const char to[] = "\"\\bfnrt";
    bool more = excerpt_put(e, "\"", 1);
    for (size_t i = 0; more && i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        const char *esc = c != 0 ? strchr(from, c) : NULL;
        if (esc != NULL) {
            char two[2] = {'\\', to[esc - from]};
            more = excerpt_put(e, two, sizeof two);
        } else if (c < 0x20) {
            char u[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15u]};
            more = excerpt_put(e, u, sizeof u);
        } else {
            more = excerpt_put(e, s.ptr + i, 1);
        }
    }
    return more && excerpt_put(e, "\"", 1);
}

/* Each level writes at least one byte, so a full excerpt also bounds the recursion. */
static bool excerpt_value(excerpt *e, const kamak_json *v)
{
    kamak_json_iter it;
    const kamak_json *x;
    bool first = true;
    switch (kamak_json_type_of(v)) {
    case KAMAK_JSON_BOOL:
        return bool_of(v) ? excerpt_put(e, "true", 4) : excerpt_put(e, "false", 5);
    case KAMAK_JSON_NUMBER: {
        char num[KAMAK__NUM_TEXT];
        return excerpt_put(e, num, kamak__json_num_text(v, num, sizeof num));
    }
    case KAMAK_JSON_STRING:
        return excerpt_string(e, str_of(v));
    case KAMAK_JSON_ARRAY:
        if (!excerpt_put(e, "[", 1)) {
            return false;
        }
        (void)kamak_json_arr_iter_init(v, &it);
        while ((x = kamak_json_arr_iter_next(&it)) != NULL) {
            if ((!first && !excerpt_put(e, ",", 1)) || !excerpt_value(e, x)) {
                return false;
            }
            first = false;
        }
        return excerpt_put(e, "]", 1);
    case KAMAK_JSON_OBJECT: {
        if (!excerpt_put(e, "{", 1)) {
            return false;
        }
        (void)kamak_json_obj_iter_init(v, &it);
        kamak_str name;
        while ((x = kamak_json_obj_iter_next(&it, &name)) != NULL) {
            if ((!first && !excerpt_put(e, ",", 1)) || !excerpt_string(e, name) ||
                !excerpt_put(e, ":", 1) || !excerpt_value(e, x)) {
                return false;
            }
            first = false;
        }
        return excerpt_put(e, "}", 1);
    }
    case KAMAK_JSON_NULL:
    case KAMAK_JSON_INVALID:
        break;
    }
    return excerpt_put(e, "null", 4);
}

/* Appends @p v as JSON, cut to SHORT_CAP bytes. */
static void msg_value(vctx *vc, const kamak_json *v)
{
    excerpt e;
    e.len = 0;
    (void)excerpt_value(&e, v);
    kamak_str js = {e.p, e.len};
    text_short(&vc->msg, js, SHORT_CAP);
}

/* Reports the message built since msg_begin(); returns false for the caller to pass on. */
static bool msg_end(vctx *vc, const seg *at)
{
    if (vc->fatal != KAMAK_OK) {
        return false;
    }
    kamak__buf_clear(&vc->where);
    if (!path_write(at, put_buf, &vc->where)) {
        return fatal(vc, KAMAK_ERR_NO_MEMORY);
    }
    kamak_str where = {"", 0};
    if (vc->where.len > 0) {
        where.ptr = vc->where.data; /* the buffer keeps a NUL after its bytes */
        where.len = vc->where.len;
    }
    kamak_str msg = {vc->msg.p, vc->msg.len};
    vc->report(vc->user, where, msg);
    /* A pointer through long names is built again for each violation. */
    (void)charge(vc, where.len / BYTES_PER_STEP);
    return false;
}

static bool violation(vctx *vc, const seg *at, const char *message)
{
    if (!reporting(vc)) {
        return false;
    }
    msg_begin(vc, message);
    return msg_end(vc, at);
}

/* ---- equality, as JSON Schema defines it: numbers by value, objects unordered ---- */

static bool json_eq(vctx *vc, const kamak_json *a, const kamak_json *b, uint32_t depth)
{
    if (depth > DEPTH_LIMIT) {
        return fatal(vc, KAMAK_ERR_LIMIT_EXCEEDED);
    }
    if (!charge(vc, 1)) { /* also when the types differ: an enum may have many values */
        return false;
    }
    kamak_json_type t = kamak_json_type_of(a);
    if (t != kamak_json_type_of(b)) {
        return false;
    }
    switch (t) {
    case KAMAK_JSON_NUMBER: {
        kamak__num x = num_of(a);
        kamak__num y = num_of(b);
        return num_cmp(&x, &y) == 0;
    }
    case KAMAK_JSON_STRING:
        return same_str(vc, str_of(a), str_of(b));
    case KAMAK_JSON_ARRAY: {
        if (kamak_json_size(a) != kamak_json_size(b)) {
            return false;
        }
        kamak_json_iter ia;
        kamak_json_iter ib;
        (void)kamak_json_arr_iter_init(a, &ia);
        (void)kamak_json_arr_iter_init(b, &ib);
        const kamak_json *x;
        while ((x = kamak_json_arr_iter_next(&ia)) != NULL) {
            if (!json_eq(vc, x, kamak_json_arr_iter_next(&ib), depth + 1)) {
                return false;
            }
        }
        return true;
    }
    case KAMAK_JSON_OBJECT: {
        if (kamak_json_size(a) != kamak_json_size(b)) {
            return false;
        }
        kamak_json_iter it;
        kamak_json_iter ib;
        (void)kamak_json_obj_iter_init(a, &it);
        (void)kamak_json_obj_iter_init(b, &ib);
        kamak_str name;
        const kamak_json *x;
        while ((x = kamak_json_obj_iter_next(&it, &name)) != NULL) {
            /* Equal objects mostly have their members in the same order. */
            kamak_str other;
            const kamak_json *y = kamak_json_obj_iter_next(&ib, &other);
            if (y == NULL || !same_str(vc, name, other)) {
                y = find_member(vc, b, name);
            }
            if (y == NULL || !json_eq(vc, x, y, depth + 1)) {
                return false;
            }
        }
        return true;
    }
    case KAMAK_JSON_BOOL:
        return bool_of(a) == bool_of(b);
    case KAMAK_JSON_NULL:
    case KAMAK_JSON_INVALID:
        break;
    }
    return true;
}

static uint64_t mix64(uint64_t h)
{
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

static uint64_t hash_bytes(kamak_str s)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < s.len; i++) {
        h = (h ^ (unsigned char)s.ptr[i]) * 0x100000001b3ULL;
    }
    return h;
}

/* A hash that equal values (json_eq) share. */
static uint64_t json_hash(vctx *vc, const kamak_json *v, uint32_t depth)
{
    if (depth > DEPTH_LIMIT) {
        (void)fatal(vc, KAMAK_ERR_LIMIT_EXCEEDED);
        return 0;
    }
    if (!charge(vc, 1)) {
        return 0;
    }
    switch (kamak_json_type_of(v)) {
    case KAMAK_JSON_NUMBER: {
        /* By exact value: rounded to a double, some 2000 integers near 2^64 would share a hash. */
        kamak__num n = num_of(v);
        uint64_t bits = n.u;
        uint64_t kind = 3;
        if (n.kind == KAMAK__NUM_SINT) {
            bits = (uint64_t)n.i;
            kind = 7;
        } else if (n.kind == KAMAK__NUM_REAL) {
            if (n.d >= 0.0 && n.d < 18446744073709551616.0 && real_is_integral(n.d)) {
                bits = (uint64_t)n.d; /* as the equal integer; -0.0 too */
            } else if (n.d < 0.0 && n.d >= -9223372036854775808.0 && real_is_integral(n.d)) {
                bits = (uint64_t)(int64_t)n.d;
                kind = 7;
            } else {
                memcpy(&bits, &n.d, sizeof bits);
                kind = 8;
            }
        }
        return mix64(bits ^ mix64(kind));
    }
    case KAMAK_JSON_STRING:
        if (!charge(vc, str_of(v).len / BYTES_PER_STEP)) {
            return 0;
        }
        return mix64(hash_bytes(str_of(v)) ^ 4u);
    case KAMAK_JSON_ARRAY: {
        uint64_t h = 5;
        kamak_json_iter it;
        (void)kamak_json_arr_iter_init(v, &it);
        const kamak_json *x;
        while ((x = kamak_json_arr_iter_next(&it)) != NULL) {
            h = mix64(h * 31u + json_hash(vc, x, depth + 1));
        }
        return h;
    }
    case KAMAK_JSON_OBJECT: {
        uint64_t h = 6; /* a sum: member order does not matter */
        kamak_json_iter it;
        (void)kamak_json_obj_iter_init(v, &it);
        kamak_str name;
        const kamak_json *x;
        while ((x = kamak_json_obj_iter_next(&it, &name)) != NULL) {
            if (!charge(vc, name.len / BYTES_PER_STEP)) {
                return 0;
            }
            h += mix64(hash_bytes(name) * 0x9e3779b97f4a7c15ULL + json_hash(vc, x, depth + 1));
        }
        return h;
    }
    case KAMAK_JSON_BOOL:
        return bool_of(v) ? 2 : 1;
    case KAMAK_JSON_NULL:
    case KAMAK_JSON_INVALID:
        break;
    }
    return 0;
}

typedef struct hashed {
    uint64_t hash;
    size_t index;
    const kamak_json *v;
} hashed;

static void hashed_sift(hashed *a, size_t root, size_t n)
{
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= n) {
            return;
        }
        if (child + 1 < n && a[child].hash < a[child + 1].hash) {
            child++;
        }
        if (a[root].hash >= a[child].hash) {
            return;
        }
        hashed tmp = a[root];
        a[root] = a[child];
        a[child] = tmp;
        root = child;
    }
}

static bool report_duplicate(vctx *vc, const seg *at, size_t i, size_t j)
{
    if (!reporting(vc)) {
        return false;
    }
    msg_begin(vc, "items ");
    msg_size(vc, i < j ? i : j);
    msg_str(vc, " and ");
    msg_size(vc, i < j ? j : i);
    msg_str(vc, " are equal, and items must be unique");
    return msg_end(vc, at);
}

/* uniqueItems: every pair for a few items; else sorted by hash, comparing only equal hashes. */
static bool check_unique(vctx *vc, const kamak_json *arr, const seg *at)
{
    size_t n = kamak_json_size(arr);
    if (n < 2) {
        return true;
    }
    if (n <= SMALL_UNIQUE) {
        const kamak_json *items[SMALL_UNIQUE];
        kamak_json_iter it;
        (void)kamak_json_arr_iter_init(arr, &it);
        for (size_t i = 0; i < n; i++) {
            items[i] = kamak_json_arr_iter_next(&it);
            for (size_t k = 0; k < i; k++) {
                if (json_eq(vc, items[k], items[i], 0)) {
                    return report_duplicate(vc, at, k, i);
                }
            }
        }
        return vc->fatal == KAMAK_OK;
    }
    hashed *h = (hashed *)kamak__malloc_n(vc->s->alloc, n, sizeof *h);
    if (h == NULL) {
        return fatal(vc, KAMAK_ERR_NO_MEMORY);
    }
    kamak_json_iter it;
    (void)kamak_json_arr_iter_init(arr, &it);
    for (size_t i = 0; i < n; i++) {
        h[i].v = kamak_json_arr_iter_next(&it);
        h[i].index = i;
        h[i].hash = json_hash(vc, h[i].v, 0);
    }
    for (size_t i = n / 2; i-- > 0;) {
        hashed_sift(h, i, n);
    }
    for (size_t end = n; end-- > 1;) {
        hashed tmp = h[0];
        h[0] = h[end];
        h[end] = tmp;
        hashed_sift(h, 0, end);
    }
    bool ok = vc->fatal == KAMAK_OK;
    for (size_t i = 0; ok && i < n; i++) {
        for (size_t k = i + 1; ok && k < n && h[k].hash == h[i].hash; k++) {
            if (json_eq(vc, h[i].v, h[k].v, 0)) {
                ok = report_duplicate(vc, at, h[i].index, h[k].index);
            }
        }
    }
    kamak__free(vc->s->alloc, h);
    return ok && vc->fatal == KAMAK_OK;
}

/* ---- the walk ---- */

static bool eval(vctx *vc, const node *n, const kamak_json *inst, const seg *at, marks *out);

/* True when the walk can stop: a failure that will not be reported, or a fatal error. */
static bool stop(const vctx *vc, bool ok)
{
    return vc->fatal != KAMAK_OK || (!ok && vc->quiet > 0);
}

static const char *type_name(const kamak_json *v)
{
    switch (kamak_json_type_of(v)) {
    case KAMAK_JSON_NULL:
        return "null";
    case KAMAK_JSON_BOOL:
        return "boolean";
    case KAMAK_JSON_NUMBER: {
        kamak__num n = num_of(v);
        return n.kind == KAMAK__NUM_REAL ? "number" : "integer";
    }
    case KAMAK_JSON_STRING:
        return "string";
    case KAMAK_JSON_ARRAY:
        return "array";
    case KAMAK_JSON_OBJECT:
        return "object";
    case KAMAK_JSON_INVALID:
        break;
    }
    return "unknown";
}

static uint8_t type_bits(const kamak_json *v)
{
    switch (kamak_json_type_of(v)) {
    case KAMAK_JSON_NULL:
        return TB_NULL;
    case KAMAK_JSON_BOOL:
        return TB_BOOLEAN;
    case KAMAK_JSON_NUMBER: {
        kamak__num n = num_of(v);
        return (uint8_t)(TB_NUMBER | (num_is_integral(&n) ? TB_INTEGER : 0));
    }
    case KAMAK_JSON_STRING:
        return TB_STRING;
    case KAMAK_JSON_ARRAY:
        return TB_ARRAY;
    case KAMAK_JSON_OBJECT:
        return TB_OBJECT;
    case KAMAK_JSON_INVALID:
        break;
    }
    return 0;
}

static bool check_type(vctx *vc, const node *n, const kamak_json *inst, const seg *at)
{
    if ((type_bits(inst) & n->types) != 0) {
        return true;
    }
    if (!reporting(vc)) {
        return false;
    }
    msg_begin(vc, "expected ");
    if (kamak_json_type_of(n->type_kw) == KAMAK_JSON_STRING) {
        msg_str(vc, str_of(n->type_kw).ptr);
    } else {
        kamak_json_iter it;
        (void)kamak_json_arr_iter_init(n->type_kw, &it);
        const kamak_json *x;
        bool first = true;
        while ((x = kamak_json_arr_iter_next(&it)) != NULL) {
            msg_str(vc, first ? "" : " or ");
            msg_str(vc, str_of(x).ptr);
            first = false;
        }
    }
    msg_str(vc, ", got ");
    msg_str(vc, type_name(inst));
    return msg_end(vc, at);
}

/* "<value> <what> <limit>" */
static bool report_values(vctx *vc, const seg *at, const kamak_json *v, const char *what,
                          const kamak_json *limit)
{
    if (!reporting(vc)) {
        return false;
    }
    msg_begin(vc, "");
    msg_value(vc, v);
    msg_str(vc, what);
    if (limit != NULL) {
        msg_value(vc, limit);
    }
    return msg_end(vc, at);
}

/* "<count> <unit>, at least|at most <limit> allowed" */
static bool report_count(vctx *vc, const seg *at, size_t count, const char *unit, const char *bound,
                         size_t limit)
{
    if (!reporting(vc)) {
        return false;
    }
    msg_begin(vc, "");
    msg_size(vc, count);
    msg_str(vc, unit);
    msg_str(vc, bound);
    msg_size(vc, limit);
    msg_str(vc, " allowed");
    return msg_end(vc, at);
}

static bool check_number(vctx *vc, const node *n, const kamak_json *inst, const seg *at)
{
    kamak__num x = num_of(inst);
    bool ok = true;
    if (n->minimum != NULL) {
        kamak__num lim = num_of(n->minimum);
        if (num_cmp(&x, &lim) < 0) {
            ok = report_values(vc, at, inst, " is less than the minimum ", n->minimum);
        }
    }
    if (n->ex_minimum != NULL && !stop(vc, ok)) {
        kamak__num lim = num_of(n->ex_minimum);
        if (num_cmp(&x, &lim) <= 0) {
            ok = report_values(vc, at, inst, " is not greater than the exclusive minimum ",
                               n->ex_minimum);
        }
    }
    if (n->maximum != NULL && !stop(vc, ok)) {
        kamak__num lim = num_of(n->maximum);
        if (num_cmp(&x, &lim) > 0) {
            ok = report_values(vc, at, inst, " is greater than the maximum ", n->maximum);
        }
    }
    if (n->ex_maximum != NULL && !stop(vc, ok)) {
        kamak__num lim = num_of(n->ex_maximum);
        if (num_cmp(&x, &lim) >= 0) {
            ok = report_values(vc, at, inst, " is not less than the exclusive maximum ",
                               n->ex_maximum);
        }
    }
    if (n->multiple_of != NULL && !stop(vc, ok)) {
        kamak__num m = num_of(n->multiple_of);
        if (!num_multiple_of(inst, &x, n->multiple_of, &m)) {
            ok = report_values(vc, at, inst, " is not a multiple of ", n->multiple_of);
        }
    }
    return ok;
}

static size_t code_points(kamak_str s)
{
    size_t count = 0;
    for (size_t i = 0; i < s.len; i++) {
        count += ((unsigned char)s.ptr[i] & 0xC0u) != 0x80u;
    }
    return count;
}

static bool check_string(vctx *vc, const node *n, const kamak_json *inst, const seg *at)
{
    kamak_str s = str_of(inst);
    bool ok = true;
    if (n->skip_pattern) {
        vc->unsure = true;
    }
    if ((n->min_len > 0 || n->max_len < SIZE_MAX || n->fmt != FMT_NONE) &&
        !charge(vc, s.len / BYTES_PER_STEP)) {
        return false;
    }
    if (n->min_len > 0 || n->max_len < SIZE_MAX) {
        size_t len = code_points(s);
        if (len < n->min_len) {
            ok = report_count(vc, at, len, " characters", ", at least ", n->min_len);
        } else if (len > n->max_len) {
            ok = report_count(vc, at, len, " characters", ", at most ", n->max_len);
        }
    }
    if (n->fmt != FMT_NONE && !stop(vc, ok) && !format_check(n->fmt, s)) {
        if (reporting(vc)) {
            msg_begin(vc, "");
            msg_value(vc, inst);
            msg_str(vc, " is not a valid ");
            msg_str(vc, str_of(n->format_kw).ptr);
            (void)msg_end(vc, at);
        }
        ok = false;
    }
    return ok;
}

static bool check_enum(vctx *vc, const node *n, const kamak_json *inst, const seg *at)
{
    kamak_json_iter it;
    (void)kamak_json_arr_iter_init(n->enum_v, &it);
    const kamak_json *x;
    while ((x = kamak_json_arr_iter_next(&it)) != NULL) {
        if (json_eq(vc, inst, x, 0)) {
            return true;
        }
        if (vc->fatal != KAMAK_OK) {
            return false;
        }
    }
    return report_values(vc, at, inst, " is not one of the allowed values", NULL);
}

/* What applying a schema showed. MAYBE: it succeeded, but an ignored keyword might have failed. */
typedef enum verdict { FAILS, MAYBE, HOLDS } verdict;

/* Applies @p n without reporting, for a keyword that decides by the outcome. */
static verdict probe(vctx *vc, const node *n, const kamak_json *inst, const seg *at, marks *m)
{
    bool outer = vc->unsure;
    vc->unsure = false;
    vc->quiet++;
    bool ok = eval(vc, n, inst, at, m);
    vc->quiet--;
    verdict v = !ok ? FAILS : (vc->unsure ? MAYBE : HOLDS);
    vc->unsure = outer;
    return v;
}

static bool check_any_of(vctx *vc, const node *n, const kamak_json *inst, const seg *at, marks *m)
{
    verdict best = FAILS;
    bool maybe = false;
    for (size_t i = 0; i < n->any_of.count && vc->fatal == KAMAK_OK; i++) {
        verdict v = probe(vc, n->any_of.items[i], inst, at, m);
        maybe = maybe || v == MAYBE;
        if (v > best) {
            best = v;
        }
        if (best == HOLDS && m == NULL) {
            break; /* every match adds annotations; without them one is enough */
        }
    }
    if (best == MAYBE || (m != NULL && maybe)) {
        vc->unsure = true; /* with a match too: the annotations of the others are uncertain */
    }
    if (best != FAILS || !reporting(vc)) {
        return best != FAILS;
    }
    msg_begin(vc, "matches none of the ");
    msg_size(vc, n->any_of.count);
    msg_str(vc, " anyOf alternatives");
    return msg_end(vc, at);
}

static bool check_one_of(vctx *vc, const node *n, const kamak_json *inst, const seg *at, marks *m)
{
    size_t matched = 0;
    size_t maybe = 0;
    size_t first = 0;
    for (size_t i = 0; i < n->one_of.count && matched < 2 && vc->fatal == KAMAK_OK; i++) {
        verdict v = probe(vc, n->one_of.items[i], inst, at, NULL);
        if (v == HOLDS && matched++ == 0) {
            first = i;
        }
        maybe += v == MAYBE;
    }
    if (matched == 1 && maybe == 0) {
        /* Again, for the annotations of the one that matched. */
        return m == NULL || eval(vc, n->one_of.items[first], inst, at, m);
    }
    if (matched < 2 && maybe > 0 && vc->fatal == KAMAK_OK) {
        /* Exactly one might match. Which one is not known, so all that may match annotate. */
        vc->unsure = true;
        for (size_t i = 0; m != NULL && i < n->one_of.count; i++) {
            (void)probe(vc, n->one_of.items[i], inst, at, m);
        }
        return vc->fatal == KAMAK_OK;
    }
    if (!reporting(vc)) {
        return false;
    }
    msg_begin(vc, matched == 0 ? "matches none of the " : "matches more than one of the ");
    msg_size(vc, n->one_of.count);
    msg_str(vc, " oneOf alternatives");
    return msg_end(vc, at);
}

static bool check_in_place(vctx *vc, const node *n, const kamak_json *inst, const seg *at, marks *m)
{
    bool ok = true;
    if (n->ref != NULL) {
        ok = eval(vc, n->ref, inst, at, m);
    }
    for (size_t i = 0; i < n->all_of.count && !stop(vc, ok); i++) {
        ok = eval(vc, n->all_of.items[i], inst, at, m) && ok;
    }
    if (n->any_of.count > 0 && !stop(vc, ok)) {
        ok = check_any_of(vc, n, inst, at, m) && ok;
    }
    if (n->one_of.count > 0 && !stop(vc, ok)) {
        ok = check_one_of(vc, n, inst, at, m) && ok;
    }
    if (n->not_ != NULL && !stop(vc, ok)) {
        verdict v = probe(vc, n->not_, inst, at, NULL);
        if (v == HOLDS) {
            ok = violation(vc, at, "matches a schema it must not match");
        } else if (v == MAYBE) {
            vc->unsure = true;
        }
    }
    if (n->if_ != NULL && !stop(vc, ok)) {
        verdict cond = probe(vc, n->if_, inst, at, m);
        const node *branch = cond != FAILS ? n->then_ : n->else_;
        if (cond == MAYBE) {
            /* Either branch might apply, so both annotate. Only a value that both refuse is
               certainly wrong. */
            bool then_ok = n->then_ == NULL || probe(vc, n->then_, inst, at, m) != FAILS;
            bool else_ok = n->else_ == NULL || probe(vc, n->else_, inst, at, m) != FAILS;
            if (then_ok || else_ok) {
                branch = NULL;
            }
            vc->unsure = true;
        }
        if (branch != NULL && vc->fatal == KAMAK_OK) {
            ok = eval(vc, branch, inst, at, m) && ok;
        }
    }
    if (n->ndep_schemas > 0 && kamak_json_type_of(inst) == KAMAK_JSON_OBJECT) {
        for (size_t i = 0; i < n->ndep_schemas && !stop(vc, ok); i++) {
            if (charge(vc, 1) && find_member(vc, inst, n->dep_schemas[i].name) != NULL) {
                ok = eval(vc, n->dep_schemas[i].schema, inst, at, m) && ok;
            }
        }
    }
    return ok;
}

/* additionalProperties, unevaluatedProperties, items and unevaluatedItems: false reads better as
 * "unexpected" than as "no value is allowed here". */
static bool eval_extra(vctx *vc, const node *n, const kamak_json *v, const seg *at,
                       const char *unexpected)
{
    if (n->is_bool && !n->bool_value) {
        return charge(vc, 1) && violation(vc, at, unexpected);
    }
    return eval(vc, n, v, at, NULL);
}

static bool report_required(vctx *vc, const seg *at, const kamak_json *name, kamak_str by)
{
    if (!reporting(vc)) {
        return false;
    }
    msg_begin(vc, "missing required property ");
    msg_value(vc, name);
    if (by.ptr != NULL) {
        msg_str(vc, ", which \"");
        text_short(&vc->msg, by, SHORT_CAP);
        msg_str(vc, "\" requires");
    }
    return msg_end(vc, at);
}

static bool check_required(vctx *vc, const kamak_json *inst, const kamak_json *names, const seg *at,
                           kamak_str by)
{
    bool ok = true;
    kamak_json_iter it;
    (void)kamak_json_arr_iter_init(names, &it);
    const kamak_json *name;
    while ((name = kamak_json_arr_iter_next(&it)) != NULL && !stop(vc, ok)) {
        if (!charge(vc, 1) || find_member(vc, inst, str_of(name)) == NULL) {
            ok = report_required(vc, at, name, by);
        }
    }
    return ok;
}

static bool check_object(vctx *vc, const node *n, const kamak_json *inst, const seg *at, marks *m)
{
    bool ok = true;
    if (n->skip_additional && kamak_json_size(inst) > 0) {
        vc->unsure = true;
    }
    if (n->nprops > 0 || n->additional != NULL || n->property_names != NULL || n->skip_additional) {
        kamak_json_iter it;
        (void)kamak_json_obj_iter_init(inst, &it);
        const kamak_json *name_v;
        const kamak_json *v;
        size_t i = 0;
        while ((v = kamak__json_obj_iter_next_name(&it, &name_v)) != NULL && !stop(vc, ok)) {
            kamak_str name = str_of(name_v);
            seg child = {at, SEG_NAME, name, 0};
            if (n->nprops > 0 && !charge(vc, name.len / BYTES_PER_STEP)) {
                return false;
            }
            const node *p = n->nprops > 0 ? find_named(n->props, n->nprops, name) : NULL;
            if (p != NULL) {
                ok = eval(vc, p, v, &child, NULL) && ok;
                mark(m, i);
            } else if (n->additional != NULL) {
                ok = eval_extra(vc, n->additional, v, &child, "unexpected property") && ok;
                mark(m, i);
            } else if (n->skip_additional) {
                mark(m, i);
            }
            if (n->property_names != NULL && !stop(vc, ok)) {
                ok = eval(vc, n->property_names, name_v, &child, NULL) && ok;
            }
            i++;
        }
    }
    if (n->required != NULL && !stop(vc, ok)) {
        kamak_str none = {NULL, 0};
        ok = check_required(vc, inst, n->required, at, none) && ok;
    }
    for (size_t i = 0; i < n->ndep_required && !stop(vc, ok); i++) {
        if (charge(vc, 1) && find_member(vc, inst, n->dep_required[i].name) != NULL) {
            ok = check_required(vc, inst, n->dep_required[i].names, at, n->dep_required[i].name) &&
                 ok;
        }
    }
    size_t count = kamak_json_size(inst);
    if (count < n->min_props && !stop(vc, ok)) {
        ok = report_count(vc, at, count, " properties", ", at least ", n->min_props);
    } else if (count > n->max_props && !stop(vc, ok)) {
        ok = report_count(vc, at, count, " properties", ", at most ", n->max_props);
    }
    return ok;
}

static bool check_array(vctx *vc, const node *n, const kamak_json *inst, const seg *at, marks *m)
{
    bool ok = true;
    size_t contained = 0; /* items that match contains, and those that may */
    size_t maybe = 0;
    if (n->prefix.count > 0 || n->items != NULL || n->contains != NULL) {
        kamak_json_iter it;
        (void)kamak_json_arr_iter_init(inst, &it);
        const kamak_json *v;
        size_t i = 0;
        while ((v = kamak_json_arr_iter_next(&it)) != NULL && !stop(vc, ok)) {
            seg child = {at, SEG_INDEX, {NULL, 0}, i};
            if (i < n->prefix.count) {
                ok = eval(vc, n->prefix.items[i], v, &child, NULL) && ok;
                mark(m, i);
            } else if (n->items != NULL) {
                ok = eval_extra(vc, n->items, v, &child, "unexpected item") && ok;
                mark(m, i);
            }
            if (n->contains != NULL && vc->fatal == KAMAK_OK) {
                verdict found = probe(vc, n->contains, v, &child, NULL);
                contained += found == HOLDS;
                maybe += found == MAYBE;
                if (found != FAILS) {
                    mark(m, i);
                }
            }
            i++;
        }
    }
    if (n->contains != NULL && !stop(vc, ok)) {
        if (contained + maybe < n->min_contains) {
            if (n->min_contains == 1) {
                ok = violation(vc, at, "no item matches the contains schema");
            } else {
                ok = report_count(vc, at, contained, " items match the contains schema",
                                  ", at least ", n->min_contains);
            }
        } else if (contained > n->max_contains) {
            ok = report_count(vc, at, contained, " items match the contains schema", ", at most ",
                              n->max_contains);
        } else if (contained < n->min_contains || contained + maybe > n->max_contains ||
                   (m != NULL && maybe > 0)) { /* its marks are uncertain */
            vc->unsure = true;
        }
    }
    size_t count = kamak_json_size(inst);
    if (count < n->min_items && !stop(vc, ok)) {
        ok = report_count(vc, at, count, " items", ", at least ", n->min_items);
    } else if (count > n->max_items && !stop(vc, ok)) {
        ok = report_count(vc, at, count, " items", ", at most ", n->max_items);
    }
    if (n->unique_items && !stop(vc, ok)) {
        ok = check_unique(vc, inst, at) && ok;
    }
    return ok;
}

/* unevaluatedProperties and unevaluatedItems: after every other keyword of the node. */
static bool check_unevaluated(vctx *vc, const node *n, const kamak_json *inst, kamak_json_type t,
                              const seg *at, marks *m)
{
    bool ok = true;
    size_t i = 0;
    kamak_json_iter it;
    if (t == KAMAK_JSON_OBJECT && n->unevaluated_props != NULL) {
        (void)kamak_json_obj_iter_init(inst, &it);
        kamak_str name;
        const kamak_json *v;
        while ((v = kamak_json_obj_iter_next(&it, &name)) != NULL && !stop(vc, ok)) {
            if (!marked(m, i)) {
                seg child = {at, SEG_NAME, name, 0};
                ok = eval_extra(vc, n->unevaluated_props, v, &child, "unexpected property") && ok;
                mark(m, i);
            }
            i++;
        }
    } else if (t == KAMAK_JSON_ARRAY && n->unevaluated_items != NULL) {
        (void)kamak_json_arr_iter_init(inst, &it);
        const kamak_json *v;
        while ((v = kamak_json_arr_iter_next(&it)) != NULL && !stop(vc, ok)) {
            if (!marked(m, i)) {
                seg child = {at, SEG_INDEX, {NULL, 0}, i};
                ok = eval_extra(vc, n->unevaluated_items, v, &child, "unexpected item") && ok;
                mark(m, i);
            }
            i++;
        }
    }
    return ok;
}

static bool eval_keywords(vctx *vc, const node *n, const kamak_json *inst, kamak_json_type t,
                          const seg *at, marks *m)
{
    bool ok = true;
    if (n->types != 0) {
        ok = check_type(vc, n, inst, at);
    }
    if (n->const_v != NULL && !stop(vc, ok) && !json_eq(vc, inst, n->const_v, 0)) {
        if (reporting(vc)) {
            msg_begin(vc, "expected the constant ");
            msg_value(vc, n->const_v);
            (void)msg_end(vc, at);
        }
        ok = false;
    }
    if (n->enum_v != NULL && !stop(vc, ok)) {
        ok = check_enum(vc, n, inst, at) && ok;
    }
    if (!stop(vc, ok)) {
        if (t == KAMAK_JSON_NUMBER) {
            ok = check_number(vc, n, inst, at) && ok;
        } else if (t == KAMAK_JSON_STRING) {
            ok = check_string(vc, n, inst, at) && ok;
        }
    }
    if (!stop(vc, ok)) {
        ok = check_in_place(vc, n, inst, at, m) && ok;
    }
    if (!stop(vc, ok)) {
        if (t == KAMAK_JSON_OBJECT) {
            ok = check_object(vc, n, inst, at, m) && ok;
        } else if (t == KAMAK_JSON_ARRAY) {
            ok = check_array(vc, n, inst, at, m) && ok;
        }
    }
    if (n->tracks && m != NULL && !stop(vc, ok)) {
        ok = check_unevaluated(vc, n, inst, t, at, m) && ok;
    }
    return ok;
}

/*
 * Applies node @p n to @p inst. When @p out is not NULL, the caller applies @p n in place and
 * wants to know which members or items it evaluated: on success they are ORed into @p out.
 */
static bool eval(vctx *vc, const node *n, const kamak_json *inst, const seg *at, marks *out)
{
    if (vc->fatal != KAMAK_OK) {
        return false;
    }
    if (!charge(vc, 1 + (n->is_bool ? 0 : kamak_json_size(inst) / ITEMS_PER_STEP))) {
        return false;
    }
    if (n->is_bool) {
        return n->bool_value || violation(vc, at, "no value is allowed here");
    }
    if (vc->depth >= vc->s->max_depth) {
        return fatal(vc, KAMAK_ERR_LIMIT_EXCEEDED);
    }
    vc->depth++;

    kamak_json_type t = kamak_json_type_of(inst);
    size_t size = kamak_json_size(inst);
    uint8_t small[SMALL_MARKS / 8];
    marks local = {NULL, size};
    marks *m = NULL;
    if ((out != NULL || n->tracks) && size > 0) {
        size_t bytes = (size + 7) / 8;
        local.bits = size <= SMALL_MARKS ? small : (uint8_t *)kamak__malloc(vc->s->alloc, bytes);
        if (local.bits == NULL) {
            vc->depth--;
            return fatal(vc, KAMAK_ERR_NO_MEMORY);
        }
        memset(local.bits, 0, bytes);
        m = &local;
    }

    bool ok = eval_keywords(vc, n, inst, t, at, m);

    if (m != NULL) {
        if (ok && out != NULL) {
            for (size_t i = 0; i < (size + 7) / 8; i++) {
                out->bits[i] = (uint8_t)(out->bits[i] | local.bits[i]);
            }
        }
        if (local.bits != small) {
            kamak__free(vc->s->alloc, local.bits);
        }
    }
    vc->depth--;
    return ok && vc->fatal == KAMAK_OK;
}

kamak_status kamak_schema_validate(const kamak_schema *s, const kamak_json *instance,
                                   kamak_schema_report_fn report, void *user)
{
    if (s == NULL || instance == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    vctx vc;
    memset(&vc, 0, sizeof vc);
    vc.s = s;
    vc.report = report;
    vc.user = user;
    vc.quiet = report == NULL ? 1u : 0u;
    kamak__buf_init(&vc.where, s->alloc, 0);
    bool ok = eval(&vc, s->root, instance, NULL, NULL);
    kamak__buf_dispose(&vc.where);
    if (vc.fatal != KAMAK_OK) {
        return vc.fatal;
    }
    return ok ? KAMAK_OK : KAMAK_ERR_SCHEMA_VIOLATION;
}
