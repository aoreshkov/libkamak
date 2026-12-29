/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Request metadata headers shared by the server (validation) and the client
 * (generation): x-mcp-header annotations of tool input schemas and the value
 * encoding of `Mcp-Name` and `Mcp-Param-*` headers.
 */
#ifndef KAMAK_XHEADER_H
#define KAMAK_XHEADER_H

#include "internal.h"
#include "kamak/json.h"

/* A tool parameter mirrored into an `Mcp-Param-{header}` HTTP header. */
typedef struct kamak__hdr_param {
    kamak_str header; /* the x-mcp-header value */
    kamak_str *path;  /* chain of `properties` keys from the schema root */
    size_t depth;
} kamak__hdr_param;

#define KAMAK__MAX_HDR_PARAMS 64

/* RFC 9110 tchar. */
KAMAK__HIDDEN bool kamak__http_tchar(unsigned char c);

/* ASCII case-insensitive equality. */
KAMAK__HIDDEN bool kamak__ascii_ieq(kamak_str a, kamak_str b);

/*
 * Validates the x-mcp-header annotations of a tool input schema: each must sit
 * on a property reachable from the root through `properties` keys only, name
 * a non-empty HTTP token that is unique case-insensitively, and annotate a
 * string, integer or boolean. On success the annotations are copied into
 * @p arena (*out may be NULL when *count is 0). Returns KAMAK_OK,
 * KAMAK_ERR_INVALID_ARGUMENT with a static *reason for an invalid schema, or
 * KAMAK_ERR_NO_MEMORY.
 */
KAMAK__HIDDEN kamak_status kamak__xhdr_collect(const kamak_allocator *alloc, kamak__arena *arena,
                                               const kamak_json *schema, kamak__hdr_param **out,
                                               size_t *count, const char **reason);

/* The value at the parameter's path in @p arguments, or NULL. */
KAMAK__HIDDEN const kamak_json *kamak__xhdr_lookup(const kamak_json *arguments,
                                                   const kamak__hdr_param *p);

/*
 * Encodes a header value: as-is when it is visible ASCII with no leading or
 * trailing whitespace and does not look like the sentinel, otherwise as
 * `=?base64?{base64 of the UTF-8 bytes}?=`. The result is in @p arena.
 */
KAMAK__HIDDEN kamak_status kamak__xhdr_encode(kamak__arena *arena, kamak_str value, kamak_str *out);

/* The value of an integer within the JavaScript safe range, however it is written (`42`, `42.0`,
 * `4.2e1`). False for anything else. */
KAMAK__HIDDEN bool kamak__xhdr_integer(const kamak_json *value, int64_t *out);

/* Whether a parameter with this value (NULL: absent) is mirrored into its header: client and server
 * must agree. True for strings, booleans and what kamak__xhdr_integer() accepts. */
KAMAK__HIDDEN bool kamak__xhdr_mirrored(const kamak_json *value);

/*
 * Renders a JSON value as an `Mcp-Param-*` header value: strings encoded with
 * kamak__xhdr_encode(), integers in decimal, booleans as `true`/`false`. Sets
 * *present to false (and succeeds) for values that are not mirrored.
 */
KAMAK__HIDDEN kamak_status kamak__xhdr_render(kamak__arena *arena, const kamak_json *value,
                                              kamak_str *out, bool *present);

#endif /* KAMAK_XHEADER_H */
