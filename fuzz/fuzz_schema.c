/* SPDX-License-Identifier: Apache-2.0 */
/*
 * JSON Schema validator (kamak_schema), against the test-only validator
 * (tests/support/schema_check.c), which shares no code with it.
 *
 * Input: one byte choosing the options, a schema document, a NUL byte, then the value.
 * Invariants:
 * - compiling returns a documented status; a compiled schema validates the value with a
 *   documented status, the same with and without a report function (unless a limit cut either
 *   run short), and reports at least one violation exactly when the value is invalid; every
 *   report is NUL-terminated UTF-8, and its pointer is empty or starts with '/';
 * - when schema_check loads the document and it has a definition "T", kamak_schema compiled from
 *   {"$defs": <the document's $defs>, "$ref": "#/$defs/T"} gives the same verdict for the value,
 *   unless a depth or step limit stopped either validator, a number is too large for a double to
 *   hold exactly (schema_check compares numbers as doubles), or the schema holds a "%".
 */
#include <stdlib.h>
#include <string.h>

#include "kamak/json.h"
#include "kamak/schema.h"
#include "schema_check.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

typedef struct counter {
    int reports;
} counter;

static void on_report(void *user, kamak_str where, kamak_str message)
{
    counter *c = user;
    CHECK(where.ptr != NULL && message.ptr != NULL);
    CHECK(where.ptr[where.len] == '\0' && message.ptr[message.len] == '\0');
    CHECK(where.len == 0 || where.ptr[0] == '/');
    CHECK(message.len > 0 && kamak_utf8_valid(message) && kamak_utf8_valid(where));
    c->reports++;
}

typedef struct their_reports {
    bool too_deep;
} their_reports;

static void on_their_report(void *ctx, const char *where, const char *message)
{
    (void)where;
    their_reports *r = ctx;
    if (strstr(message, "applied too deeply") != NULL) {
        r->too_deep = true;
    }
}

/* A number schema_check, which compares doubles, may see differently: an integer of 2^53 or
 * more in magnitude. */
