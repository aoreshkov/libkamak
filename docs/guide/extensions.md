# Extensions

An MCP extension adds capabilities and methods of its own to the protocol.
libkamak implements one, [Tasks](tasks.md). This chapter shows how to add
others to a server: official ones that libkamak does not include, or your own.

Extensions are negotiated in each request, so they exist in the stateless
revision (2026-07-28) only. A session of an earlier revision neither sees an
extension declared nor reaches its methods.

## An extension package

A package is one function that the application calls before
`kamak_server_start()`. It fills in a `kamak_extension_def` and registers the
extension's methods from the `setup` callback:

```c
typedef struct catalog catalog; /* the application's index */
size_t catalog_count(const catalog *c, kamak_str query);

static kamak_status search(kamak_call *call, void *user)
{
    kamak_str query;
    kamak_status st = kamak_json_get_string(
        kamak_json_obj_get(kamak_call_params(call), KAMAK_STR("query")), &query);
    if (st != KAMAK_OK) {
        return st; /* not reached: the schema requires a string */
    }
    kamak_json_builder *b = kamak_call_builder(call);
    int64_t hits = (int64_t)catalog_count(user, query);
    return kamak_call_set_result_field(call, KAMAK_STR("hits"), kamak_json_mut_int64(b, hits));
}

static kamak_status search_setup(kamak_server *srv, void *user)
{
    kamak_method_def m = KAMAK_METHOD_DEF_INIT;
    m.kind = KAMAK_METHOD_REQUEST;
    m.name = KAMAK_STR("com.example/search");
    m.extension = KAMAK_STR("com.example/search");
    m.params_schema = KAMAK_STR("{\"type\":\"object\",\"required\":[\"query\"],"
                                "\"properties\":{\"query\":{\"type\":\"string\"}}}");
    m.require_client = true; /* -32021 for a client that did not declare the extension */
    m.fn = search;
    m.user = user;
    return kamak_server_add_method(srv, &m);
}

kamak_status example_search_install(kamak_server *srv, catalog *index);

kamak_status example_search_install(kamak_server *srv, catalog *index)
{
    kamak_extension_def x = KAMAK_EXTENSION_DEF_INIT;
    x.id = KAMAK_STR("com.example/search");
    x.settings = KAMAK_STR("{\"maxResults\":100}"); /* sent to clients by server/discover */
    x.needs = KAMAK_FEATURE_RESOURCES;
    x.setup = search_setup;
    x.user = index;
    return kamak_server_add_extension(srv, &x);
}
```

The id is a reversed domain of yours, a slash and a name. Method names are
usually built the same way, but need not be: any name the protocol does not
use is accepted. An application that needs a method without an extension
leaves `extension` empty.

## What can go wrong at registration

- **Dependencies** (`needs` for features of the server, `depends_on` for other
  extensions) are checked by `kamak_server_start()`, so the order in which
  things are added does not matter. If one is missing, the start fails with
  `KAMAK_ERR_NOT_FOUND`. Add what is missing and start again.
- **A setup that fails** makes `kamak_server_add_extension()` return its
  status, and the server cannot be started any more. It never runs with half
  an extension.
- **A name that is taken**, by another registration or by the protocol, gives
  `KAMAK_ERR_DUPLICATE_KEY`.

Set `on_warning` in `kamak_server_options` to learn which extension and which
requirement a failure is about:

```c
static void log_warning(void *user, kamak_str message)
{
    (void)user;
    fprintf(stderr, "server: %.*s\n", (int)message.len, message.ptr);
}

static void report_warnings(kamak_server_options *o)
{
    o->on_warning = log_warning;
}
```

After the start, extensions and methods are fixed. Tools, resources and
prompts that an extension adds can still change.

## Handling a custom request

The handler gets a `kamak_call` of kind `KAMAK_CALL_CUSTOM`. Progress,
cancellation, deferring with `KAMAK_PENDING`, `kamak_call_fail()` and the
caller's identity work as they do for a tool (see [Servers](server.md)).

The result is an object. Build it member by member with
`kamak_call_set_result_field()`, or at once with `kamak_call_set_result()`.
The engine adds `resultType` and `serverInfo`. `kamak_call_set_cache()` adds
`ttlMs` and `cacheScope`, for methods whose results can be cached.

With schemas in the method's definition, params that do not match are answered
with `-32602` before the handler runs, and a result that does not match is
replaced by `-32603` and reported to `on_warning`. `_meta` and `resultType`
are left out of both checks.

A custom request cannot ask the client for input: the protocol allows
`KAMAK_INPUT_REQUIRED` for tools, resources and prompts only.

## Notifications

Register a notification with kind `KAMAK_METHOD_NOTIFICATION`. With a handler
it can be received; without one it is only sent.

`kamak_call_notify()` sends one on the stream of the request being handled.
That may be a request of the extension or a core one, such as a tool call:

```c
static kamak_status add_hit_notification(kamak_server *srv)
{
    kamak_method_def m = KAMAK_METHOD_DEF_INIT;
    m.kind = KAMAK_METHOD_NOTIFICATION;
    m.name = KAMAK_STR("com.example/hit");
    m.extension = KAMAK_STR("com.example/search");
    return kamak_server_add_method(srv, &m);
}

static kamak_status announce_hit(kamak_call *call)
{
    if (kamak_call_client_extension(call, KAMAK_STR("com.example/search")) == NULL) {
        return KAMAK_OK; /* this client would not understand it */
    }
    return kamak_call_notify(call, KAMAK_STR("com.example/hit"), KAMAK_STR("{\"n\":1}"));
}
```

The protocol has no channel for notifications outside a request. An extension
that needs one defines a request for it: its handler defers, sends
notifications for as long as the client listens, and completes the call once
`kamak_call_is_cancelled()` is true. Such a stream does not use more memory
the longer it runs.

Nothing is ever sent back for a notification that is received. One whose
params do not match the schema is dropped. Clients need not send their
version, capabilities or name with it, so those may be missing in the call.

## The client's side

A [client](client.md) needs no registration. It declares the extensions it
supports in `extra_capabilities`, starts requests of any method with
`kamak_client_request_start()`, and receives notifications in
`on_notification`:

```c
static void declare_search(kamak_client_options *o)
{
    o->extra_capabilities = KAMAK_STR("{\"extensions\":{\"com.example/search\":{}}}");
}

static kamak_status start_search(kamak_client *client, kamak_client_request **out)
{
    return kamak_client_request_start(client, KAMAK_STR("com.example/search"),
                                      KAMAK_STR("{\"query\":\"hat\"}"), NULL, out);
}
```

## SEP-3371

[SEP-3371](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/3371)
asks MCP SDKs for three extension points. libkamak has two of them, for
servers: extension registration and custom methods. Middleware around
messages, and the client's side of the proposal, are not there yet, so
libkamak does not claim to implement the SEP. The
[design](../design/extension-points.md) has the details.
