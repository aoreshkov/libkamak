# JSON Schema

MCP describes a tool's arguments and its structured result with JSON Schema
(draft 2020-12): the tool's `inputSchema` and `outputSchema`.
`kamak/schema.h` compiles such a schema once and validates any number of
values against it. When asked to, the server checks each tool's arguments
against its input schema, and the client checks each tool's structured
result against its output schema. Elsewhere, an application calls the
validator where it wants a check.

## Compiling a schema

`kamak_schema_compile()` takes a parsed schema and copies what it needs, so
the document can be freed right away:

```c
/* Compiles a schema written as JSON text. */
static kamak_status compile_schema(kamak_str text, kamak_schema **out)
{
    kamak_json_doc *doc = NULL;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_status st = kamak_json_parse(text.ptr, text.len, NULL, NULL, &doc, &err);
    if (st == KAMAK_OK) {
        st = kamak_schema_compile(kamak_json_doc_root(doc), NULL /* defaults */, NULL, out, &err);
    }
    if (st != KAMAK_OK) {
        /* For example: unknown keyword "maxlength" at /properties/query/maxlength */
        fprintf(stderr, "schema: %s\n", err.message);
    }
    kamak_json_doc_free(doc); /* the compiled schema keeps a copy */
    return st;
}
```

Compiling checks the schema itself. A malformed keyword, such as
`"minLength": -1`, fails with `KAMAK_ERR_PARSE`. A `$ref` to nothing fails
with `KAMAK_ERR_NOT_FOUND`. A keyword the validator does not implement fails
with `KAMAK_ERR_UNSUPPORTED`. The error message names the problem and where it
is, as a JSON Pointer into the schema.

That last rule is deliberate: by default, a schema you write is either checked
in full or not compiled at all. A misspelled keyword, which other validators
skip without a word, is caught when the program starts rather than when a
check it was meant to make is missing. The implemented keywords are those of
2020-12 except `pattern` and `patternProperties`, which need a regular
expression engine, and `$dynamicRef`, `$dynamicAnchor`, `$vocabulary` and
embedded schema resources (`$id` below the root). Annotations such as `title`,
`description`, `default` and `examples` are always accepted, and so is every
keyword that starts with `x-`, such as MCP's `x-mcp-header`.

## Validating a tool's arguments

A server created with `validate_tool_arguments` checks the arguments of every
`tools/call` against the tool's `input_schema` before the handler runs:

```c
static kamak_status create_checking_server(kamak_server **out)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("catalogue");
    o.info.version = KAMAK_STR("1.0.0");
    o.validate_tool_arguments = true;
    return kamak_server_create(&o, out);
}
```

Each tool's schema is then compiled when the tool is added, under the
defaults described above: a schema that does not compile fails
`kamak_server_add_tool()` with the status of `kamak_schema_compile()`. To find
out why, compile the schema yourself and read the error message. To use
keywords the validator lacks, such as `pattern`, set
`tool_schema_options` to options with `KAMAK_SCHEMA_UNKNOWN_IGNORE`. Those
keywords are then not checked.

Arguments that do not match never reach the handler. Since protocol revision
2025-11-25, invalid arguments are a tool error, which the model reads and can
correct, rather than a protocol error. So the server answers with a tool
result marked `isError` that lists the problems, one per line, up to 16:

```text
Invalid arguments for tool search:
arguments/query: 0 characters, at least 1 allowed
arguments/limit: 0 is less than the minimum 1
```

A call without arguments is checked as an empty object, so `required`
members are reported as missing. A handler can then rely on what the schema
promises. It still reads the arguments with the usual JSON functions, which
check types anyway.

### Validating in a handler

To word the messages yourself, or to check only some tools, validate in the
handler instead. Each violation comes to a callback with its place in the
value and a message:

