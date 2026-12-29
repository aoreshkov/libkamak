/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Incremental JSON accumulator (kamak_json_partial), against kamak_json_parse().
 *
 * Input: one byte choosing the limits, one byte seeding the chunk sizes, then the text.
 * Invariants:
 * - feeding the text in chunks of any size gives the state, error and text of a one-shot feed,
 *   and INVALID, once reached, stays;
 * - if kamak_json_parse() accepts the text, the state is COMPLETE, and every earlier chunk
 *   boundary was EMPTY, INCOMPLETE or COMPLETE, never INVALID;
 * - in any state but COMPLETE, kamak_json_parse() rejects the text; in COMPLETE it may reject it
 *   only for what the scanner does not check (a duplicate member name, a number too large for a
 *   double); kamak_json_partial_finish() returns what kamak_json_parse() returns;
 * - at an INVALID offset o, text[0, o) is not INVALID and text[0, o] is INVALID at o;
 * - a snapshot is a document, or NOT_FOUND, or fails only for what the scanner does not check;
 * - the text is the input, also after INVALID, and bytes past max_input_bytes are refused.
 */
#include <stdlib.h>
#include <string.h>

#include "kamak/json.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum { MAX_SNAPSHOTS = 32 };

static kamak_json_limits limits_for(uint8_t sel)
{
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_input_bytes = 1 << 20; /* read below, where 0 would not do */
    lim.allow_duplicate_keys = (sel & 4) == 0;
    switch (sel & 3) {
    case 1:
        lim.max_depth = 3;
        lim.max_string_bytes = 8;
        lim.max_container_items = 4;
        break;
    case 2:
        lim.max_input_bytes = 24;
        break;
    case 3:
        lim.max_depth = 1;
        break;
    default:
        break;
    }
    return lim;
}

/* A failure the scanner cannot see: a duplicate name, or a number out of double range. */
static bool parser_only(kamak_status st, const kamak_json_error *err, const kamak_json_limits *lim)
{
    if (st == KAMAK_ERR_DUPLICATE_KEY) {
        return !lim->allow_duplicate_keys;
    }
    return st == KAMAK_ERR_PARSE && err != NULL && strstr(err->message, "infinity") != NULL;
}

static kamak_json_partial *fed(const kamak_json_limits *lim, const char *s, size_t n)
{
    kamak_json_partial *p = NULL;
    CHECK(kamak_json_partial_create(lim, NULL, &p) == KAMAK_OK);
    CHECK(kamak_json_partial_append(p, s, n) == KAMAK_OK);
    return p;
}

/* Whether the text may hold a number too large for a double: an exponent, or 309 digits. */
static bool may_overflow(const char *s, size_t n)
{
    size_t run = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == 'e' || s[i] == 'E') {
            return true;
        }
        run = s[i] >= '0' && s[i] <= '9' ? run + 1 : 0;
        if (run >= 309) {
            return true;
        }
    }
    return false;
}

