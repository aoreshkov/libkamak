# Server extension points (SEP-3371)

Status: accepted 2026-12-19. Part 1 is implemented (`src/server/extension.c`,
[guide](../guide/extensions.md)); part 2 waits until SEP-3371 is merged. "Today" below means before
part 1.

[SEP-3371](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/3371) asks SDKs for
three public extension points: extension registration, custom methods, and middleware around
JSON-RPC messages. This document proposes the server side for libkamak. The text it was written
against is commit `bd71954` of the pull request: accepted on 2026-11-28, not merged yet.

The SEP applies to protocol version 2027-03-30 and later. Its MUSTs bind Tier 1 SDKs and read as
SHOULD for others, and SDKs may offer the same on earlier versions. It adds nothing to the wire.

## Summary

- `kamak_server_add_extension()` declares an extension and runs its setup callback. Dependencies
  are checked in `kamak_server_start()`, so the order of registration does not matter to them.
- `kamak_server_add_method()` registers a request or a notification, with optional JSON Schemas.
  Handlers are ordinary `kamak_handler_fn` functions on a `kamak_call`.
- `kamak_call_notify()` sends an extension's own notifications on the request's stream.
- `kamak_server_add_middleware()` adds three callbacks around every message: on the request, on
  each outgoing message, and at the end. Registration order is nesting order, first outermost.
- Everything is registered before `kamak_server_start()` and fixed afterwards.
- A failed extension setup makes `kamak_server_start()` fail, so no server runs with half an
  extension.

Work is split into two pull requests: registration and methods first, middleware second. The first
is enough for the Skills extension.

## What exists today

| SEP requirement | Server today |
|---|---|
| Declare an extension's capabilities | Only Tasks, hard-coded in `catalog_capabilities()` (`src/server/registry.c`) |
| Read the client's capabilities | `kamak_call_client_capabilities()` |
| Custom requests | No: `lookup_method()` (`src/server/dispatch.c`) searches a fixed table, the rest gets `-32601` |
| Custom notifications, received | No: `handle_notification()` drops all but `cancelled` and `initialized` |
| Custom notifications, sent | No: only progress, log, subscription and task notifications |
| Unknown `_meta` preserved | Yes: `kamak_call_meta()` |
| Middleware | No. A sink sees serialized text only, after the result is built |

## API, part 1: extensions and methods

All of it goes into `kamak/server.h`.

```c
/** Server features an extension can depend on. */
typedef enum kamak_server_feature {
    KAMAK_FEATURE_TOOLS = 1u << 0,
    KAMAK_FEATURE_PROMPTS = 1u << 1,
    KAMAK_FEATURE_RESOURCES = 1u << 2,
    KAMAK_FEATURE_COMPLETION = 1u << 3,
    KAMAK_FEATURE_TASKS = 1u << 4
} kamak_server_feature;

typedef struct kamak_extension_def {
    uint32_t struct_size;
    kamak_str id;       /* required: "com.example/search" */
    kamak_str settings; /* JSON object for capabilities.extensions[id]; empty: {} */
    unsigned needs;     /* kamak_server_feature bits that must be on at start */
    const kamak_str *depends_on; /* ids of other extensions */
    size_t depends_on_count;
    kamak_status (*setup)(kamak_server *srv, void *user); /* registers its methods etc. */
    void (*destroy)(void *user); /* from kamak_server_destroy(), if the add succeeded */
    void *user;
} kamak_extension_def;

kamak_status kamak_server_add_extension(kamak_server *srv, const kamak_extension_def *def);
bool kamak_server_has_extension(const kamak_server *srv, kamak_str id);

typedef enum kamak_method_kind {
    KAMAK_METHOD_REQUEST = 1,
    KAMAK_METHOD_NOTIFICATION = 2
} kamak_method_kind;

typedef struct kamak_method_def {
    uint32_t struct_size;
    kamak_method_kind kind;  /* required */
    kamak_str name;          /* required: "com.example/search" */
    kamak_str extension;     /* the owning extension; empty: the application */
    kamak_str params_schema; /* JSON Schema; empty: params are not checked */
    kamak_str result_schema; /* requests only; empty: the result is not checked */
    const kamak_schema_options *schema_options; /* NULL: the defaults */
    bool require_client;     /* refuse with -32021 unless the client declared the extension */
    kamak_handler_fn fn;     /* NULL: a notification that is only sent */
    void *user;
} kamak_method_def;

kamak_status kamak_server_add_method(kamak_server *srv, const kamak_method_def *def);

/* In a handler: */
const kamak_json *kamak_call_client_extension(const kamak_call *call, kamak_str id);
kamak_status kamak_call_require_extension(kamak_call *call, kamak_str id);
kamak_status kamak_call_set_result(kamak_call *call, kamak_json_mut *object);
kamak_status kamak_call_notify(kamak_call *call, kamak_str method, kamak_str params);
```

