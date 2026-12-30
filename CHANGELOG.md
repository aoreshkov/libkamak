# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/2.0.0/), and this project
follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html) as described in
[VERSIONING.md](VERSIONING.md). Before 1.0, any minor release may break the API or ABI.

## [Unreleased]

### Fixed

- The HTTP client reports `KAMAK_ERR_NO_MEMORY`, not `KAMAK_ERR_IO`, when memory runs out while it
  takes in a JSON response.

## [0.4.0] - 2026-12-29

Settles the API ahead of 1.0. This release breaks source and binary compatibility: programs must be
rebuilt, and the SONAME becomes `libkamak.so.0.4`. The compiler finds every change that code needs,
except those marked **not found by the compiler**.

### Migrating from 0.3.0

| 0.3.0 | Now |
|---|---|
| `kamak_json_error err;` | `kamak_json_error err = KAMAK_JSON_ERROR_INIT;` (**not found by the compiler**) |
| a `kamak_json_limits` member set to 0, to allow nothing | 0 is the default; the smallest limit is 1 (**not found by the compiler**) |
| reading a default from `KAMAK_JSON_LIMITS_INIT` or `KAMAK_SERVER_OPTIONS_INIT` | such members are 0 now; write the value you need (**not found by the compiler**) |
| `kamak_sink sink = {send, done, ctx};` | `kamak_sink sink = KAMAK_SINK_INIT;`, then set the members |
| `kamak_http_responder res = {start, write, end, ctx};` | `kamak_http_responder res = KAMAK_HTTP_RESPONDER_INIT;`, then set the members |
| `kamak_memory_transport_create(srv, true, &tr)` | set `http` in a `kamak_memory_transport_options` and pass its address |
| `kamak_memory_transport_create(srv, false, &tr)` | `kamak_memory_transport_create(srv, NULL, &tr)` |
| `kamak_json_mut_parse(b, text)` | `kamak_json_mut_parse(b, text, NULL)` |
| `kamak_json_mut_parse_ex(b, text, limits)` | `kamak_json_mut_parse(b, text, limits)` |
| `kamak_http_options`, `KAMAK_HTTP_OPTIONS_INIT` | `kamak_http_endpoint_options`, `KAMAK_HTTP_ENDPOINT_OPTIONS_INIT` |
| `kamak_http_callbacks`, `KAMAK_HTTP_CALLBACKS_INIT` | `kamak_http_transfer_callbacks`, `KAMAK_HTTP_TRANSFER_CALLBACKS_INIT` |
| a client transport of your own with other bits than `KAMAK_CLIENT_TRANSPORT_HTTP` in `flags` | clear them (**not found by the compiler**) |
| `kamak_client_wait(rq);`, with the status ignored | check the status (GCC warns even about a call cast to `void`) |
| `kamak_arena` and its functions | no replacement: use an allocator of your own |

### Added

- `KAMAK_SINK_INIT`, `KAMAK_HTTP_RESPONDER_INIT` and `KAMAK_JSON_ERROR_INIT`.
- `kamak_protocol_era`, the type that `kamak_protocol_version_era()` now returns:
  `KAMAK_PROTOCOL_ERA_STATELESS`, `KAMAK_PROTOCOL_ERA_SESSION` or `KAMAK_PROTOCOL_ERA_UNKNOWN`. The
  values are still 1, 0 and -1.
