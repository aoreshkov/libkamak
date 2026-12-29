# JSON

MCP messages are JSON, and so are tool arguments, results and schemas.
`kamak/json.h` reads and builds JSON through opaque handles: `kamak_json` for
values of a parsed document, which are read-only, and `kamak_json_mut` for
values being built.

## Reading

Handlers and clients mostly read values that libkamak parsed already
(`kamak_call_arguments()`, `kamak_client_request_result()`). Lookups are
forgiving: `kamak_json_obj_get()` and `kamak_json_arr_get()` return NULL for a
missing member or element, and also when given NULL or a value of another
type, so a path can be followed without a check at every step. The typed
getters then fail on NULL or on the wrong type, which is the one check that
is needed:

```c
/* {"user":{"name":"Ada","langs":["C","Ada"]},"age":36} */
static void read_person(const kamak_json *v)
{
    kamak_str name;
    if (kamak_json_get_string(kamak_json_obj_get(kamak_json_obj_get(v, KAMAK_STR("user")), KAMAK_STR("name")),
                            &name) == KAMAK_OK) {
        printf("name: %.*s\n", (int)name.len, name.ptr); /* borrowed from the document */
    }
    int64_t age;
    if (kamak_json_get_int64(kamak_json_obj_get(v, KAMAK_STR("age")), &age) == KAMAK_OK) {
        printf("age: %lld\n", (long long)age);
    }
    kamak_json_iter it;
    const kamak_json *langs =
        kamak_json_obj_get(kamak_json_obj_get(v, KAMAK_STR("user")), KAMAK_STR("langs"));
    if (kamak_json_arr_iter_init(langs, &it)) {
        const kamak_json *lang;
        while ((lang = kamak_json_arr_iter_next(&it)) != NULL) {
            kamak_str s;
            if (kamak_json_get_string(lang, &s) == KAMAK_OK) {
                printf("speaks %.*s\n", (int)s.len, s.ptr);
            }
        }
    }
}
```

| Function | Gets |
|---|---|
| `kamak_json_type_of()` | The kind of value: `KAMAK_JSON_NULL`, `BOOL`, `NUMBER`, `STRING`, `ARRAY`, `OBJECT`, or `KAMAK_JSON_INVALID` for NULL. |
| `kamak_json_get_bool()`, `kamak_json_get_string()` | A boolean, a string (NUL-terminated, borrowed). |
| `kamak_json_get_int64()`, `kamak_json_get_double()` | An integer (fails for fractions and out of range), any number. `kamak_json_is_integer()` tells which. |
| `kamak_json_size()` | The number of elements or members. |
| `kamak_json_obj_iter_init()`, `kamak_json_obj_iter_next()` | Each member of an object, with its name, in document order. |
| `kamak_json_equal()` | Deep equality, ignoring member order. |
| `kamak_json_write()` | Compact JSON text, allocated: free it with `kamak_free()`. |

Strings and values borrowed from a document live as long as the document:
for a handler, the call; for a client, until the request is freed. Copy what
must live longer.

### Parsing

To parse JSON of its own, an application uses `kamak_json_parse()`:

```c
static kamak_status load_config(const char *text, size_t len)
{
    kamak_json_doc *doc = NULL;
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_status st =
        kamak_json_parse(text, len, NULL /* default limits */, NULL /* malloc */, &doc, &err);
    if (st != KAMAK_OK) {
        fprintf(stderr, "config: %s at byte %zu\n", err.message, err.offset);
        return st;
    }
    const kamak_json *root = kamak_json_doc_root(doc);
    printf("%zu settings\n", kamak_json_size(root));
    kamak_json_doc_free(doc);
    return KAMAK_OK;
}
```

The parser is strict: RFC 8259 and the I-JSON rules (well-formed UTF-8, no
lone surrogates, no duplicate member names), with no comments or trailing
commas. `kamak_json_limits` bounds the input size, the nesting depth, the
length of strings and the number of items, which matters for untrusted
input. libkamak parses every inbound message with the limits in the server or
client options (`limits`), whose defaults suit untrusted peers. A limit of 0
is the default.

Initialize the `kamak_json_error` as shown before passing it to a function.

## Building values

A handler builds its result with the call's builder, `kamak_call_builder()`,
and never frees anything: the values belong to the call. Elsewhere,
`kamak_json_builder_create()` makes a builder that `kamak_json_builder_free()`
releases with all its values.

```c
static kamak_status build_and_print(void)
{
    kamak_json_builder *b = NULL;
    kamak_status st = kamak_json_builder_create(NULL, &b);
    if (st != KAMAK_OK) {
        return st;
    }
    kamak_json_mut *obj = kamak_json_mut_object(b);
    kamak_json_mut *tags = kamak_json_mut_array(b);
    /* Errors are sticky: check the statuses as you go, or once at the end. */
    st = kamak_json_mut_arr_push(b, tags, kamak_json_mut_string(b, KAMAK_STR("fast")));
    if (st == KAMAK_OK) {
        st = kamak_json_mut_arr_push(b, tags, kamak_json_mut_string(b, KAMAK_STR("cheap")));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, obj, KAMAK_STR("name"),
                                  kamak_json_mut_string(b, KAMAK_STR("a \"quoted\" name")));
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, obj, KAMAK_STR("tags"), tags);
    }
    if (st == KAMAK_OK) {
        st = kamak_json_mut_obj_put(b, obj, KAMAK_STR("count"), kamak_json_mut_int64(b, 3));
    }
    char *text = NULL;
    size_t len = 0;
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(b, obj, NULL, &text, &len);
    }
    if (st == KAMAK_OK) {
        printf("%.*s\n", (int)len,
               text); /* {"name":"a \"quoted\" name","tags":["fast","cheap"],"count":3} */
        kamak_free(NULL, text);
    }
    kamak_json_builder_free(b);
    return st;
}
```