`kamak_call_kind` gains `KAMAK_CALL_CUSTOM` and `KAMAK_CALL_NOTIFICATION`. `kamak_server_options`
gains `on_warning` (a message callback, as `kamak_client_options` already has). Structs get `INIT`
macros. `KAMAK_METHOD_*` names are string macros today; neither new enum value collides with one.

### Example: an extension package

A package is one function that the application calls:

```c
static kamak_status search(kamak_call *call, void *user)
{
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *matches = kamak_json_mut_array(b);
    /* ... fill matches from kamak_call_params(call) and user ... */
    return kamak_call_set_result_field(call, KAMAK_STR("matches"), matches);
}

static kamak_status setup(kamak_server *srv, void *user)
{
    kamak_method_def m = KAMAK_METHOD_DEF_INIT;
    m.kind = KAMAK_METHOD_REQUEST;
    m.name = KAMAK_STR("com.example/search");
    m.extension = KAMAK_STR("com.example/search");
    m.params_schema = KAMAK_STR("{\"type\":\"object\",\"required\":[\"query\"],"
                                "\"properties\":{\"query\":{\"type\":\"string\"}}}");
    m.fn = search;
    m.user = user;
    return kamak_server_add_method(srv, &m);
}

kamak_status example_search_install(kamak_server *srv, void *catalog)
{
    kamak_extension_def x = KAMAK_EXTENSION_DEF_INIT;
    x.id = KAMAK_STR("com.example/search");
    x.needs = KAMAK_FEATURE_RESOURCES;
    x.setup = setup;
    x.user = catalog;
    return kamak_server_add_extension(srv, &x);
}
```

### Registration rules

- **Identifiers** are `prefix/name` with the character rules of `_meta` keys (SEP-2133). A second
  registration of an id gives `KAMAK_ERR_DUPLICATE_KEY`, and so does the id of an extension the
  library implements (`io.modelcontextprotocol/tasks`), enabled or not.
- **Method names** already registered give `KAMAK_ERR_DUPLICATE_KEY`, whether as a request or a
  notification. So do all core names of every revision the library knows, in both directions, and
  the Tasks methods. Names starting with `rpc.` are reserved by JSON-RPC and are refused. A
  namespace is not required, because official extensions use plain names such as `skills/list`.
- **Schemas** compile at registration, with the status of `kamak_schema_compile()` on failure.
  `schema_options` lets a schema with `pattern` in, which the validator does not implement.
- **Order of registration** does not affect dependencies. `kamak_server_start()` checks `needs` and
  `depends_on` against the final state. `KAMAK_FEATURE_RESOURCES`, for example, is met once the
  server declares the `resources` capability.
- **An unmet dependency** makes `kamak_server_start()` return `KAMAK_ERR_NOT_FOUND`. `on_warning`
  names the extension and the requirement, as the SEP demands. The application can add what is
  missing and start again.
- **A failing setup** makes `kamak_server_add_extension()` return its status, and marks the server:
  `kamak_server_start()` returns the same status from then on. Undoing a partial setup would mean
  tracking every tool and method it added. Refusing to start gives the guarantee without that.
- **After start** these functions return `KAMAK_ERR_INVALID_ARGUMENT`, as
  `kamak_server_set_completion()` does. The tables are then immutable and are read without a lock.

### Requests

1. The engine's checks come first, unchanged: JSON-RPC, the standard HTTP headers, `_meta`, version.
2. With `require_client`, a client that did not declare the extension gets `-32021`.
3. Params that do not match `params_schema` get `-32602`, with the violations in the message.
4. The handler runs. Deferral (`KAMAK_PENDING`), cancellation, progress, `kamak_call_fail()`,
   principal and scopes work as they do for a tool.
5. The engine adds `resultType: "complete"` and `serverInfo`. A result that does not match
   `result_schema` is sent as `-32603`, like a tool that omits its structured content today.

`kamak_call_set_cache()` also works for custom requests and adds `ttlMs` and `cacheScope`. Skills
requires both. Without that call neither is sent.

The schemas see the method's own members. `_meta` and `resultType` are on every message, so a schema
with `additionalProperties: false` would otherwise refuse all of them; both are left out of the value
checked. `ttlMs` and `cacheScope` are in it, since schemas such as those of Skills require them.

`KAMAK_INPUT_REQUIRED` is refused for custom requests. The specification limits
`InputRequiredResult` to `tools/call`, `resources/read` and `prompts/get`, and says servers MUST
NOT send it on any other request.