```c
typedef struct problems {
    char text[512];
    size_t len;
} problems;

/* Collects "where: what" lines for the model. */
static void on_violation(void *user, kamak_str where, kamak_str message)
{
    problems *p = user;
    size_t room = sizeof p->text - p->len;
    int n = snprintf(p->text + p->len, room, "%s%s: %s", p->len > 0 ? "\n" : "",
                     where.len > 0 ? where.ptr : "arguments", message.ptr);
    if (n > 0 && (size_t)n < room) {
        p->len += (size_t)n;
    } else {
        p->text[p->len] = '\0'; /* no room: leave the line out, as a cut could split a character */
    }
}

static kamak_status search(kamak_call *call, void *user)
{
    const kamak_schema *schema = user;
    const kamak_json *args = kamak_call_arguments(call);
    if (args == NULL) {
        kamak_status st = kamak_call_add_text(call, KAMAK_STR("arguments are required"));
        return st != KAMAK_OK ? st : kamak_call_set_tool_error(call, true);
    }
    problems p = {{0}, 0};
    kamak_status st = kamak_schema_validate(schema, args, on_violation, &p);
    if (st == KAMAK_ERR_SCHEMA_VIOLATION) {
        /* For example: /limit: 0 is less than the minimum 1 */
        st = kamak_call_add_text(call, (kamak_str){p.text, p.len});
        return st != KAMAK_OK ? st : kamak_call_set_tool_error(call, true);
    }
    if (st != KAMAK_OK) {
        return st; /* out of memory, or a limit (see below): an internal error */
    }
    /* The arguments match the schema: "query" is a non-empty string. */
    kamak_str query;
    st = kamak_json_get_string(kamak_json_obj_get(args, KAMAK_STR("query")), &query);
    if (st != KAMAK_OK) {
        return st;
    }
    return kamak_call_add_text(call, KAMAK_STR("no results"));
}

#define SEARCH_SCHEMA                                                                              \
    "{\"type\":\"object\",\"properties\":{"                                                        \
    "\"query\":{\"type\":\"string\",\"minLength\":1},"                                             \
    "\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":50}},"                              \
    "\"required\":[\"query\"],\"additionalProperties\":false}"

/* The schema is freed with kamak_schema_free() once the server is gone. */
static kamak_status add_search_tool(kamak_server *srv, kamak_schema **schema)
{
    kamak_status st = compile_schema(KAMAK_STR(SEARCH_SCHEMA), schema);
    if (st != KAMAK_OK) {
        return st;
    }
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("search");
    t.description = KAMAK_STR("Searches the catalogue");
    t.input_schema = KAMAK_STR(SEARCH_SCHEMA); /* the same text the clients see */
    t.fn = search;
    t.user = *schema;
    return kamak_server_add_tool(srv, &t);
}
```

The callback runs once for each violation, so the model learns about every
problem in one round. Pass a NULL callback to learn only whether the value is
valid: validation then stops at the first violation. The pointer is empty for
the value itself and NUL-terminated, like the message. Messages are written
for people, in English, and their wording may change between versions; do
not parse them.

Inside `anyOf`, `oneOf`, `not` and `if`, a failing alternative is not
reported on its own, since failing is what an alternative is allowed to do.
The keyword reports one violation instead, such as `matches none of the 2
anyOf alternatives`.

A compiled schema does not change. Several threads may validate against it
at once, which suits the worker threads of the HTTP server.

## Schemas written by others

A client that checks a server's results against its `outputSchema` did not
write that schema, and cannot fix a keyword the validator lacks. For such
schemas, tell the compiler to ignore what it does not implement, as the
client's own check does (see below):

```c
static kamak_status compile_foreign(const kamak_json *output_schema, kamak_schema **out)
{
    kamak_schema_options o = KAMAK_SCHEMA_OPTIONS_INIT;
    o.unknown_keywords = KAMAK_SCHEMA_UNKNOWN_IGNORE; /* such as "pattern" */
    return kamak_schema_compile(output_schema, &o, NULL, out, NULL);
}
```

An ignored keyword never rejects a value, not even through `not` or `oneOf`:
where the outcome depends on it, the value passes. Where `patternProperties` is
ignored, `additionalProperties` next to it is ignored too, because it depends
on which members the patterns match.

Some schemas still do not compile: a `$ref` to another document (nothing is
fetched), a `$schema` other than 2020-12, or one of the unsupported features
above, all with `KAMAK_ERR_UNSUPPORTED`. A client then decides for itself,
usually by accepting the result unchecked.