Constructors return NULL once something failed (memory, invalid UTF-8, a NaN),
and the builder remembers the first error: passing that NULL on makes the
next `obj_put` or `arr_push` fail with it, and
`kamak_json_builder_status()` reports it. So a whole value can be built and
checked once.

Two shortcuts help with fixed shapes:

- `kamak_json_mut_parse()` parses JSON text into the builder, for a schema or a
  template that is easier to write as text. Its last argument is NULL, or
  explicit `kamak_json_limits` for text larger than the defaults allow.
- `kamak_json_mut_copy()` copies a value of a parsed document, for example a
  part of the request to echo back.

### Raw values

`kamak_json_mut_raw()` makes a value that is written as exactly the text
given, whitespace and escapes included. It is for JSON received from
elsewhere that must be passed on byte for byte, for example a value that a
remote API echoes back and compares:

```c
/* body: {"model":"m","input":<stored bytes, unchanged>} */
static kamak_status build_body(kamak_json_builder *b, kamak_str stored, char **out, size_t *len)
{
    kamak_json_mut *body = kamak_json_mut_object(b);
    kamak_status st =
        kamak_json_mut_obj_put(b, body, KAMAK_STR("model"), kamak_json_mut_string(b, KAMAK_STR("m")));
    if (st == KAMAK_OK) {
        /* Checked like kamak_json_parse() under the default limits, then copied as is. */
        st = kamak_json_mut_obj_put(b, body, KAMAK_STR("input"), kamak_json_mut_raw(b, stored, NULL));
    }
    return st == KAMAK_OK ? kamak_json_mut_write(b, body, NULL, out, len) : st;
}
```

- The text must be one complete, valid JSON value; it is checked like
  `kamak_json_parse()` under the limits given.
- A raw value is sealed. `kamak_json_mut_type_of()` reports its kind, but
  members cannot be read or added: `kamak_json_mut_obj_get()` returns NULL,
  and `obj_put` or `arr_push` into it fails. `kamak_json_mut_get_string()`
  fails too, because the text still holds its quotes and escapes. Do not
  use one where libkamak adds members, such as a result's `_meta`.
- The text may hold CR or LF between tokens, so the output may too.
  Transports that frame messages by line (stdio, SSE) write those bytes as
  spaces; an HTTP body built for another service keeps them.

### Output

`kamak_json_write()` and `kamak_json_mut_write()` produce the same bytes for
the same value in every release, which matters wherever output is compared or
cached: no whitespace outside raw values, members in document or insertion
order, numbers in their shortest exact form (`100.0`, `1e30`, `1.5e-7`), and
only `"`, `\` and control characters escaped in strings. `json.h` states the
rules in full.

## Values that arrive in pieces

A JSON value sometimes arrives in fragments, for example tool-call arguments
streamed by a model API. `kamak_json_partial` collects the fragments and,
after each one, says what the text so far is. Create one with
`kamak_json_partial_create()`, which takes `kamak_json_limits` like
`kamak_json_parse()`.

| State | Meaning |
|---|---|
| `KAMAK_JSON_PARTIAL_EMPTY` | Nothing yet, or only whitespace. |
| `KAMAK_JSON_PARTIAL_INCOMPLETE` | The start of a value. |
| `KAMAK_JSON_PARTIAL_COMPLETE` | One whole value, then only whitespace. |
| `KAMAK_JSON_PARTIAL_INVALID` | Cannot become a value any more, or over a limit. Final. |

```c
/* For each fragment. Returns false once the value cannot be valid any more. */
static bool on_fragment(kamak_json_partial *p, kamak_str fragment)
{
    if (kamak_json_partial_append(p, fragment.ptr, fragment.len) != KAMAK_OK) {
        return false; /* over max_input_bytes, or out of memory */
    }
    return kamak_json_partial_state_of(p) != KAMAK_JSON_PARTIAL_INVALID;
}

/* At the end of the stream: the arguments, or why there are none. */
static kamak_status on_end(kamak_json_partial *p, kamak_json_doc **args)
{
    kamak_json_error err = KAMAK_JSON_ERROR_INIT;
    kamak_status st = kamak_json_partial_finish(p, args, &err);
    if (st != KAMAK_OK) {
        kamak_str text = kamak_json_partial_text(p); /* the whole text, even when invalid */
        fprintf(stderr, "bad arguments at byte %zu (%s): %.*s\n", err.offset, err.message,
                (int)text.len, text.ptr);
    }
    kamak_json_partial_free(p);
    return st;
}
```

- The bytes are checked as they arrive, under the rules of
  `kamak_json_parse()` and the `kamak_json_limits` given. At the first byte
  that cannot continue a value, the state becomes INVALID and
  `kamak_json_partial_error()` gives its offset and the reason. Later
  fragments are still stored, so the whole text can be reported; only
  `max_input_bytes` refuses them.
- `kamak_json_partial_finish()` parses the text with `kamak_json_parse()`,
  so the two never disagree. Two checks need the whole value and are left to
  it: duplicate member names, and numbers too large for a double (`1e400`).
  So a COMPLETE text can still fail there.
- A number at the top level is COMPLETE as soon as it is one: `12` may still
  become `123`. Values that end in a bracket or a quote have no such case.
- `kamak_json_partial_snapshot()` gives a best-effort value while the text
  is unfinished, for example to show a file that is still being written. Open
  strings and containers are closed. An incomplete member name, a member
  with no value yet, an incomplete literal, and a number that has not been
  ended by the next byte are left out: `{"path":"src/ma` gives
  `{"path":"src/ma"}`, and `[1,2` gives `[1]`. It fails with
  `KAMAK_ERR_NOT_FOUND` while there is nothing to show.