### Notifications

A received notification runs its handler with a `kamak_call` of kind `KAMAK_CALL_NOTIFICATION`.
Nothing is ever sent back: its status is ignored, and params that do not match the schema drop it.
Clients need not send request metadata with a notification, so the version, capabilities and client
info may be absent. The principal and scopes are there, since HTTP authorization runs earlier.

`kamak_call_notify()` sends a registered notification on the stream of the current request. Core
names are refused. There is no function to notify a client outside a request: 2026-07-28 has no
channel for it, and the SEP forbids extensions to add types to `subscriptions/listen`. An extension
that needs a long-lived stream defines a request for it, defers, and calls `kamak_call_notify()`
until `kamak_call_is_cancelled()`.

Its `params` are JSON text rather than a `kamak_json_mut` on purpose. Values in the call's builder
live until the call ends, so a stream open for days would grow without limit. `kamak_call_progress()`
had that cost too, and part 1 fixes it.

## API, part 2: middleware

```c
typedef struct kamak_exchange kamak_exchange;

typedef enum kamak_message_kind {
    KAMAK_MESSAGE_REQUEST = 1,
    KAMAK_MESSAGE_NOTIFICATION = 2,
    KAMAK_MESSAGE_RESULT = 3, /* resultType may be "input_required" */
    KAMAK_MESSAGE_ERROR = 4
} kamak_message_kind;

typedef kamak_status (*kamak_middleware_fn)(kamak_exchange *x, void *user);

typedef struct kamak_middleware_def {
    uint32_t struct_size;
    kamak_str extension;            /* the owning extension; empty: the application */
    kamak_middleware_fn on_request; /* a request or notification came in */
    kamak_middleware_fn on_message; /* a message is about to go out */
    void (*on_end)(kamak_exchange *x, void *user); /* the exchange is over: clean up */
    void *user;
} kamak_middleware_def;

kamak_status kamak_server_add_middleware(kamak_server *srv, const kamak_middleware_def *def);

kamak_message_kind kamak_exchange_kind(const kamak_exchange *x);
kamak_str kamak_exchange_method(const kamak_exchange *x);         /* of the message */
kamak_str kamak_exchange_request_method(const kamak_exchange *x); /* of the exchange */
const kamak_json *kamak_exchange_payload(kamak_exchange *x); /* params, result or error */
kamak_json_builder *kamak_exchange_builder(kamak_exchange *x);
kamak_json_mut *kamak_exchange_edit(kamak_exchange *x); /* a copy that replaces the payload */
kamak_status kamak_exchange_respond(kamak_exchange *x, kamak_json_mut *result);
kamak_status kamak_exchange_fail(kamak_exchange *x, int64_t code, kamak_str message,
                                 kamak_json_mut *data);
kamak_status kamak_exchange_drop(kamak_exchange *x); /* notifications only */
void kamak_exchange_set_data(kamak_exchange *x, void *data); /* this layer's own state */
void *kamak_exchange_data(const kamak_exchange *x);
/* Also: principal, scopes, client capabilities, is_cancelled, as on kamak_call. */
```

### Why callbacks and not `next()`

Most SDKs wrap: a middleware calls `next(request)` and continues when it returns. That does not fit
here. A handler may return `KAMAK_PENDING` and finish on another thread, so `next()` would return
before there is a result. Making it wait would need a thread per request, which the sans-I/O engine
must not have. Three callbacks with a state slot per layer express the same thing. The SEP
allows any shape, and names callbacks.

### Where it runs

```
received:  parse → JSON-RPC → HTTP headers → _meta, version → method lookup
           → on_request (outermost first)
           → params schema, tool or method lookup, argument checks → handler
sent:      handler → result schema, resultType, serverInfo
           → on_message (innermost first) → envelope → serialize → sink
end:       on_end (innermost first) → sink done
```

- **Validation and authorization come first.** HTTP authorization, header checks and version checks
  have passed when a layer runs, so a layer cannot bypass them. It also does not see the messages
  they reject, nor unknown methods.
- **Headers are compared with what was received.** `Mcp-Param-*` is checked inside `handle_call()`
  today, after the tool lookup. That check moves before `on_request`, so an edit of the arguments
  cannot cause a false `-32020`.
- **`requestState` stays bound to the params as received,** not as edited. Otherwise a layer that
  adds a timestamp to `_meta` or the params would invalidate every retry.
- **Edited params are validated again** by the normal checks. The `io.modelcontextprotocol/` fields
  of `_meta` and `progressToken` were applied already, so changing them has no effect on the engine.

