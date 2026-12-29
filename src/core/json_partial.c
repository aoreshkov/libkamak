/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Incremental JSON accumulator (kamak/json.h): stores the bytes of one value as they arrive and
 * runs a byte-at-a-time syntactic scanner over them, under the rules kamak_json_parse() applies
 * (RFC 8259, well-formed UTF-8, paired surrogate escapes, the kamak_json_limits). Values are not
 * built here: finish and snapshot hand text to kamak_json_parse().
 *
 * For the snapshot, the scanner keeps a "cut": the end of the last point where the text can be
 * closed by appending closing brackets, which is just after an opening bracket or a complete value
 * (never after a member name). No bracket is opened or closed after the cut without moving it, so
 * the open containers at the cut are the open containers now. Inside a string value, the end of
 * the last complete character is a second, later cut, closed with a quote first.
 */
#include <string.h>

#include "buf.h"
#include "internal.h"
#include "kamak/json.h"

/* What the next structural byte may be. */
typedef enum expect {
    X_VALUE,          /* a value: top level, after ':' or after ',' in an array */
    X_VALUE_OR_CLOSE, /* after '[' */
    X_KEY_OR_CLOSE,   /* after '{' */
    X_KEY,            /* after ',' in an object */
    X_COLON,          /* after a member name */
    X_COMMA_OR_CLOSE, /* after a value inside a container */
    X_DONE            /* after the top-level value: only whitespace */
} expect;

/* The token being read, if any. */
typedef enum lexer { L_NONE, L_STRING, L_NUMBER, L_LITERAL } lexer;

/* Number grammar: -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)? */
typedef enum num_state {
    N_MINUS,    /* "-" */
    N_ZERO,     /* "0" (complete) */
    N_INT,      /* "12" (complete) */
    N_DOT,      /* "1." */
    N_FRAC,     /* "1.5" (complete) */
    N_EXP,      /* "1e" */
    N_EXP_SIGN, /* "1e+" */
    N_EXP_DIGIT /* "1e5" (complete) */
} num_state;

/* Inside a string: an escape being read. */
typedef enum esc_state {
    E_NONE,
    E_BACKSLASH, /* after '\' */
    E_HEX        /* in the 4 hex digits of \u */
} esc_state;

typedef struct frame {
    bool is_obj;
    size_t items; /* elements or members so far */
} frame;

struct kamak_json_partial {
    const kamak_allocator *alloc;
    kamak_json_limits lim;
    kamak__buf text;
    kamak_status failed; /* sticky append failure: KAMAK_OK, LIMIT_EXCEEDED or NO_MEMORY */

    /* Error, once INVALID. */
    bool invalid;
    kamak_status err_status;
    size_t err_offset;
    const char *err_message;

    /* Structure. */
    frame *stack;
    size_t depth;
    size_t stack_cap;
    expect want;
    lexer lex;
    bool started; /* a non-whitespace byte has been seen */

    /* Number or literal. */
    num_state num;
    const char *literal; /* "true", "false" or "null" */
    size_t literal_pos;

    /* String. */
    bool is_key;
    esc_state esc;
    unsigned hex_count;
    uint32_t hex_value;
    bool want_low;                  /* the current \u must be a low surrogate */
    bool high_pending;              /* a high surrogate escape ended: '\' 'u' must follow */
    unsigned utf8_need;             /* continuation bytes still expected */
    unsigned utf8_len;              /* length of the current multi-byte sequence */
    unsigned char utf8_lo, utf8_hi; /* range of the next continuation byte */
    size_t str_len;                 /* decoded bytes so far */

    /* Snapshot. */
    bool has_cut;    /* some value can be shown */
    size_t cut;      /* text[0, cut) closes with the open containers */
    size_t str_safe; /* in a string value: text[0, str_safe) closes with '"' and them */
};

/* ------------------------------------------------------------------------- */
/* Scanner                                                                   */
/* ------------------------------------------------------------------------- */

static bool fail(kamak_json_partial *p, kamak_status st, size_t off, const char *msg)
{
    p->invalid = true;
    p->err_status = st;
    p->err_offset = off;
    p->err_message = msg;
    return false;
}

