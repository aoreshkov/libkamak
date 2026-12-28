/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file json.h
 * @brief JSON reading and building.
 *
 * libkamak exposes JSON through opaque handles so that the backend (currently
 * yyjson) can change without breaking the API.
 *
 * - Reading: kamak_json_parse() produces an immutable ::kamak_json_doc. Every
 *   ::kamak_json pointer obtained from it is borrowed and stays valid until
 *   kamak_json_doc_free().
 * - Building: an ::kamak_json_builder owns every ::kamak_json_mut created from it.
 *   Constructors return NULL on failure and record the first error in the
 *   builder ("sticky" error), so a whole tree can be built and checked once with
 *   kamak_json_builder_status().
 *
 * The parser is strict RFC 8259 plus I-JSON (RFC 7493) rules: well-formed
 * UTF-8, no unpaired surrogate escapes, no NaN/Infinity, no comments or
 * trailing commas, and (by default) no duplicate object member names. Input is
 * bounded by ::kamak_json_limits.
 *
 * Output is deterministic: for a given value, kamak_json_write() and
 * kamak_json_mut_write() produce the same bytes in every release, whatever the
 * backend:
 * - no whitespace (except inside a raw value, see kamak_json_mut_raw());
 * - object members in document order (parsed values) or insertion order (built
 *   values; replacing a member keeps its position);
 * - integers that fit int64 or uint64 in plain decimal; every other number in
 *   the shortest form that reads back as the same double, always with a
 *   fraction or an exponent (`1.0`, `100.0`, `1e30`, `1.5e-7`);
 * - in strings, `"` and `\` escaped, the control characters U+0000 to U+001F
 *   escaped as `\b`, `\t`, `\n`, `\f`, `\r` or `\u00XX` (uppercase hex), and
 *   every other character, `/`, U+007F and non-ASCII included, written as itself.
 */
#ifndef KAMAK_JSON_H
#define KAMAK_JSON_H

#include "kamak/core.h"

KAMAK_BEGIN_DECLS

/** JSON value kinds. Integers and reals are both ::KAMAK_JSON_NUMBER. */
typedef enum kamak_json_type {
    KAMAK_JSON_INVALID = 0, /**< Returned for a NULL value pointer. */
    KAMAK_JSON_NULL = 1,
    KAMAK_JSON_BOOL = 2,
    KAMAK_JSON_NUMBER = 3,
    KAMAK_JSON_STRING = 4,
    KAMAK_JSON_ARRAY = 5,
    KAMAK_JSON_OBJECT = 6
} kamak_json_type;

/** Resource limits applied by kamak_json_parse(). */
typedef struct kamak_json_limits {
    uint32_t struct_size;       /**< sizeof(kamak_json_limits); set by #KAMAK_JSON_LIMITS_INIT. */
    uint32_t max_depth;         /**< Maximum nesting of arrays/objects. Default 64. */
    size_t max_input_bytes;     /**< Maximum document size. Default 4 MiB. */
    size_t max_string_bytes;    /**< Maximum decoded length of one string or key. Default 1 MiB. */
    size_t max_container_items; /**< Maximum elements of one array or members of one object. Default
                                   100000. */
    bool allow_duplicate_keys; /**< Accept repeated member names (first one wins). Default false. */
} kamak_json_limits;

/** Default limits, suitable for MCP messages received from untrusted peers. */
#define KAMAK_JSON_LIMITS_INIT                                                                     \
    {(uint32_t)sizeof(kamak_json_limits),                                                          \
     64u,                                                                                          \
     (size_t)4 * 1024 * 1024,                                                                      \
     (size_t)1024 * 1024,                                                                          \
     (size_t)100000,                                                                               \
     false}

/** Details of a parse failure. */
typedef struct kamak_json_error {
    kamak_status status; /**< Same value kamak_json_parse() returned. */
    /**
     * Byte offset in the input where the problem was detected. For a string or container over a
     * limit, where it starts; for a repeated member name, where its object starts. 0 for errors
     * that have no place in the input, such as #KAMAK_ERR_NO_MEMORY.
     */
    size_t offset;
    char message[96]; /**< NUL-terminated English description. */
} kamak_json_error;

/* ------------------------------------------------------------------------- */
/* Reading                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct kamak_json_doc kamak_json_doc; /**< A parsed, immutable document. */
typedef struct kamak_json kamak_json;         /**< A value inside an ::kamak_json_doc. */

/**
 * Parses @p len bytes at @p data. The input is not modified and need not be
 * NUL-terminated.
 *
 * @param data   The JSON text.
 * @param len    Its length in bytes.
 * @param limits NULL selects #KAMAK_JSON_LIMITS_INIT.
 * @param alloc  Allocator for the document; must outlive it. NULL for the default.
 * @param out    Receives the document on success; set to NULL on failure.
 * @param err    Optional; filled on failure.
 * @return KAMAK_OK, KAMAK_ERR_PARSE, KAMAK_ERR_INVALID_UTF8, KAMAK_ERR_LIMIT_EXCEEDED,
 *         KAMAK_ERR_DUPLICATE_KEY, KAMAK_ERR_NO_MEMORY, KAMAK_ERR_INVALID_ARGUMENT, or
 *         KAMAK_ERR_UNSUPPORTED if @p limits comes from a newer libkamak.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_parse(const char *data, size_t len,
                                                        const kamak_json_limits *limits,
                                                        const kamak_allocator *alloc,
                                                        kamak_json_doc **out,
                                                        kamak_json_error *err);

/** Frees @p doc and invalidates every value borrowed from it. */
KAMAK_API void kamak_json_doc_free(kamak_json_doc *doc);

/** The root value of @p doc. */
KAMAK_API const kamak_json *kamak_json_doc_root(const kamak_json_doc *doc);

/** The kind of @p v; ::KAMAK_JSON_INVALID if @p v is NULL. */
KAMAK_API kamak_json_type kamak_json_type_of(const kamak_json *v);

/** True if @p v is a number with no fractional part or exponent that fits int64 or uint64. */
KAMAK_API bool kamak_json_is_integer(const kamak_json *v);

/** The value of a boolean. Fails with KAMAK_ERR_TYPE_MISMATCH for any other kind. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_get_bool(const kamak_json *v, bool *out);

/** Fails with KAMAK_ERR_TYPE_MISMATCH for non-integers and KAMAK_ERR_OUT_OF_RANGE beyond int64. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_get_int64(const kamak_json *v, int64_t *out);

/** Any number, converted to double. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_get_double(const kamak_json *v, double *out);

/** The string's bytes. The slice is NUL-terminated and borrowed from the document. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_get_string(const kamak_json *v, kamak_str *out);

/** Number of array elements or object members; 0 for any other kind. */
KAMAK_API size_t kamak_json_size(const kamak_json *v);

/** Member @p key of object @p obj, or NULL if absent or @p obj is not an object. */
KAMAK_API const kamak_json *kamak_json_obj_get(const kamak_json *obj, kamak_str key);

/** Element @p index of array @p arr, or NULL. May be O(n); prefer iterators for loops. */
KAMAK_API const kamak_json *kamak_json_arr_get(const kamak_json *arr, size_t index);

/** Iterator state for arrays and objects. Treat as opaque. */
typedef struct kamak_json_iter {
    uintptr_t opaque_[4]; /**< Private. */
} kamak_json_iter;

/** Starts iterating array @p arr. Returns false if @p arr is not an array. */
KAMAK_API bool kamak_json_arr_iter_init(const kamak_json *arr, kamak_json_iter *it);

/** Next element, or NULL at the end. */
KAMAK_API const kamak_json *kamak_json_arr_iter_next(kamak_json_iter *it);

/** Starts iterating object @p obj in document order. Returns false if not an object. */
KAMAK_API bool kamak_json_obj_iter_init(const kamak_json *obj, kamak_json_iter *it);

/** Next member's value (and its name in @p key if non-NULL), or NULL at the end. */
KAMAK_API const kamak_json *kamak_json_obj_iter_next(kamak_json_iter *it, kamak_str *key);

/**
 * Deep structural equality. Object member order is ignored. Unspecified for an
 * object with duplicate names (see kamak_json_limits::allow_duplicate_keys).
 */
KAMAK_API bool kamak_json_equal(const kamak_json *a, const kamak_json *b);

/**
 * Serialises @p v compactly (no whitespace, no raw newlines) into a new
 * NUL-terminated buffer allocated with @p alloc. Free it with kamak_free().
 * On failure `*out` is NULL.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_write(const kamak_json *v,
                                                        const kamak_allocator *alloc, char **out,
                                                        size_t *out_len);

/* ------------------------------------------------------------------------- */
/* Building                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct kamak_json_builder kamak_json_builder; /**< Owns a tree of mutable values. */
typedef struct kamak_json_mut kamak_json_mut;         /**< A value owned by a builder. */

/** Creates a builder. @p alloc must outlive it. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_builder_create(const kamak_allocator *alloc,
                                                                 kamak_json_builder **out);

/** Frees @p b and every value created from it. */
KAMAK_API void kamak_json_builder_free(kamak_json_builder *b);

/** The first error any operation on @p b reported, or KAMAK_OK. */
KAMAK_API kamak_status kamak_json_builder_status(const kamak_json_builder *b);

/**
 * @name Value constructors
 * Each returns a new value owned by @p b, or NULL once @p b has failed (see
 * kamak_json_builder_status()).
 * @{
 */
/** A `null`. */
KAMAK_API kamak_json_mut *kamak_json_mut_null(kamak_json_builder *b);
/** A `true` or `false`. */
KAMAK_API kamak_json_mut *kamak_json_mut_bool(kamak_json_builder *b, bool value);
/** An integer. */
KAMAK_API kamak_json_mut *kamak_json_mut_int64(kamak_json_builder *b, int64_t value);
/** Fails (NULL, KAMAK_ERR_INVALID_ARGUMENT) for NaN and infinities, which JSON cannot represent. */
KAMAK_API kamak_json_mut *kamak_json_mut_double(kamak_json_builder *b, double value);
/** Copies @p value. Fails with KAMAK_ERR_INVALID_UTF8 for malformed text. */
KAMAK_API kamak_json_mut *kamak_json_mut_string(kamak_json_builder *b, kamak_str value);
/** An empty array. */
KAMAK_API kamak_json_mut *kamak_json_mut_array(kamak_json_builder *b);
/** An empty object. */
KAMAK_API kamak_json_mut *kamak_json_mut_object(kamak_json_builder *b);
/** @} */

/** Deep-copies an immutable value into the builder. */
KAMAK_API kamak_json_mut *kamak_json_mut_copy(kamak_json_builder *b, const kamak_json *v);

/** Parses @p text with default limits and copies the result into the builder. */
KAMAK_API kamak_json_mut *kamak_json_mut_parse(kamak_json_builder *b, kamak_str text);

/**
 * Like kamak_json_mut_parse(), with explicit limits.
 *
 * @param b      The builder that owns the result.
 * @param text   The JSON text.
 * @param limits NULL selects #KAMAK_JSON_LIMITS_INIT.
 * @return The value, or NULL with the error recorded in @p b: KAMAK_ERR_PARSE,
 *         KAMAK_ERR_INVALID_UTF8, KAMAK_ERR_LIMIT_EXCEEDED, KAMAK_ERR_DUPLICATE_KEY,
 *         KAMAK_ERR_NO_MEMORY, KAMAK_ERR_INVALID_ARGUMENT, or KAMAK_ERR_UNSUPPORTED if
 *         @p limits comes from a newer libkamak.
 */
KAMAK_API kamak_json_mut *kamak_json_mut_parse_ex(kamak_json_builder *b, kamak_str text,
                                                  const kamak_json_limits *limits);

/**
 * A value that serialises as exactly @p text, whitespace and escapes included. Use it to
 * splice JSON received from elsewhere into a built document without re-encoding it, when the
 * bytes must not change.
 *
 * @p text is copied. It must be one complete JSON value, optionally surrounded by whitespace,
 * and it is checked like kamak_json_parse() under @p limits.
 *
 * A raw value is sealed:
 * - kamak_json_mut_type_of() reports the kind of value @p text holds;
 * - kamak_json_mut_obj_get() on it returns NULL, and kamak_json_mut_obj_put() or
 *   kamak_json_mut_arr_push() into it fails with KAMAK_ERR_INVALID_ARGUMENT, so it cannot
 *   be used where libkamak adds members (for example as a result's `_meta`);
 * - kamak_json_mut_get_string() fails with KAMAK_ERR_TYPE_MISMATCH even when @p text is a
 *   string, because the text still holds its quotes and escapes.
 *
 * Inside @p text, whitespace may include CR and LF, so kamak_json_mut_write() output that
 * holds a raw value may hold raw newlines. The MCP transports that frame messages by line
 * (stdio, and the HTTP server's SSE events) write each such CR or LF as a space; JSON strings
 * cannot contain them, so only whitespace changes.
 *
 * @param b      The builder that owns the result.
 * @param text   One JSON value.
 * @param limits NULL selects #KAMAK_JSON_LIMITS_INIT.
 * @return The value, or NULL with the error recorded in @p b: KAMAK_ERR_PARSE,
 *         KAMAK_ERR_INVALID_UTF8, KAMAK_ERR_LIMIT_EXCEEDED, KAMAK_ERR_DUPLICATE_KEY,
 *         KAMAK_ERR_NO_MEMORY, KAMAK_ERR_INVALID_ARGUMENT, or KAMAK_ERR_UNSUPPORTED if
 *         @p limits comes from a newer libkamak.
 */
KAMAK_API kamak_json_mut *kamak_json_mut_raw(kamak_json_builder *b, kamak_str text,
                                             const kamak_json_limits *limits);

/**
 * Sets member @p key of @p obj to @p value, replacing any existing member with
 * that name. @p key is copied. A NULL @p value propagates the builder's error.
 *
 * @p value must come from @p b and can be placed in a container once: one that is or was in a
 * container (such as a value kamak_json_mut_obj_get() returned) fails with
 * KAMAK_ERR_INVALID_ARGUMENT, except to set the member it already is, which changes nothing.
 * Do not place a container inside itself, at any depth.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_mut_obj_put(kamak_json_builder *b,
                                                              kamak_json_mut *obj, kamak_str key,
                                                              kamak_json_mut *value);

/**
 * Appends @p value to @p arr. A NULL @p value propagates the builder's error. The same rules as
 * for kamak_json_mut_obj_put() apply to @p value.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_mut_arr_push(kamak_json_builder *b,
                                                               kamak_json_mut *arr,
                                                               kamak_json_mut *value);

/** Type of a builder value; #KAMAK_JSON_INVALID for NULL. */
KAMAK_API kamak_json_type kamak_json_mut_type_of(const kamak_json_mut *v);

/** Member @p key of object @p obj, or NULL if absent or @p obj is not an object. */
KAMAK_API kamak_json_mut *kamak_json_mut_obj_get(kamak_json_mut *obj, kamak_str key);

/**
 * Borrows the bytes of a builder string value (valid while the builder lives). Fails with
 * KAMAK_ERR_TYPE_MISMATCH for a raw value (see kamak_json_mut_raw()).
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_mut_get_string(const kamak_json_mut *v,
                                                                 kamak_str *out);

/**
 * Serialises @p v like kamak_json_write(), except that each raw value is written as its exact
 * text, so the output holds whitespace and raw newlines only where a raw value does. Fails if
 * the builder holds an error.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_mut_write(const kamak_json_builder *b,
                                                            const kamak_json_mut *v,
                                                            const kamak_allocator *alloc,
                                                            char **out, size_t *out_len);

/* ------------------------------------------------------------------------- */
/* Incremental reading                                                       */
/* ------------------------------------------------------------------------- */

/**
 * Collects one JSON value that arrives in pieces, for example tool-call arguments streamed as
 * fragments, and says after each piece whether the text so far is the start of a valid value,
 * a complete value, or can no longer become one.
 *
 * The accumulator checks syntax, UTF-8 and the limits as the bytes arrive, under the same rules
 * as kamak_json_parse(), except for two checks that need the whole value:
 * - duplicate member names (see ::kamak_json_limits.allow_duplicate_keys);
 * - numbers too large for a double, such as `1e400`.
 *
 * So kamak_json_partial_finish() can still fail on a #KAMAK_JSON_PARTIAL_COMPLETE text. It parses
 * the text with kamak_json_parse(), so the two never disagree about what valid JSON is.
 *
 * An accumulator is not thread-safe. Use one per value.
 */
typedef struct kamak_json_partial kamak_json_partial;

/** What the bytes appended so far are. */
typedef enum kamak_json_partial_state {
    KAMAK_JSON_PARTIAL_EMPTY = 0,      /**< Nothing, or only whitespace. */
    KAMAK_JSON_PARTIAL_INCOMPLETE = 1, /**< The start of a JSON value, not yet a whole one. */
    /**
     * One complete value, then only whitespace. A number at the top level counts as complete as
     * soon as it is one (`1`), even though more digits may follow (`12`).
     */
    KAMAK_JSON_PARTIAL_COMPLETE = 2,
    /**
     * Not the start of any JSON value, or over a limit: see kamak_json_partial_error(). This state
     * is final.
     */
    KAMAK_JSON_PARTIAL_INVALID = 3
} kamak_json_partial_state;

/**
 * Creates an empty accumulator.
 *
 * @param limits NULL selects #KAMAK_JSON_LIMITS_INIT. Copied.
 * @param alloc  Allocator for the accumulator and the documents it returns; must outlive them.
 *               NULL for the default.
 * @param out    Receives the accumulator; set to NULL on failure.
 * @return KAMAK_OK, KAMAK_ERR_INVALID_ARGUMENT, KAMAK_ERR_UNSUPPORTED (@p limits from a newer
 *         libkamak) or KAMAK_ERR_NO_MEMORY.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_partial_create(const kamak_json_limits *limits,
                                                                 const kamak_allocator *alloc,
                                                                 kamak_json_partial **out);

/**
 * Appends @p len bytes and checks them.
 *
 * Text that becomes invalid is not an error here: the state becomes #KAMAK_JSON_PARTIAL_INVALID,
 * kamak_json_partial_error() says where and why, and later bytes are still stored, unchecked, so
 * that the whole text can be reported.
 *
 * @return KAMAK_OK; KAMAK_ERR_LIMIT_EXCEEDED when the text would exceed
 *         ::kamak_json_limits.max_input_bytes; KAMAK_ERR_NO_MEMORY; KAMAK_ERR_INVALID_ARGUMENT for
 *         a NULL @p p, or a NULL @p bytes with a nonzero @p len. After KAMAK_ERR_LIMIT_EXCEEDED or
 *         KAMAK_ERR_NO_MEMORY, none of the bytes of that call are stored, and every later call
 *         fails with the same status.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_partial_append(kamak_json_partial *p,
                                                                 const char *bytes, size_t len);

/** The state of the text so far. #KAMAK_JSON_PARTIAL_EMPTY for NULL. */
KAMAK_API kamak_json_partial_state kamak_json_partial_state_of(const kamak_json_partial *p);

/**
 * Where and why the text became #KAMAK_JSON_PARTIAL_INVALID.
 *
 * In that state, @p err->offset is the first byte that cannot continue a valid JSON value, or that
 * goes over a limit; the bytes before it are the start of a valid value. @p err->status is
 * KAMAK_ERR_PARSE, KAMAK_ERR_INVALID_UTF8 or KAMAK_ERR_LIMIT_EXCEEDED. Where the text has more
 * than one problem, kamak_json_parse() may report another one, at another offset. In every other
 * state, @p err->status is KAMAK_OK and @p err->offset is 0.
 */
KAMAK_API void kamak_json_partial_error(const kamak_json_partial *p, kamak_json_error *err);

/** The bytes appended so far, followed by a NUL byte. Valid until the next append or free. */
KAMAK_API kamak_str kamak_json_partial_text(const kamak_json_partial *p);

/**
 * Parses the text with kamak_json_parse() under the accumulator's limits.
 *
 * It succeeds only in the #KAMAK_JSON_PARTIAL_COMPLETE state, and can still fail there with
 * KAMAK_ERR_DUPLICATE_KEY or, for a number too large for a double, KAMAK_ERR_PARSE. In any other
 * state it fails as kamak_json_parse() fails on the same text. The text stays available.
 *
 * @param p   The accumulator.
 * @param out Receives the document, owned by the caller; set to NULL on failure.
 * @param err Optional; filled on failure.
 * @return As kamak_json_parse().
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_partial_finish(const kamak_json_partial *p,
                                                                 kamak_json_doc **out,
                                                                 kamak_json_error *err);

/**
 * A best-effort value for the text so far, for showing a value while it arrives.
 *
 * In the #KAMAK_JSON_PARTIAL_COMPLETE state it is the parsed text. Otherwise it is the text up to
 * the last point where the value can be closed, with the open string and containers closed:
 * - an open string value keeps the characters received so far;
 * - an incomplete member name, a member with no value yet, an incomplete literal, and a number
 *   inside an array or object that has not been ended by the byte after it are left out.
 *
 * So `{"path":"src/ma` gives `{"path":"src/ma"}`, and `[1,2` gives `[1]`. In the
 * #KAMAK_JSON_PARTIAL_INVALID state it shows the valid text before the error offset.
 *
 * @param p   The accumulator.
 * @param out Receives a document, owned by the caller; set to NULL on failure.
 * @return KAMAK_OK; KAMAK_ERR_NOT_FOUND when there is no value to show yet (only whitespace, or an
 *         incomplete number or literal at the top level); KAMAK_ERR_NO_MEMORY; or, as with
 *         kamak_json_partial_finish(), KAMAK_ERR_DUPLICATE_KEY or KAMAK_ERR_PARSE for a duplicate
 *         member name or a number too large for a double; KAMAK_ERR_INVALID_ARGUMENT for NULL
 *         arguments.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_json_partial_snapshot(const kamak_json_partial *p,
                                                                   kamak_json_doc **out);

/** Frees @p p. Documents it returned stay valid. NULL is a no-op. */
KAMAK_API void kamak_json_partial_free(kamak_json_partial *p);

KAMAK_END_DECLS

#endif /* KAMAK_JSON_H */