### Behaviour

- **Early return:** `kamak_exchange_respond()` or `kamak_exchange_fail()` in `on_request` skips the
  inner layers and the handler. The answer passes `on_message` of the layers outside it. An error
  status from `on_request` gives `-32603`.
- **Streams:** `on_message` runs for each message as it is sent, so nothing is buffered or
  reordered. This includes every notification of a `subscriptions/listen` stream.
- **Dropping:** notifications only, except the subscription acknowledgement, which the protocol
  requires. A received `notifications/cancelled` is applied before any layer sees it, so a layer
  cannot block a cancellation.
- **Cleanup:** `on_end` runs exactly once for every layer whose `on_request` ran, whatever the
  outcome: result, error, early return or cancellation. For a deferred call it waits for the
  handler to finish.
- **Intermediate results:** a layer may answer `input_required` on the three methods that allow it.
  Its `requestState` is its own: the engine seals only handler state. The layer must remove it from
  the retry before passing the request on.
- **Threads:** `on_message` runs on the thread that sends. Calls for one request do not overlap.
  Calls for one subscription can, as they already can for its sink.
- **Order:** the order of the `kamak_server_add_middleware()` calls, first outermost. An extension's
  layers take the position of its `kamak_server_add_extension()` call, so the application decides the
  order across extensions and can place its own layers between them.

### Cost

A server without middleware pays one pointer test per message. With middleware, a payload is
converted only when a layer reads or edits it. Reading an outgoing message costs a
serialize-and-parse, since results are built as `kamak_json_mut` and read as `kamak_json`. A layer
that only counts or times requests never pays it.

### Implementation note

Messages leave from several places: `ex_send()`, `kamak__call_finish()`, progress, log and
subscription sends, the session's input requests, and the `CreateTaskResult` in
`kamak_call_create_task()`. Most already pass through `kamak__send_and_free()`. All of them must go
through one function that runs the layers, and a test must fail if a new one does not.

## Earlier revisions

- **Custom methods and `capabilities.extensions`: 2026-07-28 and later only.** The 2025-11-25 schema
  has no `extensions` field, and Tasks already works this way here. In a session a custom method
  gets `-32601`.
- **Middleware: every revision.** Applications will use it for auditing and policy. If sessions
  skipped it, a client could avoid the policy by choosing an older revision. In a session,
  `on_message` also sees the requests the server sends for input, as `KAMAK_MESSAGE_REQUEST`.

Two things stay outside middleware in the first version, and the documentation must say so: a
client's answers to those session requests, and session notifications that belong to no request.

## Checks

- **Unit tests:** every rule above, an out-of-memory sweep over registration and dispatch, deferred
  completion and cancellation with layers under TSan.
- **Fuzzing:** `fuzz_server` gets an extension with both method kinds and a layer that edits.
- **Conformance:** [conformance#632](https://github.com/modelcontextprotocol/conformance/pull/632)
  adds `sep-3371-server-extension-points` with 19 checks. It is open, so its contract may still
  change. `everything_server` would implement its two example extensions in part 2. The setup rules
  are not covered there, so our unit tests must cover them.
  The draft schema still declares version `2026-07-28`, so the scenario can run against today's
  server. Once it declares a new one, `kamak_protocol_version_era()` has to know it first.
- **Wire compatibility:** the golden tests must not change for a server without extensions.

## Left out

| Item | Reason |
|---|---|
| Client side: `kamak_client_notify()`, result schemas, middleware | Its own design. Requests with any method, extra capabilities and received notifications already work |
| HTTP middleware and routes | Moved to a follow-up SEP |
| Priorities, named insertion points | Optional in the SEP. Can be added later as new fields |
| Middleware that waits for I/O | `on_request` returning `KAMAK_PENDING` is an error for now, so support can be added later |
| Rebuilding Tasks on these points | The SEP itself says Tasks does not fit: it extends `subscriptions/listen` and `tools/call` |
| `Mcp-Name` for custom methods | The specification defines it for three methods only, and Skills does not mention it |

Until the client side exists, libkamak can document SEP-3371 for the server role only.

## Decisions

Made on 2026-12-19.

1. **Middleware comes later.** Part 1 is built now and part 2 after SEP-3371 is merged. Part 1 is
   small and useful alone. Part 2 touches every send path, and the conformance contract for it is
   still open.
2. **A failed setup blocks the start.** Undoing the extension and starting without it would hide the
   failure from an application that ignores the status.
3. **No custom methods in 2025-11-25 sessions.** They would need a capability field which that
   revision does not define.
4. **Extension points ship in a 0.x release before 1.0,** so the API can still change before the
   freeze.
