/* SPDX-License-Identifier: Apache-2.0 */
#include "uritemplate.h"

typedef enum tmpl_op {
    OP_SIMPLE,    /* {x}   */
    OP_RESERVED,  /* {+x}  */
    OP_FRAGMENT,  /* {#x}  */
    OP_LABEL,     /* {.x}  */
    OP_PATH,      /* {/x}  */
    OP_PARAM,     /* {;x}  */
    OP_QUERY,     /* {?x}  */
    OP_QUERY_CONT /* {&x} */
} tmpl_op;

typedef struct tmpl_var {
    kamak_str name;
    uint32_t max_len; /* prefix modifier, in characters; 0 = none */
} tmpl_var;

typedef struct tmpl_part {
    bool is_expr;
    kamak_str literal;
    tmpl_op op;
    size_t first_var;
    size_t var_count;
} tmpl_part;

struct kamak__uritemplate {
    const kamak_allocator *alloc;
    char *text;
    tmpl_part *parts;
    size_t part_count;
    tmpl_var vars[KAMAK__URITEMPLATE_MAX_VARS];
    size_t var_count;
};

static bool is_alpha(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool is_digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

static bool is_hex(unsigned char c)
{
    return is_digit(c) || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

static bool is_unreserved(unsigned char c)
{
    return is_alpha(c) || is_digit(c) || c == '-' || c == '.' || c == '_' || c == '~';
}

static bool is_reserved(unsigned char c)
{
    switch (c) {
    case ':':
    case '/':
    case '?':
    case '#':
    case '[':
    case ']':
    case '@':
    case '!':
    case '$':
    case '&':
    case '\'':
    case '(':
    case ')':
    case '*':
    case '+':
    case ',':
    case ';':
    case '=':
        return true;
    default:
        return false;
    }
}

static char op_prefix(tmpl_op op)
{
    switch (op) {
    case OP_FRAGMENT:
        return '#';
    case OP_LABEL:
        return '.';
    case OP_PATH:
        return '/';
    case OP_PARAM:
        return ';';
    case OP_QUERY:
        return '?';
    case OP_QUERY_CONT:
        return '&';
    default:
        return 0;
    }
}

static char op_separator(tmpl_op op)
{
    switch (op) {
    case OP_LABEL:
        return '.';
    case OP_PATH:
        return '/';
    case OP_PARAM:
        return ';';
    case OP_QUERY:
    case OP_QUERY_CONT:
        return '&';
    default:
        return ',';
    }
}

/* ---- Compilation ---------------------------------------------------------- */

static kamak_status parse_expression(kamak__uritemplate *t, const char *s, size_t len,
                                     tmpl_part *part)
{
    size_t i = 0;
    part->is_expr = true;
    part->op = OP_SIMPLE;
    if (len > 0) {
        switch (s[0]) {
        case '+':
            part->op = OP_RESERVED;
            break;
        case '#':
            part->op = OP_FRAGMENT;
            break;
        case '.':
            part->op = OP_LABEL;
            break;
        case '/':
            part->op = OP_PATH;
            break;
        case ';':
            part->op = OP_PARAM;
            break;
        case '?':
            part->op = OP_QUERY;
            break;
        case '&':
            part->op = OP_QUERY_CONT;
            break;
        case '=':
        case ',':
        case '!':
        case '@':
        case '|':
            return KAMAK_ERR_UNSUPPORTED; /* reserved for future operator extensions */
        default:
            break;
        }
        if (part->op != OP_SIMPLE) {
            i = 1;
        }
    }
    part->first_var = t->var_count;
    for (;;) {
        size_t start = i;
        /* varname = varchar *( ["."] varchar ), varchar = ALPHA / DIGIT / "_" / pct-encoded */
        bool prev_dot = true;
        while (i < len) {
            unsigned char c = (unsigned char)s[i];
            if (is_alpha(c) || is_digit(c) || c == '_') {
                i++;
                prev_dot = false;
            } else if (c == '%' && i + 2 < len && is_hex((unsigned char)s[i + 1]) &&
                       is_hex((unsigned char)s[i + 2])) {
                i += 3;
                prev_dot = false;
            } else if (c == '.' && !prev_dot) {
                i++;
                prev_dot = true;
            } else {
                break;
            }
        }
        if (i == start || prev_dot) {
            return KAMAK_ERR_PARSE;
        }
        if (t->var_count == KAMAK__URITEMPLATE_MAX_VARS) {
            return KAMAK_ERR_LIMIT_EXCEEDED;
        }
        tmpl_var *v = &t->vars[t->var_count];
        v->name = (kamak_str){s + start, i - start};
        v->max_len = 0;
        for (size_t k = 0; k < t->var_count; k++) {
            if (kamak_str_eq(t->vars[k].name, v->name)) {
                return KAMAK_ERR_DUPLICATE_KEY;
            }
        }
        if (i < len && s[i] == '*') {
            return KAMAK_ERR_UNSUPPORTED;
        }
        if (i < len && s[i] == ':') {
            i++;
            uint32_t n = 0;
            size_t digits = 0;
            while (i < len && is_digit((unsigned char)s[i]) && digits < 4) {
                n = n * 10u + (uint32_t)(s[i] - '0');
                i++;
                digits++;
            }
            if (digits == 0 || n == 0 || (i < len && is_digit((unsigned char)s[i]))) {
                return KAMAK_ERR_PARSE;
            }
            v->max_len = n;
        }
        t->var_count++;
        if (i == len) {
            break;
        }
        if (s[i] != ',') {
            return KAMAK_ERR_PARSE;
        }
        i++;
    }
    part->var_count = t->var_count - part->first_var;
    return KAMAK_OK;
}

static bool literal_char_ok(unsigned char c)
{
    /* RFC 6570 section 2.1: no CTL, SP, DQUOTE, "'", "%" (unless pct-encoded),
       "<", ">", "\", "^", "`", "{", "|", "}". Non-ASCII (UTF-8) is allowed. */
    if (c <= 0x20 || c == 0x7f) {
        return false;
    }
    switch (c) {
    case '"':
    case '\'':
    case '<':
    case '>':
    case '\\':
    case '^':
    case '`':
    case '{':
    case '|':
    case '}':
        return false;
    default:
        return true;
    }
}

kamak_status kamak__uritemplate_compile(const kamak_allocator *alloc, kamak_str tmpl,
                                        kamak__uritemplate **out)
{
    if (out == NULL || (tmpl.ptr == NULL && tmpl.len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (tmpl.len == 0) {
        return KAMAK_ERR_PARSE;
    }
    if (!kamak_utf8_valid(tmpl)) {
        return KAMAK_ERR_INVALID_UTF8;
    }
    kamak__uritemplate *t = kamak__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->alloc = alloc;
    t->text = kamak__malloc(alloc, tmpl.len);
    /* A template of n bytes has at most n parts. */
    t->parts = kamak__calloc(alloc, tmpl.len, sizeof *t->parts);
    if (t->text == NULL || t->parts == NULL) {
        kamak__uritemplate_free(t);
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy(t->text, tmpl.ptr, tmpl.len);

    const char *s = t->text;
    size_t i = 0;
    kamak_status st = KAMAK_OK;
    while (i < tmpl.len && st == KAMAK_OK) {
        tmpl_part *part = &t->parts[t->part_count];
        if (s[i] == '{') {
            size_t close = i + 1;
            while (close < tmpl.len && s[close] != '}' && s[close] != '{') {
                close++;
            }
            if (close == tmpl.len || s[close] != '}') {
                st = KAMAK_ERR_PARSE;
                break;
            }
            st = parse_expression(t, s + i + 1, close - i - 1, part);
            i = close + 1;
        } else {
            size_t start = i;
            while (i < tmpl.len && s[i] != '{') {
                unsigned char c = (unsigned char)s[i];
                if (c == '%') {
                    if (i + 2 >= tmpl.len || !is_hex((unsigned char)s[i + 1]) ||
                        !is_hex((unsigned char)s[i + 2])) {
                        st = KAMAK_ERR_PARSE;
                        break;
                    }
                    i += 3;
                    continue;
                }
                if (!literal_char_ok(c)) {
                    st = KAMAK_ERR_PARSE;
                    break;
                }
                i++;
            }
            part->is_expr = false;
            part->literal = (kamak_str){s + start, i - start};
        }
        t->part_count++;
    }
    if (st != KAMAK_OK) {
        kamak__uritemplate_free(t);
        return st;
    }
    *out = t;
    return KAMAK_OK;
}

void kamak__uritemplate_free(kamak__uritemplate *t)
{
    if (t == NULL) {
        return;
    }
    kamak__free(t->alloc, t->parts);
    kamak__free(t->alloc, t->text);
    kamak__free(t->alloc, t);
}

size_t kamak__uritemplate_var_count(const kamak__uritemplate *t)
{
    return t->var_count;
}

kamak_str kamak__uritemplate_var_name(const kamak__uritemplate *t, size_t i)
{
    KAMAK__ASSERT(i < t->var_count);
    return t->vars[i].name;
}

/* ---- Matching ----------------------------------------------------------------- */

typedef struct match_ctx {
    const kamak__uritemplate *t;
    const char *uri;
    size_t len;
    kamak__uri_var *vars;
    uint32_t budget; /* positions tried */
    uint64_t work;   /* bytes scanned */
} match_ctx;

#define MATCH_BUDGET 20000u
/* Enough for a long URI to be scanned by many variables, whatever its length. */
#define MATCH_WORK(len) ((uint64_t)(len) * 64u + 100000u)

/* Charges @p n scanned bytes. When the work runs out, matching gives up. */
static void charge(match_ctx *m, size_t n)
{
    if (n >= m->work) {
        m->work = 0;
        m->budget = 0;
    } else {
        m->work -= n;
    }
}

static unsigned hex_value(unsigned char c)
{
    if (is_digit(c)) {
        return (unsigned)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (unsigned)(c - 'a' + 10);
    }
    return (unsigned)(c - 'A' + 10);
}

/* The byte that the "%XX" at @p p stands for. */
static unsigned char triplet(const char *p)
{
    return (unsigned char)((hex_value((unsigned char)p[1]) << 4) | hex_value((unsigned char)p[2]));
}

/* A UTF-8 continuation byte: it belongs to the character before it. */
static bool is_continuation(unsigned char c)
{
    return (c & 0xC0u) == 0x80u;
}

static bool match_parts(match_ctx *m, size_t part, size_t pos);

/* Length of one value unit at pos (1 char, or 3 for "%XX"), or 0 if not allowed. @p last: no
 * variable of the expression follows, so a label value may hold a '.', which is unreserved. */
static size_t unit_len(const match_ctx *m, size_t pos, tmpl_op op, bool last)
{
    unsigned char c = (unsigned char)m->uri[pos];
    if (c == '%') {
        return (pos + 2 < m->len && is_hex((unsigned char)m->uri[pos + 1]) &&
                is_hex((unsigned char)m->uri[pos + 2]))
                   ? 3
                   : 0;
    }
    if (op == OP_RESERVED || op == OP_FRAGMENT) {
        return (is_unreserved(c) || is_reserved(c)) ? 1 : 0;
    }
    if (op == OP_LABEL && c == '.' && !last) {
        return 0; /* the separator */
    }
    return is_unreserved(c) ? 1 : 0;
}

/* The unit at @p pos continues the UTF-8 character of the unit before it. Prefix lengths count
 * characters (RFC 6570 section 2.4.1), so such a unit counts for nothing. */
static bool unit_continues(const match_ctx *m, size_t pos, size_t unit)
{
    return unit == 3 && is_continuation(triplet(m->uri + pos));
}

/* The end of the longest value at @p pos of at most @p max characters (0: any number). */
static size_t value_end(match_ctx *m, size_t pos, tmpl_op op, bool last, uint32_t max)
{
    size_t end = pos;
    uint32_t chars = 0;
    while (end < m->len) {
        size_t u = unit_len(m, end, op, last);
        if (u == 0) {
            break;
        }
        if (end == pos || !unit_continues(m, end, u)) {
            if (max != 0 && chars == max) {
                break;
            }
            chars++;
        }
        end += u;
    }
    charge(m, end - pos);
    return end;
}

static void undefine_from(match_ctx *m, const tmpl_part *p, size_t k)
{
    for (; k < p->var_count; k++) {
        m->vars[p->first_var + k].defined = false;
        m->vars[p->first_var + k].value = (kamak_str){NULL, 0};
    }
}

/* Matches variable k of expression p starting at pos (after its prefix or separator). */
static bool match_item(match_ctx *m, size_t part, size_t k, size_t pos)
{
    if (m->budget == 0) {
        return false;
    }
    m->budget--;
    const tmpl_part *p = &m->t->parts[part];
    const tmpl_var *var = &m->t->vars[p->first_var + k];
    kamak__uri_var *out = &m->vars[p->first_var + k];
    size_t vstart = pos;

    if (p->op == OP_PARAM) {
        /* ";name" or ";name=value" */
        if (m->len - pos < var->name.len ||
            memcmp(m->uri + pos, var->name.ptr, var->name.len) != 0) {
            return false;
        }
        pos += var->name.len;
        if (pos < m->len && m->uri[pos] == '=') {
            pos++;
        } else {
            out->defined = true;
            out->value = (kamak_str){m->uri + pos, 0};
            if (k + 1 < p->var_count && pos < m->len && m->uri[pos] == ';' &&
                match_item(m, part, k + 1, pos + 1)) {
                return true;
            }
            undefine_from(m, p, k + 1);
            return match_parts(m, part + 1, pos);
        }
        vstart = pos;
    }

    /* Longest run of allowed units first, then shorter ones, one character at a time. */
    size_t end = value_end(m, vstart, p->op, k + 1 == p->var_count, var->max_len);
    for (;;) {
        out->defined = true;
        out->value = (kamak_str){m->uri + vstart, end - vstart};
        if (k + 1 < p->var_count && end < m->len && m->uri[end] == op_separator(p->op) &&
            match_item(m, part, k + 1, end + 1)) {
            return true;
        }
        undefine_from(m, p, k + 1);
        if (match_parts(m, part + 1, end)) {
            return true;
        }
        if (m->budget == 0 || end == vstart) {
            break;
        }
        /* Step back one character. A '%' cannot be a hex digit, so "%XX" is unambiguous. */
        size_t unit;
        do {
            unit = (end - vstart >= 3 && m->uri[end - 3] == '%') ? 3 : 1;
            end -= unit;
        } while (end > vstart && unit_continues(m, end, unit));
    }
    out->defined = false;
    return false;
}

/* "?a=1&b=2" style: names in any order, each a template variable, at most once. */
static bool match_query(match_ctx *m, size_t part, size_t pos)
{
    const tmpl_part *p = &m->t->parts[part];
    undefine_from(m, p, 0);
    if (pos >= m->len || m->uri[pos] != op_prefix(p->op)) {
        return match_parts(m, part + 1, pos);
    }
    size_t longest = 0; /* a longer name is none of ours, so the scan can stop there */
    for (size_t k = 0; k < p->var_count; k++) {
        size_t n = m->t->vars[p->first_var + k].name.len;
        longest = n > longest ? n : longest;
    }
    size_t i = pos + 1;
    for (;;) {
        size_t name_start = i;
        while (i < m->len && i - name_start <= longest && m->uri[i] != '=' && m->uri[i] != '&' &&
               m->uri[i] != '#') {
            i++;
        }
        charge(m, i - name_start);
        kamak_str name = {m->uri + name_start, i - name_start};
        const tmpl_var *var = NULL;
        kamak__uri_var *slot = NULL;
        for (size_t k = 0; k < p->var_count; k++) {
            if (kamak_str_eq(m->t->vars[p->first_var + k].name, name)) {
                var = &m->t->vars[p->first_var + k];
                slot = &m->vars[p->first_var + k];
                break;
            }
        }
        if (slot == NULL || slot->defined) {
            /* Not ours: the rest, from its '&' (or our '?'), may belong to the next
               expression, as in "{?q}{&n}". */
            if (name_start == pos + 1) {
                undefine_from(m, p, 0);
                return match_parts(m, part + 1, pos);
            }
            return match_parts(m, part + 1, name_start - 1);
        }
        size_t vstart = i;
        if (i < m->len && m->uri[i] == '=') {
            i++;
            vstart = i;
            i = value_end(m, i, OP_QUERY, true, 0);
            if (var->max_len != 0 && value_end(m, vstart, OP_QUERY, true, var->max_len) != i) {
                return false; /* longer than the template's prefix allows */
            }
        }
        slot->defined = true;
        slot->value = (kamak_str){m->uri + vstart, i - vstart};
        if (i < m->len && m->uri[i] == '&') {
            i++;
            continue;
        }
        return match_parts(m, part + 1, i);
    }
}

/*
 * The position after literal @p lit at @p pos, or SIZE_MAX if it is not there. Expansion
 * percent-encodes the non-ASCII characters of a literal (RFC 6570 section 3.1), so a byte above
 * 0x7F equals its "%XX", on either side. Everything else compares as written.
 */
static size_t match_literal(const match_ctx *m, kamak_str lit, size_t pos)
{
    size_t i = 0;
    while (i < lit.len) {
        if (pos >= m->len) {
            return SIZE_MAX;
        }
        unsigned char want = (unsigned char)lit.ptr[i];
        size_t want_len = 1;
        if (want == '%' && triplet(lit.ptr + i) >= 0x80) { /* compiling checked the digits */
            want = triplet(lit.ptr + i);
            want_len = 3;
        }
        unsigned char have = (unsigned char)m->uri[pos];
        size_t have_len = 1;
        if (want >= 0x80 && have == '%' && unit_len(m, pos, OP_SIMPLE, true) == 3) {
            have = triplet(m->uri + pos);
            have_len = 3;
        }
        if (want != have) {
            return SIZE_MAX;
        }
        i += want_len;
        pos += have_len;
    }
    return pos;
}

static bool match_parts(match_ctx *m, size_t part, size_t pos)
{
    if (m->budget == 0) {
        return false;
    }
    m->budget--;
    if (part == m->t->part_count) {
        return pos == m->len;
    }
    const tmpl_part *p = &m->t->parts[part];
    if (!p->is_expr) {
        size_t end = match_literal(m, p->literal, pos);
        return end != SIZE_MAX && match_parts(m, part + 1, end);
    }
    if (p->op == OP_QUERY || p->op == OP_QUERY_CONT) {
        return match_query(m, part, pos);
    }
    char prefix = op_prefix(p->op);
    if (prefix != 0) {
        if (pos < m->len && m->uri[pos] == prefix && match_item(m, part, 0, pos + 1)) {
            return true;
        }
    } else if (match_item(m, part, 0, pos)) {
        return true;
    }
    /* Every variable of the expression undefined: it expands to nothing. */
    undefine_from(m, p, 0);
    return match_parts(m, part + 1, pos);
}

bool kamak__uritemplate_match(const kamak__uritemplate *t, kamak_str uri, kamak__uri_var *vars)
{
    if (t == NULL || vars == NULL || (uri.ptr == NULL && uri.len != 0)) {
        return false;
    }
    for (size_t i = 0; i < t->var_count; i++) {
        vars[i].name = t->vars[i].name;
        vars[i].value = (kamak_str){NULL, 0};
        vars[i].defined = false;
    }
    match_ctx m = {
        t, uri.ptr != NULL ? uri.ptr : "", uri.len, vars, MATCH_BUDGET, MATCH_WORK(uri.len)};
    bool ok = match_parts(&m, 0, 0);
    if (!ok) {
        for (size_t i = 0; i < t->var_count; i++) {
            vars[i].defined = false;
            vars[i].value = (kamak_str){NULL, 0};
        }
    }
    return ok;
}

kamak_status kamak__pct_decode(kamak_str in, char *out, size_t *out_len)
{
    if ((in.ptr == NULL && in.len != 0) || (out == NULL && in.len != 0) || out_len == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    size_t o = 0;
    for (size_t i = 0; i < in.len; i++) {
        unsigned char c = (unsigned char)in.ptr[i];
        if (c == '%') {
            if (i + 2 >= in.len || !is_hex((unsigned char)in.ptr[i + 1]) ||
                !is_hex((unsigned char)in.ptr[i + 2])) {
                return KAMAK_ERR_PARSE;
            }
            out[o++] = (char)triplet(in.ptr + i);
            i += 2;
        } else {
            out[o++] = (char)c;
        }
    }
    *out_len = o;
    return KAMAK_OK;
}