### Checking structured results

The MCP specification says clients SHOULD validate a tool's
`structuredContent` against its `outputSchema`. A client created with
`validate_structured_content` does so:

```c
static void on_client_warning(void *user, kamak_str message)
{
    (void)user;
    fprintf(stderr, "mcp: %.*s\n", (int)message.len, message.ptr);
}

static kamak_status create_checking_client(kamak_client_transport *tr, kamak_client **out)
{
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("my-host");
    o.info.version = KAMAK_STR("3.2.0");
    o.on_warning = on_client_warning; /* says what does not match */
    o.validate_structured_content = true;
    return kamak_client_create(&o, tr, out);
}
```

The client compiles the output schemas of the tools in every `tools/list`
result it receives, with unknown keywords ignored, and checks the results of
those tools. A tool it has not listed is not checked, so list the tools
before calling them. A first page of `tools/list` replaces what it knew.

A result whose `structuredContent` does not match, or is missing although
the tool has an output schema, ends the request with
`KAMAK_ERR_SCHEMA_VIOLATION`. `kamak_client_request_result()` still returns
the result, and `on_warning` gets one message per violation, such as
`a tool result does not match its outputSchema: forecast
(structuredContent/temperature: expected number, got string)`. A tool error
(`isError`) is not checked. An output schema that does not compile leaves
the listing as it is: `on_warning` reports it, and that tool's results pass
unchecked. `output_schema_options` sets other compile options.

## Formats

In 2020-12, `format` is an annotation: `"format": "uri"` does not reject
`"not a uri"`. Set `kamak_schema_options.assert_formats` to check the formats
MCP uses: `date-time` (RFC 3339), `uri` (RFC 3986), `uri-template`
(RFC 6570) and `byte` (padded base64, for binary data). Any other format is
then an unknown keyword, rejected or ignored as `unknown_keywords` says.

## Numbers and strings

Numbers compare by their exact value. `1` and `1.0` are equal, for `const`,
`enum` and `uniqueItems` too, and a number with no fractional part is an
`integer`. Integers beyond 2^53, which a `double` cannot hold, are compared
without rounding, and `multipleOf` is exact for whole divisors. With a
fractional divisor it goes by the numbers as they are written, so `0.3` is a
multiple of `0.1`. String
lengths count Unicode code points: `"é"` has a `maxLength` of 1, although it
takes two bytes.

## oneOf and anyOf

A branch of a `oneOf` or `anyOf` that fails is simply a branch that does not
apply. So a type constraint inside a branch is not enforced when the value
matches another branch: with `"oneOf": [{"required": ["url"], "properties":
{"url": {"type": "string"}}}, {"required": ["path"]}]`, the value
`{"url": 7, "path": "/x"}` is valid, through the second branch. The MCP
specification therefore advises tool schemas to declare `properties` at the
root and to keep the branches to presence assertions such as `required`:

```json
{
  "type": "object",
  "properties": {"url": {"type": "string"}, "path": {"type": "string"}},
  "oneOf": [{"required": ["url"]}, {"required": ["path"]}]
}
```

To tell that exactly one branch of a `oneOf` matches, the validator must try
all of them, where `anyOf` can stop at the first match. When the branches
cannot overlap, the two mean the same, and `anyOf` does less work.

## Limits

A schema can take time that grows exponentially with the depth of the value:
an `anyOf` of two alternatives that each apply the whole schema to every item
again doubles the work at each level. Two options bound this, and
`kamak_schema_validate()` returns `KAMAK_ERR_LIMIT_EXCEEDED` when one is
reached:

- `max_depth`: the deepest nesting of schema applications, counting each
  `$ref` and each level of the value; 256 by default and at most 1024. A
  schema nested deeper than this does not compile.
- `max_steps`: the most steps in one validation; one million by default. Each
  schema applied is a step, and so is each comparison for `const`, `enum` and
  `uniqueItems`.

A schema with more than 32768 subschemas does not compile either.

A value that reaches a limit is neither valid nor invalid. A server should
treat it as an argument it cannot accept, not as a valid one.