static bool is_ws(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* A value ended just before text offset @p end. */
static void end_value(kamak_json_partial *p, size_t end)
{
    p->lex = L_NONE;
    p->want = p->depth == 0 ? X_DONE : X_COMMA_OR_CLOSE;
    p->cut = end;
    p->has_cut = true;
}

/* Counts one more element or member in the innermost container. */
static bool count_item(kamak_json_partial *p, size_t off)
{
    frame *f = &p->stack[p->depth - 1];
    if (f->items == p->lim.max_container_items) {
        return fail(p, KAMAK_ERR_LIMIT_EXCEEDED, off,
                    f->is_obj ? "object exceeds max_container_items"
                              : "array exceeds max_container_items");
    }
    f->items++;
    return true;
}

/* Grows the stack to hold @p need frames (at most max_depth), before any byte is scanned. */
static kamak_status reserve_stack(kamak_json_partial *p, size_t need)
{
    if (need > p->lim.max_depth) {
        need = p->lim.max_depth;
    }
    if (need <= p->stack_cap) {
        return KAMAK_OK;
    }
    size_t cap = p->stack_cap < 8 ? 8 : p->stack_cap;
    while (cap < need) {
        cap = cap > SIZE_MAX / 2 ? need : cap * 2;
    }
    if (cap > p->lim.max_depth) {
        cap = p->lim.max_depth;
    }
    size_t bytes;
    if (kamak__mul_overflow(cap, sizeof *p->stack, &bytes)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    frame *s = kamak__realloc(p->alloc, p->stack, p->stack_cap * sizeof *p->stack, bytes);
    if (s == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    p->stack = s;
    p->stack_cap = cap;
    return KAMAK_OK;
}

static void open_container(kamak_json_partial *p, bool is_obj, size_t off)
{
    if (p->depth >= p->lim.max_depth) {
        (void)fail(p, KAMAK_ERR_LIMIT_EXCEEDED, off, "nesting exceeds max_depth");
        return;
    }
    /* append() reserved a frame for every opening bracket it holds. */
    p->stack[p->depth].is_obj = is_obj;
    p->stack[p->depth].items = 0;
    p->depth++;
    p->want = is_obj ? X_KEY_OR_CLOSE : X_VALUE_OR_CLOSE;
    p->cut = off + 1;
    p->has_cut = true;
}

static bool close_container(kamak_json_partial *p, unsigned char c, size_t off)
{
    bool is_obj = p->stack[p->depth - 1].is_obj;
    if (c != (is_obj ? '}' : ']')) {
        return fail(p, KAMAK_ERR_PARSE, off,
                    is_obj ? "expected ',' or '}' in object" : "expected ',' or ']' in array");
    }
    p->depth--;
    end_value(p, off + 1);
    return true;
}

static void begin_string(kamak_json_partial *p, bool is_key, size_t off)
{
    p->lex = L_STRING;
    p->is_key = is_key;
    p->esc = E_NONE;
    p->high_pending = false;
    p->utf8_need = 0;
    p->str_len = 0;
    p->str_safe = off + 1;
}

/* Adds @p n decoded bytes to the current string. */
static bool string_grow(kamak_json_partial *p, size_t n, size_t off)
{
    if (n > p->lim.max_string_bytes - p->str_len) {
        return fail(p, KAMAK_ERR_LIMIT_EXCEEDED, off, "string exceeds max_string_bytes");
    }
    p->str_len += n;
    p->str_safe = off + 1;
    return true;
}

static bool string_end(kamak_json_partial *p, size_t off)
{
    if (p->is_key) {
        p->lex = L_NONE;
        p->want = X_COLON;
    } else {
        end_value(p, off + 1);
    }
    return true;
}

static bool string_escape_hex(kamak_json_partial *p, unsigned char c, size_t off)
{
    int v = hex_digit(c);
    if (v < 0) {
        return fail(p, KAMAK_ERR_PARSE, off, "invalid \\u escape in string");
    }
    if (p->want_low) {
        /* DC00 to DFFF: 'D', then C to F. */
        if ((p->hex_count == 0 && v != 0xD) || (p->hex_count == 1 && v < 0xC)) {
            return fail(p, KAMAK_ERR_PARSE, off, "high surrogate without a low surrogate");
        }
    } else if (p->hex_count == 1 && p->hex_value == 0xD && v >= 0xC) {
        return fail(p, KAMAK_ERR_PARSE, off, "low surrogate without a high surrogate");
    }
    p->hex_value = p->hex_value * 16 + (uint32_t)v;
    if (++p->hex_count < 4) {
        return true;
    }
    p->esc = E_NONE;
    if (p->want_low) {
        p->want_low = false;
        p->high_pending = false;
        return string_grow(p, 4, off);
    }
    uint32_t u = p->hex_value;
    if (u >= 0xD800 && u <= 0xDBFF) {
        p->high_pending = true; /* not a safe cut until the pair is complete */
        return true;
    }
    return string_grow(p, u < 0x80 ? 1 : u < 0x800 ? 2 : 3, off);
}

static bool string_byte(kamak_json_partial *p, unsigned char c, size_t off)
{
    if (p->utf8_need > 0) {
        if (c < p->utf8_lo || c > p->utf8_hi) {
            return fail(p, KAMAK_ERR_INVALID_UTF8, off, "invalid UTF-8 in string");
        }
        p->utf8_lo = 0x80;
        p->utf8_hi = 0xBF;
        if (--p->utf8_need > 0) {
            return true;
        }
        return string_grow(p, p->utf8_len, off);
    }
    if (p->esc == E_HEX) {
        return string_escape_hex(p, c, off);
    }
    if (p->esc == E_BACKSLASH) {
        if (c == 'u') {
            p->esc = E_HEX;
            p->hex_count = 0;
            p->hex_value = 0;
            p->want_low = p->high_pending;
            return true;
        }
        if (p->high_pending) {
            return fail(p, KAMAK_ERR_PARSE, off, "high surrogate without a low surrogate");
        }
        p->esc = E_NONE;
        switch (c) {
        case '"':
        case '\\':
        case '/':
        case 'b':
        case 'f':
        case 'n':
        case 'r':
        case 't':
            return string_grow(p, 1, off);
        default:
            return fail(p, KAMAK_ERR_PARSE, off, "invalid escape in string");
        }
    }
    if (p->high_pending && c != '\\') {
        return fail(p, KAMAK_ERR_PARSE, off, "high surrogate without a low surrogate");
    }
    if (c == '\\') {
        p->esc = E_BACKSLASH;
        return true;
    }
    if (c == '"') {
        return string_end(p, off);
    }
    if (c < 0x20) {
        return fail(p, KAMAK_ERR_PARSE, off, "unescaped control character in string");
    }
    if (c < 0x80) {
        return string_grow(p, 1, off);
    }
    /* A UTF-8 lead byte, with the ranges kamak_utf8_valid() accepts. */
    p->utf8_lo = 0x80;
    p->utf8_hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
        p->utf8_need = 1;
    } else if (c >= 0xE0 && c <= 0xEF) {
        p->utf8_need = 2;
        if (c == 0xE0) {
            p->utf8_lo = 0xA0; /* no overlongs */
        } else if (c == 0xED) {
            p->utf8_hi = 0x9F; /* no surrogates */
        }
    } else if (c >= 0xF0 && c <= 0xF4) {
        p->utf8_need = 3;
        if (c == 0xF0) {
            p->utf8_lo = 0x90; /* no overlongs */
        } else if (c == 0xF4) {
            p->utf8_hi = 0x8F; /* up to U+10FFFF */
        }
    } else {
        return fail(p, KAMAK_ERR_INVALID_UTF8, off, "invalid UTF-8 in string");
    }
    p->utf8_len = p->utf8_need + 1;
    return true;
}

static bool num_complete(num_state n)
{
    return n == N_ZERO || n == N_INT || n == N_FRAC || n == N_EXP_DIGIT;
}

/* Returns true if @p c continued the number; false if it is not part of it. */
static bool number_byte(kamak_json_partial *p, unsigned char c)
{
    bool digit = c >= '0' && c <= '9';
    switch (p->num) {
    case N_MINUS:
        if (digit) {
            p->num = c == '0' ? N_ZERO : N_INT;
            return true;
        }
        return false;
    case N_ZERO:
    case N_INT:
        if (digit && p->num == N_INT) {
            return true;
        }
        if (c == '.') {
            p->num = N_DOT;
            return true;
        }
        if (c == 'e' || c == 'E') {
            p->num = N_EXP;
            return true;
        }
        return false;
    case N_DOT:
    case N_FRAC:
        if (digit) {
            p->num = N_FRAC;
            return true;
        }
        if (p->num == N_FRAC && (c == 'e' || c == 'E')) {
            p->num = N_EXP;
            return true;
        }
        return false;
    case N_EXP:
        if (c == '+' || c == '-') {
            p->num = N_EXP_SIGN;
            return true;
        }
        if (digit) {
            p->num = N_EXP_DIGIT;
            return true;
        }
        return false;
    case N_EXP_SIGN:
    case N_EXP_DIGIT:
        if (digit) {
            p->num = N_EXP_DIGIT;
            return true;
        }
        return false;
    }
    return false;
}

/* The first byte of a value. */
static void value_byte(kamak_json_partial *p, unsigned char c, size_t off)
{
    const char *literal = c == 't' ? "true" : c == 'f' ? "false" : c == 'n' ? "null" : NULL;
    bool number = c == '-' || (c >= '0' && c <= '9');
    if (c != '{' && c != '[' && c != '"' && literal == NULL && !number) {
        (void)fail(p, KAMAK_ERR_PARSE, off, "expected a value");
        return;
    }
    if (p->depth > 0 && !p->stack[p->depth - 1].is_obj && !count_item(p, off)) {
        return;
    }
    if (c == '{' || c == '[') {
        open_container(p, c == '{', off);
    } else if (c == '"') {
        begin_string(p, false, off);
    } else if (literal != NULL) {
        p->lex = L_LITERAL;
        p->literal = literal;
        p->literal_pos = 1;
    } else {
        p->lex = L_NUMBER;
        p->num = c == '-' ? N_MINUS : c == '0' ? N_ZERO : N_INT;
    }
}

/* A byte outside any token. */
static void structural_byte(kamak_json_partial *p, unsigned char c, size_t off)
{
    if (is_ws(c)) {
        return;
    }
    p->started = true;
    switch (p->want) {
    case X_VALUE:
        value_byte(p, c, off);
        return;
    case X_VALUE_OR_CLOSE:
        if (c == ']') {
            (void)close_container(p, c, off);
        } else {
            value_byte(p, c, off);
        }
        return;
    case X_KEY_OR_CLOSE:
    case X_KEY:
        if (c == '}' && p->want == X_KEY_OR_CLOSE) {
            (void)close_container(p, c, off);
        } else if (c != '"') {
            (void)fail(p, KAMAK_ERR_PARSE, off, "expected a member name");
        } else if (count_item(p, off)) {
            begin_string(p, true, off);
        }
        return;
    case X_COLON:
        if (c == ':') {
            p->want = X_VALUE;
        } else {
            (void)fail(p, KAMAK_ERR_PARSE, off, "expected ':' after a member name");
        }
        return;
    case X_COMMA_OR_CLOSE:
        if (c == ',') {
            p->want = p->stack[p->depth - 1].is_obj ? X_KEY : X_VALUE;
        } else {
            (void)close_container(p, c, off);
        }
        return;
    case X_DONE:
        break;
    }
    (void)fail(p, KAMAK_ERR_PARSE, off, "unexpected content after the value");
}

/* Scans one byte; on invalid text, p->invalid is set. */
static void scan_byte(kamak_json_partial *p, unsigned char c, size_t off)
{
    switch (p->lex) {
    case L_STRING:
        (void)string_byte(p, c, off);
        return;
    case L_LITERAL:
        if (c != (unsigned char)p->literal[p->literal_pos]) {
            (void)fail(p, KAMAK_ERR_PARSE, off, "invalid literal");
        } else if (p->literal[++p->literal_pos] == '\0') {
            end_value(p, off + 1);
        }
        return;
    case L_NUMBER:
        if (number_byte(p, c)) {
            return;
        }
        if (!num_complete(p->num)) {
            (void)fail(p, KAMAK_ERR_PARSE, off, "invalid number");
            return;
        }
        end_value(p, off);
        break;
    case L_NONE:
        break;
    }
    structural_byte(p, c, off);
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

kamak_status kamak_json_partial_create(const kamak_json_limits *limits,
                                       const kamak_allocator *alloc, kamak_json_partial **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    kamak_json_limits lim;
    kamak_status st = kamak__json_limits_resolve(limits, &lim);
    if (st != KAMAK_OK) {
        return st;
    }
    alloc = kamak__alloc_or_default(alloc);
    kamak_json_partial *p = kamak__calloc(alloc, 1, sizeof *p);
    if (p == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    p->alloc = alloc;
    p->lim = lim;
    /* buf treats max 0 as unlimited; an accumulator with max_input_bytes 0 takes no bytes. */
    kamak__buf_init(&p->text, alloc, lim.max_input_bytes == 0 ? 1 : lim.max_input_bytes);
    p->want = X_VALUE;
    p->lex = L_NONE;
    *out = p;
    return KAMAK_OK;
}

kamak_status kamak_json_partial_append(kamak_json_partial *p, const char *bytes, size_t len)
{
    if (p == NULL || (bytes == NULL && len != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (p->failed != KAMAK_OK) {
        return p->failed;
    }
    if (len == 0) {
        return KAMAK_OK;
    }
    if (len > p->lim.max_input_bytes - p->text.len) {
        p->failed = KAMAK_ERR_LIMIT_EXCEEDED;
        return p->failed;
    }
    /* Allocate first, so that scanning cannot fail half-way through the bytes. */
    kamak_status st = kamak__buf_reserve(&p->text, len);
    if (st == KAMAK_OK && !p->invalid) {
        size_t opens = 0;
        for (size_t i = 0; i < len; i++) {
            opens += bytes[i] == '[' || bytes[i] == '{';
        }
        st = reserve_stack(p, p->depth + opens);
    }
    if (st != KAMAK_OK) {
        p->failed = st == KAMAK_ERR_LIMIT_EXCEEDED ? st : KAMAK_ERR_NO_MEMORY;
        if (p->text.data != NULL) { /* the text stays NUL-terminated, a new buffer too */
            p->text.data[p->text.len] = '\0';
        }
        return p->failed;
    }
    size_t base = p->text.len;
    for (size_t i = 0; i < len && !p->invalid; i++) {
        scan_byte(p, (unsigned char)bytes[i], base + i);
    }
    memcpy(p->text.data + base, bytes, len);
    p->text.len = base + len;
    p->text.data[p->text.len] = '\0';
    return KAMAK_OK;
}

kamak_json_partial_state kamak_json_partial_state_of(const kamak_json_partial *p)
{
    if (p == NULL) {
        return KAMAK_JSON_PARTIAL_EMPTY;
    }
    if (p->invalid) {
        return KAMAK_JSON_PARTIAL_INVALID;
    }
    if (p->want == X_DONE || (p->lex == L_NUMBER && p->depth == 0 && num_complete(p->num))) {
        return KAMAK_JSON_PARTIAL_COMPLETE;
    }
    return p->started ? KAMAK_JSON_PARTIAL_INCOMPLETE : KAMAK_JSON_PARTIAL_EMPTY;
}

void kamak_json_partial_error(const kamak_json_partial *p, kamak_json_error *err)
{
    if (err == NULL || !KAMAK__JSON_ERROR_OK(err)) {
        return;
    }
    err->status = KAMAK_OK;
    err->offset = 0;
    memset(err->message, 0, sizeof err->message);
    if (p == NULL || !p->invalid) {
        return;
    }
    err->status = p->err_status;
    err->offset = p->err_offset;
    size_t n = strlen(p->err_message);
    if (n >= sizeof err->message) {
        n = sizeof err->message - 1;
    }
    memcpy(err->message, p->err_message, n);
}

kamak_str kamak_json_partial_text(const kamak_json_partial *p)
{
    if (p == NULL || p->text.data == NULL) {
        return (kamak_str){"", 0};
    }
    return (kamak_str){p->text.data, p->text.len};
}

kamak_status kamak_json_partial_finish(const kamak_json_partial *p, kamak_json_doc **out,
                                       kamak_json_error *err)
{
    if (p == NULL) {
        if (out != NULL) {
            *out = NULL;
        }
        if (err != NULL && KAMAK__JSON_ERROR_OK(err)) {
            err->status = KAMAK_ERR_INVALID_ARGUMENT;
            err->offset = 0;
            memset(err->message, 0, sizeof err->message);
        }
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_str t = kamak_json_partial_text(p);
    return kamak_json_parse(t.ptr, t.len, &p->lim, p->alloc, out, err);
}

kamak_status kamak_json_partial_snapshot(const kamak_json_partial *p, kamak_json_doc **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (p == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    /* The text is within max_input_bytes; the closing bytes may take it past. */
    kamak_json_limits lim = p->lim;
    lim.max_input_bytes = SIZE_MAX;
    if (kamak_json_partial_state_of(p) == KAMAK_JSON_PARTIAL_COMPLETE) {
        kamak_str t = kamak_json_partial_text(p);
        return kamak_json_parse(t.ptr, t.len, &lim, p->alloc, out, NULL);
    }
    bool in_string = p->lex == L_STRING && !p->is_key;
    if (!in_string && !p->has_cut) {
        return KAMAK_ERR_NOT_FOUND;
    }
    size_t keep = in_string ? p->str_safe : p->cut;
    size_t extra = p->depth + (in_string ? 1 : 0);
    size_t total;
    if (kamak__add_overflow(keep, extra, &total)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    char *s = kamak__malloc(p->alloc, total == 0 ? 1 : total);
    if (s == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (keep > 0) {
        memcpy(s, p->text.data, keep);
    }
    size_t n = keep;
    if (in_string) {
        s[n++] = '"';
    }
    for (size_t i = p->depth; i > 0; i--) {
        s[n++] = p->stack[i - 1].is_obj ? '}' : ']';
    }
    kamak_status st = kamak_json_parse(s, n, &lim, p->alloc, out, NULL);
    kamak__free(p->alloc, s);
    return st;
}

void kamak_json_partial_free(kamak_json_partial *p)
{
    if (p == NULL) {
        return;
    }
    const kamak_allocator *alloc = p->alloc;
    kamak__buf_dispose(&p->text);
    kamak__free(alloc, p->stack);
    kamak__free(alloc, p);
}