- An experimental category in [VERSIONING.md](VERSIONING.md#experimental-api), for API that a minor
  release may still change after 1.0. Server extensions with custom methods, and the Tasks
  extension, are in it and marked in the headers.
- The ABI check fails on a new struct member that lies in the padding of the previous release's
  struct, where an older program leaves garbage.

### Changed

- **Breaking:** `kamak_sink`, `kamak_http_responder`, `kamak_client_message` and `kamak_json_error` begin
  with `struct_size`, so that they can grow after 1.0. A sink or responder with a wrong
  `struct_size` is refused as option structs are; `kamak_session_set_sink()` treats such a sink as
  NULL. The library sets the `struct_size` of a `kamak_client_message`.
- **Breaking:** functions that take a `kamak_json_error` fail with `KAMAK_ERR_INVALID_ARGUMENT` if its
  `struct_size` is too small, for example 0, and do not write to it. One that was never initialized
  holds a random value there and may or may not be refused.
- **Breaking:** in `kamak_json_limits`, 0 selects the default of a limit. It allowed nothing before.
- **Breaking:** `KAMAK_JSON_LIMITS_INIT` and `KAMAK_SERVER_OPTIONS_INIT` leave the limits and
  sizes at 0, which the library replaces with its defaults, instead of compiling the values into the
  application. The defaults are the same. Code that reads or scales a default from such a struct now
  finds 0.
- **Breaking:** `kamak_memory_transport_create()` takes a `kamak_memory_transport_options`, or NULL,
  instead of a `bool`.
- **Breaking:** `kamak_json_mut_parse()` takes the limits as a third argument and replaces
  `kamak_json_mut_parse_ex()`.
- **Breaking:** `kamak_http_options` is now `kamak_http_endpoint_options`, and `kamak_http_callbacks` is
  `kamak_http_transfer_callbacks`, with their `*_INIT` macros.
- **Breaking:** `kamak_client_create()` refuses a transport with unknown bits in `flags`, with
  `KAMAK_ERR_UNSUPPORTED`, so that a later release can add flags. They were ignored before.
- `kamak_client_wait()` is marked `KAMAK_NODISCARD`, like the other functions that can fail:
  ignoring its status gives a compiler warning.

### Removed

- **Breaking:** `kamak_arena` and its functions, which no other public function used.

## [0.3.0] - 2026-12-29

Lets servers add extensions and methods of their own, and fixes many defects in the transports, the
client, the OAuth client and the schema validator. The MCP protocol revisions supported are the
same as in 0.2.0. As in every minor release before 1.0, the SONAME changes, to `libkamak.so.0.3`,
and the CMake package accepts only 0.3 requests (`find_package(kamak 0.3)`): programs built against
0.2.0 must be rebuilt. Code written for 0.2.0 compiles unchanged, but some calls that succeeded now
return an error, such as `kamak_oauth_client_create()` for some values of `client_metadata_url`:
see "Changed", and "Fixed" for input that is checked more strictly.

### Added

- Servers can be extended with extensions and methods of their own, for the stateless revisions.
  `kamak_server_add_extension()` declares an extension in `capabilities.extensions` and runs its
  setup; what it depends on is checked by `kamak_server_start()`. `kamak_server_add_method()`
  registers a custom request or notification, with optional JSON Schemas for params and result.
  Handlers use the new `kamak_call_set_result()`, `kamak_call_notify()`,
  `kamak_call_client_extension()` and `kamak_call_require_extension()`, and the call kinds
  `KAMAK_CALL_CUSTOM` and `KAMAK_CALL_NOTIFICATION`. These are two of the three extension points of
  SEP-3371; middleware is not included. See the [guide](docs/guide/extensions.md).
- `kamak_server_options.on_warning`: diagnostics about extensions that cannot run and custom
  results that do not match their schema.
- A vcpkg port and a Conan recipe in `packaging/`, to be used from a clone; see
  [PACKAGING.md](docs/PACKAGING.md#vcpkg-and-conan).
- `kamak_oauth_credentials.client_secret_expires_at`: when a dynamically registered client secret
  expires, reported to `save_registration` and given back with it.

### Changed

- `kamak_oauth_client_create()` checks `client_metadata_url` against the rules for Client
  Identifier URLs in draft-ietf-oauth-client-id-metadata-document-03, which the draft of the next
  MCP revision requires. `http` to a loopback host, a URL without a path or with the path `/`, and
  `.` or `..` path segments now give `KAMAK_ERR_INVALID_ARGUMENT`; they were accepted before.
- `kamak_oauth_client_create()` refuses a `client_name` or `redirect_uri` that is not UTF-8.
- `kamak_client_input_respond()` returns `KAMAK_ERR_CANCELLED` for a request that the server has
  cancelled; it returned `KAMAK_OK` and dropped the answer.
- A session gets notifications from the server only once its handshake has ended: after
  `notifications/initialized`, or any request other than `ping`.
- `kamak_protocol_version_era()` knows `2024-11-05`. Servers still refuse that revision.
- `kamak_json_write()` sets its output to NULL whenever it fails.
- The licences of Monocypher and of the bundled yyjson are installed with the library's own.

### Fixed

- A malformed response (such as a `result` that is not an object) now ends the client request it
  answers with `KAMAK_ERR_PROTOCOL`, as documented. The request stayed in flight until its timeout,
  or forever without one.
- `kamak_call_progress()`, `kamak_call_log()` and `kamak_call_log_text()` no longer keep the memory
  of each message until the call ends, and a value passed to `kamak_call_log()` stays usable.
- URI templates: `{.var}` matches values that contain dots, a non-ASCII literal matches the
  percent-encoded form that RFC 6570 expansion produces, the prefix modifier counts characters
  rather than percent-encoded bytes and applies to `{?var:n}` and `{&var:n}` too, and the matching
  budget covers the search for query names.
- JSON: attaching a builder value that is already part of a tree now fails with
  `KAMAK_ERR_INVALID_ARGUMENT` instead of corrupting the tree, `kamak_json_error.offset` is set for
  invalid UTF-8, duplicate keys and limits, and the search for duplicate keys no longer depends on
  the platform's `qsort()`.
- JSON Schema: `multipleOf` goes by the decimal values (`0.3` is a multiple of `0.1`), and keywords
  that were ignored on request no longer make `not`, `oneOf`, `if` or `contains` reject a value.
  `max_steps` counts comparisons with `enum` and `const` and the work for `uniqueItems`, a report no
  longer serializes the whole value, a schema may have at most 32768 subschemas, and compiling many
  anchors is no longer quadratic. Compile errors keep the place when the quoted name is long.
- JSON Schema: `max_steps` also counts the length of member names and of strings that are compared,
  `enum` values of another type, and reports of violations below long names. Compiling fails with
  `KAMAK_ERR_LIMIT_EXCEEDED` when a schema's `$ref`s take too much work to resolve. Places in the
  messages of the client and the server are cut to 256 bytes.
- The client's `on_warning` may call into the client, such as to list the tools again, while a
  tools list or a tool result is processed; that could use freed memory. A server that answers a
  request twice can no longer replace a result in use. The warnings about a tools list are now
  reported after all of it is processed.
- `kamak_call_protocol_version()` pointed to freed memory in a custom notification that was
  deferred over HTTP.
- `kamak_arena_create()` with a cap at or below the block size made an arena that refused every
  allocation.
- An SSE event with exactly the maximum size is accepted.
- Servers answer every request when memory runs out, with its id wherever the id could be read.
- Cancelling the same request of a session from two threads at once could end it twice.
- Over HTTP, custom notifications need the same matching headers as requests. A `Mcp-Param-*`
  header without a value in the body is refused, and one is required for an integer written as
  `42.0` but not for an integer beyond 2^53, which clients cannot mirror.
- The protocol version of a request is checked before its method, a server with only session-based
  revisions answers stateless requests with `-32601`, and a batch gets no answer for what is not a
  request.
- Sessions of earlier revisions no longer see an `outputSchema` or `structuredContent` that is not
  an object, which those revisions do not allow.
- A handler that went on without a capability after `kamak_call_require()` failed had its result
  replaced by the error.
- Subscriptions are limited to 1024 for each connection, and the URIs a session watches to 1 MiB.
  A subscription whose acknowledgement could not be sent for lack of memory gets an error, and
  `kamak_server_notify_list_changed()` and `kamak_server_notify_resource_updated()` report
  `KAMAK_ERR_NO_MEMORY`.
- Tasks: `tasks/update` with more `inputResponses` than the server can have asked for is refused,
  answers are copied and `now_ms_fn` is called without a lock held, and keys with a NUL character
  are told apart.
- HTTP server: responses to HEAD have no body and those with status 204 no `Content-Length`,
  several `Accept` lines count as one list, the answer to a request that cannot be parsed is no
  longer lost to a connection reset, and pipelined requests are not copied over and over.
- HTTP sessions: a session or a disconnected stream could be ended too early by a race with its
  use, and a resume could in theory be given the stream of another principal.
- Stream resumption (`sse_replay_bytes`): a deferred request and the session's GET stream can be
  resumed from the start, resuming a cancelled request ends the response, `end` runs also if
  `start` fails, and the number of disconnected streams is limited.
- HTTP client: cancelling a request from the `authorize` callback of its own authorization no longer
  uses freed memory. An `http` URL on a loopback host is reached directly, not through the proxy of
  the environment (`http_proxy`); `configure` can still set one.
- HTTP client sessions: a session id of any length is kept, and a late 404 for an earlier session,
  or for a notification, no longer ends the current one.
- HTTP client streams: a server may have the client poll for a response as often as it needs, a
  session stream that ends at once is not reopened in a tight loop, one that cannot be started is
  tried again, a stream left open after its response is closed, and answers the server does not
  acknowledge are limited to 64 at once and 30 s.
- OAuth client: a restored refresh token is used also when the client is identified by its metadata
  document, and a metadata request that fails for a moment no longer asks the user to authorize. A
  registration whose secret expired, or that the server no longer knows, is replaced; one that is
  unusable or malformed is refused before the user is asked; and at most 16 of those made for
  servers no longer in use are kept. An error in the redirect counts only with the right `state`
  and `iss`, `KAMAK_ERR_NO_MEMORY` is reported as such, and `http` requests to a loopback host do
  not use the environment's proxy.
- Client requests: `on_warning` may cancel or free the request it is about, a starter that refuses
  its arguments sets the request to NULL, running out of memory is not reported as
  `KAMAK_ERR_INVALID_ARGUMENT`, and a response with an id that is not the client's ends nothing.
- Client sessions: an answer to a request from an expired session is no longer sent into the new
  one, at most `max_input_requests` requests from the server wait for the application at once, and
  an empty answer is refused.
- Input requests that need a capability the client did not declare (URL mode, sampling with tools)
  no longer reach the application.
- The client's memory of listed tools stays bounded, and a new first page of `tools/list` has the
  other pages fetched again, so that the checks of their tools are not lost.
- Followed tasks: each input request is asked for once, polls are at least 100 ms apart, and a
  `tasks/cancel` that gets no answer ends.
- The errors `-32020` and `-32021` no longer make a client fall back to `initialize`.
- stdio client: waiting for a second request from a callback finds an answer that was read already
  (it could wait for ever), and long lines and queues are no longer scanned or moved over and over.
  On Windows, a callback that polls no longer leaves two reads in one buffer, and a program name
  that ends in a dot or a space is refused, as it could hide a batch file. On macOS, a program path
  relative to `cwd` works.
- In-memory transport: a callback may wait for a request whose answer is queued, nothing arrives
  for a cancelled request, and a response lost for lack of memory is reported.
- `kamak_oauth_open_browser()` could run an `xdg-open` in the current directory when `PATH` has an
  empty entry, and the loopback helper refused every redirect on port 80.
- Resource servers refuse URLs with an invalid port in their configuration, and `operation_scopes`
  gets a name only for tools, prompts and resources, as documented.
- Documentation: the headers say how long an allocator, a removed handler's `user`, a server with
  connections and sessions, and a server whose requests just ended must stay alive. The deployment
  guide covers the authorization metadata path, `GET` and `DELETE`, and routing of sessions, and
  several samples in the guide are corrected, among them one that made every resource publicly
  cacheable.
- Examples: `http_client` works with servers of earlier revisions again, and `http_server` refuses
  unknown or incomplete options rather than start without authorization.
- HTTP client and `kamak_http_agent`: a connection closed by the server cannot raise SIGPIPE, and
  sockets above `FD_SETSIZE` no longer stall an external event loop with libcurl before 8.11.
- HTTP server: a synchronous handler sees `kamak_call_is_cancelled()` when its client disconnects, and
  when `drain_timeout_ms` has passed on stop. Before, only deferred handlers did, and stopping
  waited for a handler that polls for its cancellation.
- Stream resumption: a response that was written but not received can be resumed, until the client
  names its last event. A response whose write fails is ended.
- HTTP sessions: the idle time counts from the end of the last request. A session could expire right
  after a request that took longer than `session_idle_timeout_ms`.
- Tasks: a handler sees `kamak_call_is_cancelled()` once its task has outlived its TTL, also when no
  other task request arrives.
- Client: a 404 for an earlier session no longer ends a request when the new session is already
  up, and a server that asks for input in answer to `tasks/get` fails the call instead of going
  round without a limit.
- HTTP client with OAuth: a 401 or 403 is also handled when it answers the GET that resumes a
  stream or opens an HTTP+SSE stream, and requests refused at the same time for different scopes
  each get their step-up authorization.
- HTTP agent: `idle_timeout_ms` no longer ends a transfer whose data has arrived when the agent is
  polled late.
- stdio: `kamak_stdio_serve()` works with non-blocking streams. On Windows, the client survives the
  end of the thread that polled it last.
- JSON Schema: with an ignored keyword in `if`, the properties and items that `then` and `else`
  evaluate both count for `unevaluatedProperties` and `unevaluatedItems`.
- CMake: a project that adds libkamak with `add_subdirectory()` keeps its own build type.
- CMake: hardening flags are no longer dropped without a word when the compiler warns about the
  user's own `CFLAGS`, as Clang does about `-fuse-ld=lld`. A compiler that refuses
  `-fstack-protector-strong` gives a warning.
- HTTP sessions: a new session makes room only at the cost of its own principal's sessions, a
  resume never skips an event that was lost, and `kamak_http_server_run()` waits for calls of
  `kamak_http_server_stop()` that are under way.
- HTTP client: resumptions are paced by the server's `retry` time also after a message, an exchange
  that cannot be resumed or authorized ends the requests that wait for it, and running out of memory
  is reported as such.
- stdio client: what the server still writes while it exits is read, and a line of exactly
  `max_line_bytes` is accepted also when its CRLF arrives in two parts.
- `kamak_stdio_serve()` refuses a server that is not started before it reads any input. The stdio
  and in-memory transports pass on the status of a session that failed.
- OAuth loopback helper: a browser can read the answer to a request that was refused, and a
  cancellation no longer reaches a later wait.
- Resource servers accept a documentation URL with a query and a fragment.
- Servers report messages lost for lack of memory: an input request fails its call, a subscription
  ends, and the notify functions return `KAMAK_ERR_NO_MEMORY`. A session becomes active only when
  the response to its `initialize` could be built.
- Integers beyond the range of `int64_t` count exactly when a `requestState` is bound to the
  arguments of its call.
- JSON Schema: `anyOf` and `contains` no longer refuse a value for certain when one of their
  matches is uncertain.
- Examples: on Windows, `stdio_client` takes arguments outside the ANSI code page, and
  `http_stream` writes a body unchanged.
- Documentation: `random_fn` and `now_ms_fn` must be thread-safe, the arguments of the client's
  callbacks last only for the call, and custom notifications can be refused over HTTP. The threat
  model covers the HTTP agent and the optional validation of tool arguments.

## [0.2.0] - 2026-12-15

Adds streaming HTTP requests to any server, a parser for JSON that arrives in pieces, and a JSON
Schema validator that the server and the client can use for tool arguments and results. The MCP
protocol revisions supported are the same as in 0.1.0. As in every minor release before 1.0, the
SONAME changes, to `libkamak.so.0.2`, and the CMake package accepts only 0.2 requests
(`find_package(kamak 0.2)`): programs built against 0.1.0 must be rebuilt. Code written for 0.1.0
compiles unchanged; "Changed" lists the behaviour that differs.

### Added

- An OSS-Fuzz build ([fuzz/oss-fuzz/](fuzz/oss-fuzz/README.md)) and the build option
  `KAMAK_FUZZ_ENGINE=external`, which builds the fuzz targets with the environment's flags and
  links the fuzzing engine given in `KAMAK_FUZZ_LINK_FLAGS`.
- `kamak_json_mut_raw()`: a builder value written as exactly the JSON text given, whitespace and
  escapes included, for passing JSON received from elsewhere on byte for byte. The text is checked
  like `kamak_json_parse()` under the limits given. A raw value can be placed in a container but
  not read into or added to.
- `kamak_json_mut_parse_ex()`: `kamak_json_mut_parse()` with explicit `kamak_json_limits`.
- `json.h` now states the output rules of `kamak_json_write()` and `kamak_json_mut_write()` (member
  order, number form, escaping), and they hold in every release.
- `kamak/sse.h`: the incremental parser for server-sent events that the HTTP transports use, now
  public. `kamak_sse_feed()` takes a stream in pieces of any size and passes each event's type,
  data and last event ID to a callback; `kamak_sse_last_event_id()`, `kamak_sse_retry_ms()` and
  `kamak_sse_reset()` support reconnecting. See the [guide](docs/guide/sse.md).
- `kamak/http_agent.h`: streaming HTTP requests to any server, on libcurl's multi interface and
  without threads. An agent runs many transfers at once, driven by `kamak_http_agent_poll()` or
  from an external event loop through `kamak_http_agent_poll_fds()`; each transfer reports its
  status and headers, then its body as bytes or as server-sent events, then its end, and can be
  cancelled at any time. Connect, idle and total timeouts and size limits bound it; it does not
  retry or follow redirects. See the [guide](docs/guide/http-requests.md) and the
  [`http_stream`](examples/http_stream/main.c) example.
- `kamak_json_partial`: collects one JSON value that arrives in pieces, such as tool-call arguments
  streamed as fragments. After each piece it says whether the text so far is empty, the start of a
  value, a complete value, or can no longer become one (with the offset and the reason). It checks
  syntax, UTF-8 and the `kamak_json_limits` as the bytes arrive, keeps the whole text for error
  reports, parses the finished value with `kamak_json_parse()`, and gives a best-effort snapshot of
  an unfinished value, with open strings and containers closed. See the
  [guide](docs/guide/json.md#values-that-arrive-in-pieces).
- `kamak/schema.h`: a JSON Schema (draft 2020-12) validator, for tool `inputSchema` and
  `outputSchema` among others. `kamak_schema_compile()` checks a schema once and
  `kamak_schema_validate()` reports each violation with a JSON Pointer to it. Every keyword is
  implemented except `pattern`, `patternProperties`, `$dynamicRef` and embedded schema resources;
  by default, a schema that uses one does not compile, and `KAMAK_SCHEMA_UNKNOWN_IGNORE` skips them
  for schemas written by others. References stay within the schema; numbers compare exactly;
  `format` is checked on request (`date-time`, `uri`, `uri-template`, `byte`); `max_depth` and
  `max_steps` bound the work. It passes the official JSON Schema Test Suite for the keywords it
  implements. New status `KAMAK_ERR_SCHEMA_VIOLATION`. See the [guide](docs/guide/schema.md).
- `kamak_server_options.validate_tool_arguments`: the server checks the arguments of each
  `tools/call` against the tool's `input_schema` before the handler runs, and answers arguments
  that do not match with a tool error (`isError`) that lists the problems. Tool schemas are then
  compiled when the tool is added, and one that does not compile fails `kamak_server_add_tool()`;
  `tool_schema_options` sets how they are compiled. The everything_server example turns it on.
- `kamak_client_options.validate_structured_content`: the client compiles the output schemas of
  the tools it lists and checks the `structuredContent` of their `tools/call` results. A result
  that does not match ends the request with `KAMAK_ERR_SCHEMA_VIOLATION`, the result stays
  readable, and `on_warning` gets each violation. Output schemas are compiled with unknown keywords
  ignored, unless `output_schema_options` says otherwise; one that does not compile is reported and
  its tool's results are not checked. The everything_client example turns it on.

### Changed

- The stdio transports and the HTTP server's SSE events write each CR or LF byte of a message as a
  space, so a raw value holding newlines between its tokens keeps the message on one line. The
  stdio client transport no longer refuses such a message with `KAMAK_ERR_INVALID_ARGUMENT`.
- `kamak_poll_fd`, the `KAMAK_POLL_*` flags and `kamak_header` are now declared in `kamak/core.h`,
  so that `kamak/http_agent.h` does not need the MCP headers. `kamak/client.h` and
  `kamak/protocol.h` include it, so code that uses them compiles as before.
- The Streamable HTTP client transport (`kamak/http_client.h`) now runs its requests on an HTTP
  agent (`kamak/http_agent.h`), so the library has one libcurl code path. Two limits follow from
  it: a header name in `kamak_http_client_options.headers` must be an HTTP token (creating the
  transport fails with `KAMAK_ERR_INVALID_ARGUMENT` otherwise), and a response whose header block
  exceeds 128 KiB or 1024 fields fails its request with `KAMAK_ERR_LIMIT_EXCEEDED`.
- A `retry` field above 86400000 ms (a day) now counts as a day. Before, some such values (from
  86400001 to about 864000000) were taken as sent and larger ones were ignored.

## [0.1.0] - 2026-12-13

The first release. It supports the MCP protocol revisions `2026-07-28` and `2025-11-25`.

### Changed

Migration notes for code written against earlier snapshots of `main`:

- The project is renamed from libmcp to libkamak. Every public name moves: the prefixes `mcp_` and
  `MCP_` become `kamak_` and `KAMAK_`, the headers `<mcp/...>` become `<kamak/...>` (the umbrella
  header `mcp/mcp.h` is now `kamak/kamak.h`), the CMake package and target `mcp`/`mcp::mcp` become
  `kamak`/`kamak::kamak`, the pkg-config module `mcp` becomes `kamak`, the library file `libmcp`
  becomes `libkamak`, and the CMake options `MCP_*` become `KAMAK_*`. The protocol's own names
  (`Mcp-Session-Id`, `MCP-Protocol-Version` and the like) do not change.
- The JSON-RPC error body of an HTTP-level refusal (404 unknown session, 406, 415, 413, ...) has no
  `"id"` member instead of `"id": null`: both supported schemas allow the id to be left out of
  an error response, and neither allows null. The client accepts either form, and fails the
  request of that exchange with the error.
- A malformed message that looks like a response (no `method`, but a `result` or `error`) is
  dropped without an answer, instead of getting an Invalid Request error with its id.
- `kamak_http_client_options.ca_file` is copied at create, like `url`.
- The HTTP client reopens the session's GET stream after any failure except 405, waiting from
  1 s up to 30 s between tries, and after a 404 on that stream keeps the session id, so the next
  request starts a new session.
- `kamak_client_destroy` may be called from a callback of the client or of its requests. No callback
  runs after that, and the transport is destroyed when the outermost call into the client returns.
  After `kamak_client_request_free`, none of the request's callbacks runs, including those of a
  `server/discover` that the client still uses as its era probe.
- The client answers at most `kamak_client_options.max_input_requests` input requests in one round
  (a new member, default 16 as on the server). A round with more fails with
  `KAMAK_ERR_LIMIT_EXCEEDED`, before any callback. An `input_required` result in a legacy-era session
  fails with `KAMAK_ERR_PROTOCOL`.
- A `subscriptions/listen` that the server ends with `notifications/cancelled` completes with
  `KAMAK_ERR_CANCELLED`.
- `kamak_client_input_respond` returns `KAMAK_ERR_INVALID_ARGUMENT` for malformed JSON in answer to a
  legacy-era server request too, and leaves the handle usable.
- The client does not cache a response to a request sent before a notification that the result
  changed, and applies its own `limits`, not the default ones, wherever it reads a result again.
- `kamak_client_create` refuses a transport whose `struct_size` ends before `ctx`.
- `kamak_client_wait` returns `KAMAK_PENDING`, with the request still in flight, when the request can
  only go on once the application answers an input request it holds. It used to block until the
  request's timeout, or forever without one. Answer the input request, then wait again.
- A caller that reaches the task limit gets the place of its oldest cancelled task whose handler
  has returned, so `tasks/get` may answer "Task not found" for that one before its TTL has passed.
- The engine holds no lock while it sends a notification, so a sink that blocks, such as a full
  stdout pipe, holds up only the thread that sends, where other threads used to wait busily for
  it. Replacing or destroying a session's sink still waits for calls of it. The sink of a session
  or of a `subscriptions/listen` request may now be called from several threads at once. Ending a
  subscription while a thread is sending on it returns at once; that thread then sends the final
  response and calls `done`.
- Sessions of 2025-03-26 take JSON-RPC batches, as that revision requires, on both sides. The
  server answers one with a single array, so `kamak_sink.send` may get an array in such a session.
  A batch holds at most 100 messages. `kamak_auth_resource_options.operation_scopes` is called for
  each of them.
- A client whose server answers `initialize` with a protocol version the client does not support
  fails every later request with `KAMAK_ERR_UNSUPPORTED`, instead of starting a new handshake on the
  same connection. Destroy the client to disconnect.
- The built-in HTTP server listens on every address `kamak_http_server_options.host` resolves to
  (both `127.0.0.1` and `::1` for `"localhost"`), all on one port; it used to take the first one
  only. If the port is taken on one of them, create fails with `KAMAK_ERR_IO`. `"::"` takes IPv4
  connections too on every OS that can. A new connection has `header_timeout_ms`, not
  `idle_timeout_ms`, to send its first request.
- When the HTTP session table is full, a new session ends the least recently used idle session of
  the same principal, if it has one, before anyone else's.
- The SSE parser skips a leading byte order mark also when it arrives in pieces.
- `kamak_server_options.limits` and `kamak_client_options.limits` are now `const kamak_json_limits *`,
  and `kamak_http_server_options.http` is `const kamak_http_options *`. NULL means the defaults, and
  create copies the struct. Instead of `o.limits.max_depth = 32;`, set up an `kamak_json_limits`
  with `KAMAK_JSON_LIMITS_INIT`, change it, and pass `o.limits = &lim;`. A by-value member would
  have moved the later fields of the outer struct whenever the inner struct grew. The client now
  refuses a bad `limits.struct_size` at create, as the server already did.
- The transport constructors (`kamak_memory_transport_create`, `kamak_stdio_client_transport_create`
  and `kamak_http_client_transport_create`) need `out` set to `KAMAK_CLIENT_TRANSPORT_INIT` first.
  They write only its `struct_size` bytes, so an application built against an older, shorter
  `kamak_client_transport` is never written past its end. A `struct_size` of 0 is refused with
  `KAMAK_ERR_INVALID_ARGUMENT`.
- The stdio client transport takes `read_fd` and `write_fd` only when it is created: if creating
  it fails, they stay open and the caller closes them. They may be the same descriptor, which is
  then closed once. Messages the server has not read are queued up to 32 MiB; past that, sends
  fail with `KAMAK_ERR_LIMIT_EXCEEDED`. When the server stops reading its stdin, sends fail with
  `KAMAK_ERR_IO` but its output is still read until it ends, so answers it already wrote arrive.
  On macOS such a send no longer ends the process with `SIGPIPE`.
  The `cwd` option works wherever the C library has `posix_spawn_file_actions_addchdir_np`
  (now found by the build, so also musl and FreeBSD); elsewhere it is `KAMAK_ERR_UNSUPPORTED`.
- `kamak_stdio_serve()` answers every line longer than `max_line_bytes` with -32600, also one that
  arrives whole in a single read.
- The `*_INIT` macros now work from C++11 on: in C++ they expand to a lambda that
  value-initializes the struct and sets its members, instead of designated initializers, which
  C++ has only from C++20 (and then warns about the members left out).
- API for features the 2026-07-28 specification deprecates now warns at compile time
  (`KAMAK_DEPRECATED`). This covers logging (`kamak_server_options.logging`, `kamak_call_log*`,
  `kamak_client_set_log_level`, the request options `log` and `log_level`), sampling
  (`kamak_client_options.on_sample`) and roots (`kamak_client_options.on_roots`). Struct members
  are marked in C only, because C++ compilers would warn on every copy of the struct. An
  application that must keep supporting these features defines `KAMAK_NO_DEPRECATION_WARNINGS`
  before including any libkamak header. In C, `KAMAK_SERVER_OPTIONS_INIT` now uses designated
  initializers so that it does not name the deprecated member.
- `kamak_listen_filter` starts with `struct_size`, like the other extensible structs: initialize it
  with `KAMAK_LISTEN_FILTER_INIT` instead of `{0}`. `kamak_client_listen` refuses a `struct_size` of
  0 with `KAMAK_ERR_INVALID_ARGUMENT`.
- `kamak_oauth_credentials` and `kamak_oauth_tokens` start with `struct_size`, so they can grow
  without breaking the ABI. Initialize them with `KAMAK_OAUTH_CREDENTIALS_INIT` and
  `KAMAK_OAUTH_TOKENS_INIT`. `kamak_oauth_client_options.credentials` is now an array of pointers
  (`const kamak_oauth_credentials *const *`), so that each entry carries its own size:
  `const kamak_oauth_credentials *list[] = {&k}; o.credentials = list;`. A `struct_size` of 0 is
  refused with `KAMAK_ERR_INVALID_ARGUMENT`, and one larger than the library knows with
  `KAMAK_ERR_UNSUPPORTED`. The structs passed to `save_tokens` and `save_registration` have
  `struct_size` set.
- `kamak_oauth_client_create()` refuses a `redirect_uri` that is plain `http` to a host other than
  a loopback address (`KAMAK_ERR_INVALID_ARGUMENT`): the authorization code would travel in the
  clear. `https`, loopback `http` and private-use schemes are accepted as before. The client
  reads at most 1024 entries of a metadata document's `scopes_supported` and
  `token_endpoint_auth_methods_supported`. The new `kamak_oauth_client_options.require_iss` refuses
  authorization servers that do not support the RFC 9207 `iss` parameter (off by default).
- `kamak_auth_grant_set_subject()` keeps the previous subject when it fails, as documented. The
  OAuth loopback helper wipes received requests when it closes a connection. Listening and
  accepted sockets (HTTP server, loopback helper) are created close-on-exec where the platform
  can do so atomically (`SOCK_CLOEXEC`, `accept4`, `WSA_FLAG_NO_HANDLE_INHERIT`).
- `kamak_implementation` gains `description` and `icons` (the schema's `Implementation`), which
  appear in `serverInfo` and `clientInfo`. Icons are validated like those of tools, at create.
  The struct is embedded in the server and client options, so this moves their later fields:
  rebuild against the new headers.
- `kamak_auth_resource_options.ctx` is renamed `user`, the name every other options struct uses
  for the pointer passed to its callbacks.
- `kamak_http_server_run()` runs once. Stopping closes the listener, so a second call returns
  `KAMAK_ERR_INVALID_ARGUMENT` instead of serving nothing. Create a new server to serve again.
- A session-based (2025-11-25 and earlier) session keeps the `tools`, `resources` and `prompts`
  capabilities it was told about at `initialize`: once the last item is removed, its list
  requests get an empty list, not -32601. Outside HTTP, `ping` is answered before `initialize`
  too, as the session-based lifecycle allows.

### Added

- A [threat model](docs/THREAT-MODEL.md): what libkamak trusts, the attackers it defends against
  and how, what the application must do itself, and the accepted risks.
- Each release carries an SPDX 2.3 SBOM, `libkamak-<version>.spdx.json`, attested for the source
  archive like its provenance. It lists the bundled code, the specification files the tests use and
  the optional libcurl. `scripts/release_assets.sh` creates the archive, the SBOM and `SHA256SUMS`
  reproducibly. See [docs/PACKAGING.md](docs/PACKAGING.md#release-archives).
- `ROADMAP.md`: the path to 1.0 and the SDK tiers (SEP-1730), with the status of each specification
  component. `VERSIONING.md` and `DEPENDENCY_POLICY.md` move from `docs/` to the top level, where
  the MCP SDKs keep them. `CONTRIBUTING.md` describes the triage labels and the response targets,
  and `scripts/labels.sh` creates the labels.
- `KAMAK_USE_SYSTEM_YYJSON` (default `OFF`), for distributions: builds the JSON backend against an
  installed yyjson 0.10.0 or later, found through its CMake package or pkg-config, instead of the
  bundled copy. A static library built this way names yyjson in `kamakConfig.cmake` and in
  `Requires.private` of `kamak.pc`. CI tests it with yyjson 0.10.0 and 0.13.0.
- A user guide, `docs/guide/`: getting started, servers, input requests, clients, transports,
  subscriptions, tasks, authorization, JSON, and operating libkamak. The test build compiles every C
  block of the guide with the project's warnings (`cmake/KamakGuideSnippets.cmake`).
- `kamak_client_poll_fds`: drives a client from an external event loop. It reports the descriptors
  the transport waits on (stdio: the pipes, on Windows their event handles; HTTP: libcurl's
  sockets) and the longest wait before `kamak_client_poll(client, 0)` must run, request timeouts
  and task polls included. Custom transports opt in with the new `kamak_client_transport.fds`.
- Stream resumption on the HTTP server, for sessions of 2025-03-26 to 2025-11-25:
  `kamak_http_options.sse_replay_bytes` (off by default) gives SSE events ids and keeps each response
  stream's latest events. A client that loses the connection resumes with a GET carrying
  `Last-Event-ID`: the events after it are replayed, and the stream goes on until the response.
  The request is cancelled only if no resume comes within `sse_replay_timeout_ms` (60 s by
  default). The session's GET stream is resumable too: the notifications sent while its client
  is away are kept and replayed, and a GET without `Last-Event-ID` replaces the stream. The HTTP
  client reopens that stream with `Last-Event-ID`, and without it when the server refuses the
  resumption with a 4xx.
- API reference: `doxygen docs/api/Doxyfile` builds it into `build/docs/html`. Every public
  declaration is documented, and CI fails on any Doxygen warning.
- An ABI check in CI: `scripts/abi_check.sh` compares the shared library with the latest release
  using libabigail, and fails on an incompatible change that keeps the SONAME. It also reports the
  changes against the pull request's base.
- `kamak_task_options.max_tasks_per_principal`: how many tasks one caller may have at once, within
  `max_tasks` (off by default).
- Examples: `stdio_client`, `http_server` (with OAuth bearer-token protection), `http_client`
  (with OAuth in the browser), `tasks` and `subscriptions`. The self-contained ones run as tests.
- `kamak_client_complete`: a typed starter for `completion/complete`, for a prompt or resource
  template argument with optional `context.arguments`.
- `KAMAK_RPC_URL_ELICITATION_REQUIRED` (`-32042`) and `KAMAK_NOTIFICATION_ELICITATION_COMPLETE`, for
  URL-mode elicitation on 2025-11-25 sessions.

- Core library (`kamak/core.h`, `kamak/json.h`): status codes, string slices, strict UTF-8 validation,
  injectable allocators, arenas, and a strict RFC 8259 / I-JSON facade over vendored yyjson with
  input limits.
- Server engine (`kamak/server.h`) for protocol revision 2026-07-28: `server/discover`, tools,
  resources, resource templates, prompts, completion, pagination, caching hints, progress,
  logging, cancellation, multi round-trip requests with a sealed `requestState`,
  `subscriptions/listen`, and runtime list changes. `kamak_server_create` refuses an invalid
  `limits.struct_size`. An `kamak_call_set_state` refused for size keeps the earlier state. On a
  2025-11-25 or older session, a missing client capability is answered with `-32602` (HTTP 200).
  An optional `subscribe_check` callback decides which resource URIs a caller may watch, given
  its principal and scopes: a refused `resources/subscribe` gets the same error as an unknown
  resource, and a `subscriptions/listen` filter leaves the URI out of its acknowledgement.
- Tasks extension (`io.modelcontextprotocol/tasks`, SEP-2663), server side. Set
  `kamak_server_options.tasks` (`kamak_task_options`: TTL, poll interval, task limit) to enable it,
  and mark tools with `kamak_tool_def.task_support` (forbidden, optional or required). A handler
  calls `kamak_call_create_task`: the caller gets a `CreateTaskResult` at once, the call keeps
  running, and its outcome settles the task (a tool error completes it, a protocol error fails
  it). Input requests park the task as `input_required` until `tasks/update` has answered all of
  them; wire keys stay unique for the task's lifetime. `tasks/cancel` and
  `kamak_server_cancel_tasks` cancel cooperatively. Tasks are bound to the caller's principal,
  expire after their TTL, and outlive the connection of their request. A client that did not
  declare the extension gets `-32021`; a required-task tool is refused before its handler runs.
  The 2025-11-25 `initialize` result does not advertise the extension. A `subscriptions/listen`
  with `taskIds` acknowledges the caller's own tasks and sends `notifications/tasks` for them,
  each carrying the task as `tasks/get` would return it: the current state first, then every
  change of status or status message. A tasks server offers `subscriptions/listen` even without
  list-changed or resource notifications.
- Tasks extension, client side. With `kamak_client_options.tasks` the client declares the
  extension and follows a `tools/call` answered with a task to its end. It polls `tasks/get` at
  the server's suggested interval, answers input requests through the usual callbacks and
  `tasks/update`, and completes the request with the task's result (`KAMAK_OK`), error
  (`KAMAK_ERR_RPC`) or cancellation (`KAMAK_ERR_CANCELLED`). Cancelling, freeing or timing out the
  request, or a failing input callback, sends `tasks/cancel`. The request option `on_task`
  reports status changes; `kamak_client_request_task_id` gives the id. `kamak_client_get_task`,
  `kamak_client_update_task` and `kamak_client_cancel_task` drive a task by hand; a client that
  declares the extension through `extra_capabilities` gets the `CreateTaskResult` as its result.
  The client also subscribes to each task it follows with `subscriptions/listen`. While the
  server agrees, a notification fetches the task at once and the regular polls slow down to one
  every 30 seconds as a fallback; the subscription ends with the request.
  `kamak_listen_filter.task_ids` subscribes by hand.
- stdio transport (`kamak/stdio.h`) for servers and clients. The client launches the server with
  `posix_spawnp` on POSIX, or on Windows with `CreateProcessW` in a Job Object over overlapped pipes.
  Its pipes are created close-on-exec where `pipe2` exists, so a process spawned on another thread
  cannot inherit them. A server that writes many short lines no longer slows the client down. A
  message that cannot be queued in full is not queued at all. Sockets of the built-in HTTP server
  and the OAuth loopback listener are not inherited by child processes on Windows, as on POSIX.
  Timed waits use the monotonic clock, so a wall-clock change does not stretch them.
- Streamable HTTP (`kamak/http.h`): a framework-neutral adapter and a built-in HTTP/1.1 server with
  a hardened request parser. Destroying an endpoint waits for deferred handlers of cancelled
  requests to complete. The built-in server drops a client that leaves a complete response unread
  for 5 s. A session's GET and DELETE answer 400 to a repeated or mismatched MCP-Protocol-Version,
  and transport-level error bodies carry `"id":null`.
- Client engine (`kamak/client.h`): `_meta` injection, version negotiation, multi round-trip input
  callbacks, list caching, `x-mcp-header` (with a `tools/list` refresh and one retry of
  `tools/call` after a HeaderMismatch error), subscriptions, cancellation, blocking wrappers, and
  an in-memory transport. An input handle held with `KAMAK_PENDING` stays valid until it is answered
  or failed, even if its request ends first; answering it then returns `KAMAK_ERR_CANCELLED`.
  When several requests see an expired 2025-11-25 session, they all wait for the one new session
  and are sent again. Before `initialized`, a server's `ping` is answered and other server
  requests get `-32601`. `kamak_client_create` refuses `extra_capabilities` with a NULL pointer
  and a nonzero length.
- Optional Streamable HTTP client on libcurl (`kamak/http_client.h`). When a server refuses the
  `initialize` POST with a 4xx, the client falls back to the deprecated HTTP+SSE transport of
  2024-11-05. It opens a GET stream at the URL, sends every message to the `endpoint` that the
  stream names, and reads the answers from the stream. The endpoint must have the URL's scheme,
  host, port and credentials, so a server cannot redirect the client's messages or its token.
  When the stream ends, the requests awaiting an answer fail, and the next request starts a new
  session. The client's default versions now include 2024-11-05 (`KAMAK_PROTOCOL_2024_11_05`), for
  these servers and for older stdio servers.
- Authorization for servers (`kamak/auth.h`): the Streamable HTTP endpoint can act as an OAuth 2.1
  resource server. It serves the Protected Resource Metadata document (RFC 9728) and answers
  `401`, `400` and `403 insufficient_scope` with `WWW-Authenticate` challenges. It checks tokens
  through a `verify` callback, then enforces audience, expiry, required scopes and per-operation
  scopes. Handlers get the subject from `kamak_call_principal()` and the scopes from
  `kamak_call_has_scope()`. HTTP sessions are now bound to the principal that started them, so the
  subject must be unique across the issuers `verify` accepts. A grant setter that fails leaves
  the grant unchanged. `http` resources are accepted on any `127.x.y.z` host, as in the OAuth
  client. The derived metadata URI leaves out trailing slashes of the resource path, as clients
  do, so `https://h/mcp/` serves its metadata at `/.well-known/oauth-protected-resource/mcp`.
- Authorization for clients (`kamak/oauth.h`, with libcurl): set `kamak_http_client_options.oauth`
  and the transport sends a Bearer token, authorizing when the server answers `401` or `403`.
  It discovers the Protected Resource Metadata and the authorization server metadata (RFC 9728,
  RFC 8414, OpenID Connect) and checks that both name the server and issuer exactly. It identifies
  the client by pre-registration, a Client ID Metadata Document or Dynamic Client Registration,
  and runs the authorization code grant with PKCE S256, `resource` (RFC 8707) and the RFC 9207
  `iss` check. It also handles scope step-up, refresh tokens and authorization server changes.
  Tokens go only to an `https` server, or `http` on a loopback host: creating a transport with
  `oauth` and any other `http://` URL fails. Metadata and endpoints must be `https`, and `http` on
  loopback is accepted only when the MCP server itself is on loopback. The user is asked at most
  once per request, and a token endpoint that can't be reached fails the request without asking.
  From the client's own callbacks, calls that change its state are refused, and
  `kamak_oauth_client_destroy()` takes effect when the flow returns.
  The application supplies the callback that shows the authorization URL to the user. Tokens and
  secrets are wiped when freed. A refused request fails with the new `KAMAK_ERR_UNAUTHORIZED`.
  To keep authorizations across runs, the application saves what the `save_tokens` and
  `save_registration` callbacks report and restores it with `kamak_oauth_client_set_tokens()` and
  `kamak_oauth_client_set_registration()`. libkamak writes nothing to disk itself. A restored
  refresh token is used after fetching only the issuer's metadata. Tokens are dropped, and the
  store told, when they are refused or the server names another issuer or resource.
  `kamak_oauth_credentials` has a `token_endpoint_auth_method` field, so initialize it with
  designated initializers. For native applications, `kamak_oauth_loopback` supplies the redirect
  URI and the `authorize` callback: it listens at `127.0.0.1` (RFC 8252), opens the system browser
  (`kamak_oauth_open_browser()`), and captures the redirect that carries the request's `state`. It
  works without libcurl. When every connection slot is busy, a new connection replaces a silent
  one, so another local process can't keep the browser out. When connections can't be accepted
  at all, for example because the process is out of file descriptors, the wait fails with
  `KAMAK_ERR_IO` instead of spinning until it times out.
- OpenTelemetry trace context in `_meta`:
  - Clients set `kamak_client_request_options.trace` (`traceparent`, `tracestate`, `baggage`),
    which is checked against the W3C syntax with `kamak_trace_context_valid()`.
  - Clients can also add extension members with `kamak_client_request_options.meta`. Both are
    sent in either era and on every round of a request, and are left out of the cache key.
  - Handlers read the trace context with `kamak_call_trace_context()`, which leaves out values
    that are not valid, and the whole `_meta` with `kamak_call_meta()`.
- Deprecation reporting: an `on_deprecation` hook in the server, client and OAuth client options
  reports the first use of each deprecated feature (`kamak_deprecation`). The features are roots,
  sampling and its `includeContext` values, logging, Dynamic Client Registration, and the
  HTTP+SSE transport (reported when the HTTP client falls back to it).
- Dual-era support for 2025-11-25 peers: server sessions over stdio and HTTP (`Mcp-Session-Id`,
  GET stream), input requests sent as server-to-client requests, a client era probe with
  `initialize` fallback, and SSE resumption.
- Examples: `hello_stdio_server`, `everything_server`, `everything_client`. The example servers
  refuse text that does not fit their format buffers (`-32602` "Input too long").
- Server and client conformance runs for both protocol revisions in CI, fuzz targets for every
  parser of untrusted input, and `docs/DEPLOYMENT.md` for running behind a reverse proxy. The
  server and HTTP fuzz targets also cover sessions of 2025-11-25 and older revisions.
- Installation: CMake package (`find_package(kamak)`) and a relocatable `kamak.pc` for pkg-config,
  which also resolves under a multiarch libdir such as `lib/x86_64-linux-gnu`. A static install
  links libm by name, not by a host path.

[Unreleased]: https://github.com/aoreshkov/libkamak/compare/v0.4.0...HEAD
[0.4.0]: https://github.com/aoreshkov/libkamak/releases/tag/v0.4.0
[0.3.0]: https://github.com/aoreshkov/libkamak/releases/tag/v0.3.0
[0.2.0]: https://github.com/aoreshkov/libkamak/releases/tag/v0.2.0
[0.1.0]: https://github.com/aoreshkov/libkamak/releases/tag/v0.1.0
