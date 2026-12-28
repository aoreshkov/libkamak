/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file schema.h
 * @brief A JSON Schema (draft 2020-12) validator.
 *
 * Compile a schema once with kamak_schema_compile(), then validate any number
 * of values against it with kamak_schema_validate(). This is the dialect MCP
 * uses for a tool's `inputSchema` and `outputSchema`; a schema without
 * `$schema` is read as 2020-12.
 *
 * **Keywords.** Every keyword of the 2020-12 core and applicator, validation,
 * unevaluated, format-annotation, content and meta-data vocabularies is
 * implemented, except these:
 * - `pattern` and `patternProperties`, which need a regular expression engine.
 *   They count as unknown keywords (see ::kamak_schema_unknown). Where
 *   `patternProperties` is ignored, `additionalProperties` in the same schema
 *   is ignored too, and every member counts as evaluated for
 *   `unevaluatedProperties`, so that ignoring it never rejects a valid value.
 * - `$dynamicRef`, `$dynamicAnchor` and `$vocabulary`, and `$id` anywhere but
 *   at the root (an embedded schema resource): compiling fails with
 *   #KAMAK_ERR_UNSUPPORTED.
 *
 * **References.** `$ref` resolves within the schema only: `#` and `#/...` (a
 * JSON Pointer, percent-encoded as a URI fragment), `#name` for a `$anchor`,
 * and either form after the root's `$id`. Nothing is fetched: any other
 * reference fails with #KAMAK_ERR_UNSUPPORTED. A `$schema` other than
 * `https://json-schema.org/draft/2020-12/schema` fails the same way, rather
 * than being read with 2020-12 rules.
 *
 * **Annotations.** `title`, `description`, `default`, `examples`,
 * `deprecated`, `readOnly`, `writeOnly`, `$comment`, `$defs`,
 * `contentEncoding`, `contentMediaType`, `contentSchema` and every keyword
 * that starts with `x-` (such as MCP's `x-mcp-header`) are accepted and do not
 * affect validation.
 *
 * **Formats.** `format` is an annotation unless
 * ::kamak_schema_options::assert_formats is set. Then `date-time` (RFC 3339),
 * `uri` (RFC 3986), `uri-template` (RFC 6570) and `byte` (padded RFC 4648
 * base64, which MCP uses for binary data) are checked.
 *
 * **Values.** Numbers compare by their exact value: `1` equals `1.0`, and
 * integers beyond 2^53 are not rounded. A number with no fractional part is an
 * `integer`. String lengths count Unicode code points.
 *
 * A compiled schema is immutable: several threads may validate against it at
 * once, provided its allocator is thread-safe. Neither function makes system
 * calls.
 */
#ifndef KAMAK_SCHEMA_H
#define KAMAK_SCHEMA_H

#include "kamak/core.h"
#include "kamak/json.h"

KAMAK_BEGIN_DECLS

typedef struct kamak_schema kamak_schema; /**< A compiled schema. */

/**
 * What compiling does with a keyword it does not implement. Annotations (see
 * the file description) are always known.
 */
typedef enum kamak_schema_unknown {
    /** Compiling fails with #KAMAK_ERR_UNSUPPORTED, so nothing goes unchecked. The default. */
    KAMAK_SCHEMA_UNKNOWN_REJECT = 0,
    /**
     * The keyword is ignored, for schemas written by others. Ignoring one never makes a value
     * invalid: where the outcome under `not`, `oneOf`, `if` or `contains` depends on an ignored
     * `pattern`, `patternProperties` or format, the value passes.
     */
    KAMAK_SCHEMA_UNKNOWN_IGNORE = 1
} kamak_schema_unknown;

/** Options for kamak_schema_compile(). */
typedef struct kamak_schema_options {
    uint32_t struct_size; /**< sizeof(kamak_schema_options); set by the INIT macro. */
    /** Keywords this validator does not implement. Default ::KAMAK_SCHEMA_UNKNOWN_REJECT. */
    kamak_schema_unknown unknown_keywords;
    /**
     * Check the formats listed in the file description. An unknown format is
     * then an unknown keyword (see @ref unknown_keywords). Default false: in
     * 2020-12, `format` is an annotation, and every format is accepted.
     */
    bool assert_formats;
    /**
     * The deepest nesting of schema applications, counting each `$ref` and
     * each level of the value. 0: 256; at most 1024, beyond which compiling
     * fails with #KAMAK_ERR_INVALID_ARGUMENT. A schema nested deeper fails to
     * compile with #KAMAK_ERR_LIMIT_EXCEEDED.
     */
    uint32_t max_depth;
    /**
     * The most steps in one kamak_schema_validate() call. 0: 1000000. A step
     * is one application of a schema, or one comparison of two values for
     * `const`, `enum` or `uniqueItems`; long strings and member names,
     * searches in large objects and reports of violations below long names
     * take more. Bounds the time that nested alternatives (which can grow
     * exponentially with the value's depth) or long lists can take.
     */
    uint32_t max_steps;
} kamak_schema_options;

/** Initializes a ::kamak_schema_options with its defaults. */
#define KAMAK_SCHEMA_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_schema_options)

/**
 * Receives one violation.
 *
 * @param user             The pointer given to kamak_schema_validate().
 * @param instance_pointer Where in the value, as a JSON Pointer (RFC 6901): empty
 *                         for the value itself, `/a/0` for the first item of its
 *                         member `a`. NUL-terminated.
 * @param message          What is wrong, in English, such as `expected string, got
 *                         integer`. Values quoted in it are cut to about 72 bytes.
 *                         NUL-terminated.
 *
 * Both slices are borrowed for the duration of the call.
 */
typedef void (*kamak_schema_report_fn)(void *user, kamak_str instance_pointer, kamak_str message);

/**
 * Compiles @p schema. The schema is copied: @p schema may be freed afterwards.
 *
 * @param schema  A schema: an object or a boolean.
 * @param options NULL for the defaults; copied.
 * @param alloc   NULL for the default allocator. Must outlive the schema.
 * @param out     Receives the schema, to free with kamak_schema_free(); NULL on failure.
 * @param err     Optional; filled on failure. Its `message` names the problem and
 *                where it is in the schema, as a JSON Pointer, cut if it does not fit;
 *                its `offset` is 0.
 * @return
 * - #KAMAK_OK;
 * - #KAMAK_ERR_PARSE: the schema is malformed, such as `"minLength": -1`;
 * - #KAMAK_ERR_UNSUPPORTED: an unknown keyword under ::KAMAK_SCHEMA_UNKNOWN_REJECT,
 *   or an unsupported feature (see the file description);
 * - #KAMAK_ERR_NOT_FOUND: a `$ref` to a place or `$anchor` the schema does not have;
 * - #KAMAK_ERR_DUPLICATE_KEY: an object in @p schema has a member name twice;
 * - #KAMAK_ERR_LIMIT_EXCEEDED: the schema is nested deeper than `max_depth`, or
 *   has more than 32768 subschemas, or its `$ref`s take too much work to
 *   resolve (many references into very large objects);
 * - #KAMAK_ERR_NO_MEMORY;
 * - #KAMAK_ERR_INVALID_ARGUMENT (#KAMAK_ERR_UNSUPPORTED for a newer `struct_size`).
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_schema_compile(const kamak_json *schema,
                                                            const kamak_schema_options *options,
                                                            const kamak_allocator *alloc,
                                                            kamak_schema **out,
                                                            kamak_json_error *err);

/**
 * Validates @p instance against @p s, and reports each violation to @p report.
 *
 * Inside `anyOf`, `oneOf`, `not` and `if`, alternatives that fail are not
 * reported one by one: the keyword reports a single violation of its own.
 *
 * @param s        The compiled schema.
 * @param instance The value to check.
 * @param report   NULL to report nothing; validation then stops at the first
 *                 violation.
 * @param user     Passed to @p report.
 * @return
 * - #KAMAK_OK: @p instance is valid;
 * - #KAMAK_ERR_SCHEMA_VIOLATION: it is not, and each violation was reported;
 * - #KAMAK_ERR_LIMIT_EXCEEDED: validation went deeper than `max_depth` or took
 *   more than `max_steps`; violations found so far were reported;
 * - #KAMAK_ERR_NO_MEMORY;
 * - #KAMAK_ERR_INVALID_ARGUMENT: @p s or @p instance is NULL.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_schema_validate(const kamak_schema *s,
                                                             const kamak_json *instance,
                                                             kamak_schema_report_fn report,
                                                             void *user);

/** Frees @p s. */
KAMAK_API void kamak_schema_free(kamak_schema *s);

KAMAK_END_DECLS

#endif /* KAMAK_SCHEMA_H */