static void check_snapshot(const kamak_json_partial *p, const kamak_json_limits *lim)
{
    kamak_json_doc *doc = NULL;
    kamak_status st = kamak_json_partial_snapshot(p, &doc);
    if (st == KAMAK_OK) {
        CHECK(doc != NULL && kamak_json_doc_root(doc) != NULL);
        kamak_json_doc_free(doc);
        return;
    }
    CHECK(doc == NULL);
    if (st == KAMAK_ERR_NOT_FOUND) {
        CHECK(kamak_json_partial_state_of(p) != KAMAK_JSON_PARTIAL_COMPLETE);
        return;
    }
    /* Only what the scanner does not check. The snapshot returns no message: for a number out
     * of range, check that the text can hold one. */
    kamak_str t = kamak_json_partial_text(p);
    if (st == KAMAK_ERR_DUPLICATE_KEY) {
        CHECK(!lim->allow_duplicate_keys);
    } else {
        CHECK(st == KAMAK_ERR_PARSE && may_overflow(t.ptr, t.len));
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2) {
        return 0;
    }
    const kamak_json_limits lim = limits_for(data[0]);
    uint32_t seed = data[1];
    const char *text = (const char *)data + 2;
    size_t len = size - 2;
    size_t n = len < lim.max_input_bytes ? len : lim.max_input_bytes;

    kamak_json_doc *doc = NULL;
    kamak_json_error perr = KAMAK_JSON_ERROR_INIT;
    kamak_status pst = kamak_json_parse(text, n, &lim, NULL, &doc, &perr);
    kamak_json_doc_free(doc);

    /* One piece. */
    kamak_json_partial *whole = fed(&lim, text, n);
    kamak_json_partial_state state = kamak_json_partial_state_of(whole);
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_json_partial_error(whole, &err);
    CHECK((state == KAMAK_JSON_PARTIAL_INVALID) == (err.status != KAMAK_OK));
    if (len > n) {
        CHECK(kamak_json_partial_append(whole, text + n, len - n) == KAMAK_ERR_LIMIT_EXCEEDED);
        CHECK(kamak_json_partial_append(whole, "", 0) == KAMAK_ERR_LIMIT_EXCEEDED);
    }
    kamak_str t = kamak_json_partial_text(whole);
    CHECK(t.len == n && memcmp(t.ptr, text, n) == 0 && t.ptr[n] == '\0');

    /* Against the parser. */
    if (pst == KAMAK_OK) {
        CHECK(state == KAMAK_JSON_PARTIAL_COMPLETE);
    } else if (state == KAMAK_JSON_PARTIAL_COMPLETE) {
        CHECK(parser_only(pst, &perr, &lim));
    }
    kamak_json_error ferr = KAMAK_JSON_ERROR_INIT;
    kamak_status fst = kamak_json_partial_finish(whole, &doc, &ferr);
    kamak_json_doc_free(doc);
    CHECK(fst == pst);
    check_snapshot(whole, &lim);

    /* The error offset is the first byte that cannot continue the value. */
    if (state == KAMAK_JSON_PARTIAL_INVALID) {
        CHECK(err.offset < n);
        CHECK(err.status == KAMAK_ERR_PARSE || err.status == KAMAK_ERR_INVALID_UTF8 ||
              err.status == KAMAK_ERR_LIMIT_EXCEEDED);
        kamak_json_partial *before = fed(&lim, text, err.offset);
        CHECK(kamak_json_partial_state_of(before) != KAMAK_JSON_PARTIAL_INVALID);
        kamak_json_partial_free(before);
        kamak_json_partial *at = fed(&lim, text, err.offset + 1);
        kamak_json_error e2 = KAMAK_JSON_ERROR_INIT;
        kamak_json_partial_error(at, &e2);
        CHECK(e2.status == err.status && e2.offset == err.offset);
        kamak_json_partial_free(at);
    }

    /* In chunks. */
    kamak_json_partial *chunked = NULL;
    CHECK(kamak_json_partial_create(&lim, NULL, &chunked) == KAMAK_OK);
    bool was_invalid = false;
    int snapshots = 0;
    for (size_t i = 0; i < n;) {
        seed = seed * 1103515245u + 12345u;
        size_t chunk = 1 + (seed >> 16) % 16;
        if (chunk > n - i) {
            chunk = n - i;
        }
        CHECK(kamak_json_partial_append(chunked, text + i, chunk) == KAMAK_OK);
        i += chunk;
        kamak_json_partial_state s = kamak_json_partial_state_of(chunked);
        if (pst == KAMAK_OK) {
            CHECK(s != KAMAK_JSON_PARTIAL_INVALID);
        }
        if (was_invalid) {
            CHECK(s == KAMAK_JSON_PARTIAL_INVALID);
        }
        was_invalid = s == KAMAK_JSON_PARTIAL_INVALID;
        if (snapshots < MAX_SNAPSHOTS && ((seed >> 8) & 3) == 0) {
            snapshots++;
            check_snapshot(chunked, &lim);
        }
    }
    CHECK(kamak_json_partial_state_of(chunked) == state);
    kamak_json_error cerr = KAMAK_JSON_ERROR_INIT;
    kamak_json_partial_error(chunked, &cerr);
    CHECK(cerr.status == err.status && cerr.offset == err.offset);
    kamak_str ct = kamak_json_partial_text(chunked);
    CHECK(ct.len == n && memcmp(ct.ptr, text, n) == 0);

    kamak_json_partial_free(chunked);
    kamak_json_partial_free(whole);
    return 0;
}
