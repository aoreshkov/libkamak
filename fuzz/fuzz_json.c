/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Invariants for any input accepted by kamak_json_parse:
 *   - serialising succeeds and contains no raw newline (stdio framing),
 *   - the output re-parses to an equal value, and serialises identically,
 *   - a builder deep copy serialises identically,
 *   - as a raw value it is written byte for byte, and the result re-parses to the same value.
 * And kamak_json_mut_raw() accepts exactly what kamak_json_parse() accepts.
 */
#include <stdlib.h>
#include <string.h>

#include "kamak/kamak.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_input_bytes = 1 << 20;
    lim.max_depth = 64;
    kamak_json_doc *doc = NULL;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_str input = {(const char *)data, size};
    kamak_status parsed = kamak_json_parse(input.ptr, input.len, &lim, NULL, &doc, &err);
    kamak_json_builder *rb = NULL;
    CHECK(kamak_json_builder_create(NULL, &rb) == KAMAK_OK);
    kamak_json_mut *raw = kamak_json_mut_raw(rb, input, &lim);
    CHECK(kamak_json_builder_status(rb) == parsed && (raw != NULL) == (parsed == KAMAK_OK));
    if (parsed != KAMAK_OK) {
        kamak_json_builder_free(rb);
        CHECK(doc == NULL);
        return 0;
    }
    char *out = NULL;
    size_t out_len = 0;
    CHECK(kamak_json_write(kamak_json_doc_root(doc), NULL, &out, &out_len) == KAMAK_OK);
    CHECK(memchr(out, '\n', out_len) == NULL);

    kamak_json_doc *again = NULL;
    lim.max_input_bytes = out_len; /* compact output is never larger than needed */
    CHECK(kamak_json_parse(out, out_len, &lim, NULL, &again, NULL) == KAMAK_OK);
    CHECK(kamak_json_equal(kamak_json_doc_root(doc), kamak_json_doc_root(again)));

    char *out2 = NULL;
    size_t out2_len = 0;
    CHECK(kamak_json_write(kamak_json_doc_root(again), NULL, &out2, &out2_len) == KAMAK_OK);
    CHECK(out_len == out2_len && memcmp(out, out2, out_len) == 0);

    kamak_json_builder *b = NULL;
    CHECK(kamak_json_builder_create(NULL, &b) == KAMAK_OK);
    kamak_json_mut *copy = kamak_json_mut_copy(b, kamak_json_doc_root(doc));
    char *out3 = NULL;
    size_t out3_len = 0;
    CHECK(kamak_json_mut_write(b, copy, NULL, &out3, &out3_len) == KAMAK_OK);
    CHECK(out_len == out3_len && memcmp(out, out3, out_len) == 0);

    /* [raw, copy] is "[" input "," compact "]", byte for byte, and holds the value twice. */
    kamak_json_mut *pair = kamak_json_mut_array(rb);
    CHECK(kamak_json_mut_arr_push(rb, pair, raw) == KAMAK_OK);
    CHECK(kamak_json_mut_arr_push(rb, pair, kamak_json_mut_copy(rb, kamak_json_doc_root(doc))) ==
          KAMAK_OK);
    char *spliced = NULL;
    size_t spliced_len = 0;
    CHECK(kamak_json_mut_write(rb, pair, NULL, &spliced, &spliced_len) == KAMAK_OK);
    CHECK(spliced_len == size + out_len + 3);
    CHECK(spliced[0] == '[' && memcmp(spliced + 1, data, size) == 0 && spliced[size + 1] == ',');
    CHECK(memcmp(spliced + size + 2, out, out_len) == 0 && spliced[spliced_len - 1] == ']');
    kamak_json_doc *both = NULL;
    lim.max_input_bytes = spliced_len;
    lim.max_depth++;
    CHECK(kamak_json_parse(spliced, spliced_len, &lim, NULL, &both, NULL) == KAMAK_OK);
    const kamak_json *root = kamak_json_doc_root(both);
    CHECK(kamak_json_size(root) == 2);
    CHECK(kamak_json_equal(kamak_json_arr_get(root, 0), kamak_json_doc_root(doc)));
    CHECK(kamak_json_equal(kamak_json_arr_get(root, 1), kamak_json_doc_root(doc)));
    kamak_json_doc_free(both);
    kamak_free(NULL, spliced);
    kamak_json_builder_free(rb);

    kamak_free(NULL, out3);
    kamak_json_builder_free(b);
    kamak_free(NULL, out2);
    kamak_json_doc_free(again);
    kamak_free(NULL, out);
    kamak_json_doc_free(doc);
    return 0;
}