static bool has_big_number(const kamak_json *v)
{
    kamak_json_iter it;
    const kamak_json *x;
    switch (kamak_json_type_of(v)) {
    case KAMAK_JSON_NUMBER: {
        double d = 0;
        return kamak_json_get_double(v, &d) != KAMAK_OK || d >= 9007199254740992.0 ||
               d <= -9007199254740992.0;
    }
    case KAMAK_JSON_ARRAY:
        (void)kamak_json_arr_iter_init(v, &it);
        while ((x = kamak_json_arr_iter_next(&it)) != NULL) {
            if (has_big_number(x)) {
                return true;
            }
        }
        return false;
    case KAMAK_JSON_OBJECT:
        (void)kamak_json_obj_iter_init(v, &it);
        while ((x = kamak_json_obj_iter_next(&it, NULL)) != NULL) {
            if (has_big_number(x)) {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

/* Validates with and without reports; returns the status of the run with reports. */
static kamak_status validate_both_ways(const kamak_schema *s, const kamak_json *inst)
{
    counter c = {0};
    kamak_status st = kamak_schema_validate(s, inst, on_report, &c);
    kamak_status quiet = kamak_schema_validate(s, inst, NULL, NULL);
    CHECK(st == KAMAK_OK || st == KAMAK_ERR_SCHEMA_VIOLATION || st == KAMAK_ERR_LIMIT_EXCEEDED);
    CHECK(quiet == KAMAK_OK || quiet == KAMAK_ERR_SCHEMA_VIOLATION ||
          quiet == KAMAK_ERR_LIMIT_EXCEEDED);
    if (st != KAMAK_ERR_LIMIT_EXCEEDED && quiet != KAMAK_ERR_LIMIT_EXCEEDED) {
        CHECK(st == quiet);
        CHECK((st == KAMAK_OK) == (c.reports == 0));
    }
    return st;
}

/* {"$defs": <defs>, "$ref": "#/$defs/T"} */
static kamak_schema *compile_t(const kamak_json *defs)
{
    kamak_json_builder *b = NULL;
    if (kamak_json_builder_create(NULL, &b) != KAMAK_OK) {
        return NULL;
    }
    kamak_json_mut *root = kamak_json_mut_object(b);
    char *text = NULL;
    size_t len = 0;
    kamak_status st =
        kamak_json_mut_obj_put(b, root, KAMAK_STR("$defs"), kamak_json_mut_copy(b, defs));
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, root, KAMAK_STR("$ref"),
                                    kamak_json_mut_string(b, KAMAK_STR("#/$defs/T")));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(b, root, NULL, &text, &len);
    }
    kamak_json_builder_free(b);
    kamak_json_doc *doc = NULL;
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_depth = 1024;
    if (st == KAMAK_OK) {
        st = kamak_json_parse(text, len, &lim, NULL, &doc, NULL);
    }
    kamak_free(NULL, text);
    kamak_schema *s = NULL;
    if (st == KAMAK_OK) {
        kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
        o.assert_formats = true;
        o.max_steps = 100000;
        kamak_json_error err = KAMAK_JSON_ERROR_INIT;
        st = kamak_schema_compile(kamak_json_doc_root(doc), &o, NULL, &s, &err);
        /* schema_check accepts a few shapes 2020-12 forbids ("type": ["null", "null"]), any
         * $schema, and reads "%" in a $ref literally; nested deeper than 256, the schema cannot
         * be applied anyway. */
        CHECK(st == KAMAK_OK || st == KAMAK_ERR_PARSE || st == KAMAK_ERR_UNSUPPORTED ||
              st == KAMAK_ERR_NOT_FOUND || st == KAMAK_ERR_LIMIT_EXCEEDED);
        CHECK(st != KAMAK_ERR_UNSUPPORTED || strstr(err.message, "unsupported dialect") != NULL);
    }
    kamak_json_doc_free(doc);
    return s;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1) {
        return 0;
    }
    uint8_t sel = data[0];
    const char *text = (const char *)data + 1;
    size_t len = size - 1;
    const char *nul = memchr(text, '\0', len);
    if (nul == NULL) {
        return 0;
    }
    size_t schema_len = (size_t)(nul - text);
    const char *inst_text = nul + 1;
    size_t inst_len = len - schema_len - 1;

    kamak_json_doc *sdoc = NULL;
    kamak_json_doc *idoc = NULL;
    if (kamak_json_parse(text, schema_len, NULL, NULL, &sdoc, NULL) != KAMAK_OK ||
        kamak_json_parse(inst_text, inst_len, NULL, NULL, &idoc, NULL) != KAMAK_OK) {
        kamak_json_doc_free(sdoc);
        return 0;
    }
    const kamak_json *inst = kamak_json_doc_root(idoc);

    /* The document as a schema, with the options the first byte picks. */
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.unknown_keywords = (sel & 1) ? KAMAK_SCHEMA_UNKNOWN_IGNORE : KAMAK_SCHEMA_UNKNOWN_REJECT;
    o.assert_formats = (sel & 2) != 0;
    o.max_steps = (sel & 4) ? 50 : 100000;
    o.max_depth = (sel & 8) ? 6 : 0;
    kamak_schema *s = NULL;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_status st = kamak_schema_compile(kamak_json_doc_root(sdoc), &o, NULL, &s, &err);
    CHECK(st == KAMAK_OK || st == KAMAK_ERR_PARSE || st == KAMAK_ERR_UNSUPPORTED ||
          st == KAMAK_ERR_NOT_FOUND || st == KAMAK_ERR_LIMIT_EXCEEDED);
    CHECK(st == KAMAK_OK ? s != NULL
                         : (s == NULL && err.status == st && err.offset == 0 &&
                            memchr(err.message, '\0', sizeof err.message) != NULL));
    if (s != NULL) {
        (void)validate_both_ways(s, inst);
        kamak_schema_free(s);
    }

    /* Against schema_check, on what it supports. */
    char why[256];
    schema_check *sc = schema_check_load(text, schema_len, why, sizeof why);
    const kamak_json *defs = kamak_json_obj_get(kamak_json_doc_root(sdoc), KAMAK_STR("$defs"));
    /* A "%" in a $ref is percent-encoding to kamak_schema, a plain byte to schema_check. */
    bool percent = memchr(text, '%', schema_len) != NULL;
    if (sc != NULL && schema_check_has_def(sc, "T") && defs != NULL && !percent) {
        s = compile_t(defs);
        if (s != NULL) {
            kamak_status ours = validate_both_ways(s, inst);
            if (ours != KAMAK_ERR_LIMIT_EXCEEDED) {
                their_reports r = {false};
                bool theirs = schema_check_text(sc, "T", inst_text, inst_len, on_their_report, &r);
                if (!r.too_deep && !has_big_number(defs) && !has_big_number(inst)) {
                    CHECK((ours == KAMAK_OK) == theirs);
                }
            }
            kamak_schema_free(s);
        }
    }
    schema_check_free(sc);
    kamak_json_doc_free(sdoc);
    kamak_json_doc_free(idoc);
    return 0;
}
