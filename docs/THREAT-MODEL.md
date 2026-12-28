# libkamak threat model

This document lists what libkamak defends against, what it trusts, and what it leaves to the
application that embeds it. It covers the library as built from this repository, including the
vendored yyjson and Monocypher. To report a vulnerability, see [SECURITY.md](../SECURITY.md).

The authorization module has its own, more detailed model in the brief for its independent review
([AUTH-REVIEW.md](AUTH-REVIEW.md#threat-model)). This document summarises it and does not repeat
it.

## What libkamak is

libkamak is a C17 library. An application (the *host*) links it to act as an MCP server, an MCP
client, or both. The library has no process of its own, reads no configuration files, writes
nothing to disk and prints no logs. The host decides which of these parts it uses:

| Part | Talks to | Entry points |
|---|---|---|
| Server engine | Messages from any transport | `kamak/server.h` |
| stdio server transport | The parent process, over stdin and stdout | `kamak/stdio.h` |
| HTTP adapter | Requests that the host's own HTTP server passes on | `kamak_http_endpoint_create()`, `kamak_http_handle()` |
| Built-in HTTP/1.1 server | A reverse proxy, over a socket | `kamak_http_server_create()` ([DEPLOYMENT.md](DEPLOYMENT.md)) |
| Resource server (bearer checks) | The HTTP adapter's requests | `kamak/auth.h` |
| Client engine | Messages from any transport | `kamak/client.h` |
| stdio client transport | A server process that it starts | `kamak_stdio_client_transport_create()` |
| HTTP client transport | A remote server, through libcurl | `kamak/http_client.h` |
| HTTP agent | Any HTTP server, through libcurl | `kamak/http_agent.h` |
| OAuth 2.1 client and loopback redirect helper | Authorization servers, the user's browser | `kamak/oauth.h` |

## Assets

- **The host's memory and process.** A bug in a parser that reads peer data could otherwise let a
  peer crash the host or run code in it. This is the main asset.
- **Access to the server's tools, resources and prompts.** With authorization configured, only
  callers whose token the host accepts may use them.
- **Credentials:** bearer tokens, refresh tokens, client secrets, authorization codes, PKCE
  verifiers and `state` values, the `requestState` keys.
- **Integrity of protocol state.** Sessions, `requestState` and tasks belong to the caller that
  created them.
- **Availability** of the server: its worker threads, connections and memory.

## Trust boundaries

**Trusted:**
- The host application: the options it passes, its callbacks (tool, resource and prompt handlers,
  `verify`, `subscribe_check`, the client's input callbacks) and its allocator.
- The operating system: its random number generator, clock, sockets and process creation.
- libcurl and the TLS library it uses, and the CA bundle the host selects.
- For the built-in HTTP server, the reverse proxy in front of it, which terminates TLS and limits
  connections.

**Untrusted:**
- Every byte from a peer: JSON-RPC messages on stdio, HTTP requests and their headers, HTTP
  responses, SSE streams.
- Every value inside those messages, including tool arguments, resource URIs, cursors,
  `requestState`, session ids, task ids and `Last-Event-ID`.
- Everything a server sends to a client: results, tool lists and their schemas, input requests
  (elicitation, sampling, roots), `401` and `403` challenges, Protected Resource Metadata.
- Authorization server metadata, registration and token responses, and the redirect that reaches
  the loopback helper.
- Other local processes and web pages in the user's browser, which can reach `127.0.0.1`.

The host decides how much it trusts the content of the messages, such as a tool's description or
its result. libkamak only checks that the messages are well formed and within limits. It does not
look at their meaning, so it cannot defend a language model against prompt injection in that
content.

## Attackers

| Attacker | Can | Must not be able to |
|---|---|---|
| Remote client of an HTTP server | Send any bytes to the endpoint, open many connections, replay requests | Corrupt the host's memory or crash it. Smuggle requests past the proxy. Reach a tool, resource or prompt without a token the host accepts. Use another caller's session, `requestState` or task. Inject into response headers. Exhaust memory beyond the configured limits. |
| Web page in a browser on the server's machine or network | Send cross-site requests, use DNS rebinding | Reach a server bound to loopback or listed names from a foreign `Origin` or `Host`. |
| Parent process of a stdio server | Write any bytes to stdin | Corrupt memory or make the server use memory beyond the line and message limits. (The parent controls the server's process anyway.) |
| Malicious server, seen by a client | Send any results, schemas, input requests, challenges and metadata, hold streams open | Corrupt the client's memory. Make it use memory beyond its message limit, or loop on retries without bound. Get a token or credential meant for another server. Make it follow redirects or use a protocol other than HTTP and HTTPS. |
| Malicious authorization server, network attacker on plain `http` | See [AUTH-REVIEW.md](AUTH-REVIEW.md#threat-model) | See there. |
| Local process on the user's machine | Bind ports, connect to `127.0.0.1` | Capture an authorization code from the loopback helper or complete its wait with a code of its own. |

## Defences

### Parsing and resource limits

- **JSON** (`kamak_json_limits`, applied to every inbound message): at most 4 MiB per document,
  nesting depth 64, 1 MiB per string or key, 100,000 items per array or object. Duplicate member
  names are refused. Strings must be valid UTF-8.
- **stdio:** lines are limited to 4 MiB by default. A server answers a longer line with `-32600`,
  and a client drops it.
- **HTTP server:** request line and headers 16 KiB, body 4 MiB, a timeout for receiving a whole
  request and another for idle keep-alive connections, at most 256 connections at once. The
  parser's rules against smuggling are listed in
  [DEPLOYMENT.md](DEPLOYMENT.md#security-properties).
- **HTTP client:** a JSON body or one SSE event is limited to 16 MiB.
- **HTTP agent:** by default a body collected in memory is limited to 64 MiB, and a response's
  header block to 128 KiB.
- **Engine:** at most 8 multi round-trip retries per request, 16 input requests per result, 16 KiB
  of handler state per request, 1024 sessions (the least recently used idle session is ended to
  make room), and 1024 tasks with an optional limit per principal. The client caches at most 64
  results.
- **URI templates:** matching a URI against a template has bounded backtracking, so a crafted URI
  cannot make it slow.
- Exceeding a limit fails the message with an error. It does not end the process.

### HTTP transport

- `Host` must be one of the allowed names, which defeats DNS rebinding. By default only loopback
  names are allowed.
- A request whose `Origin` is present and not allowed gets `403`. By default only loopback origins
  are allowed.
- `Mcp-Method`, `Mcp-Name` and `Mcp-Param-*` must agree with the body. Header values that the
  client builds from tool arguments are checked or base64-encoded, so an argument cannot add a
  header line.
- The built-in server should listen on loopback behind a proxy. It has no TLS of its own.

### Sessions, `requestState` and tasks

- Session ids and task ids are 128 bits from the OS random number generator.
- With authorization, a session, a `requestState` or a task can only be used by the principal that
  created it. Without authorization, anyone who knows the id can use it.
- `requestState` is sealed with XChaCha20-Poly1305. The associated data binds it to the method,
  the protocol version, a BLAKE2b hash of the request's parameters and the principal. It expires
  after 10 minutes by default. Keys come from the host's key ring or are random per process.

### Authorization

- **Resource server:** every request to the MCP endpoint needs a bearer token. The only
  exceptions are the Protected Resource Metadata and `/healthz`. The host's `verify` callback
  checks the token's signature or introspects it. The library then also checks its audience
  (RFC 8707) and expiry, whatever `verify` says.
- **OAuth client:** PKCE S256, `state`, RFC 9207 `iss` when the server sends or advertises it,
  strict checks of the metadata's `issuer` and the PRM's `resource`. Tokens go only to `https`
  URLs, or `http` on a loopback host. The details and the open questions are in
  [AUTH-REVIEW.md](AUTH-REVIEW.md).

### Client transports

- **HTTP:** libcurl follows no redirects and uses only HTTP and HTTPS. The library never turns off
  certificate checks. A host can still change any libcurl option through the `configure` callback,
  and is then responsible for what it sets.
- **stdio:** the server command is an argument vector, not a shell command line. On Windows the
  arguments are quoted for the C runtime's parser, and batch files are refused because `cmd.exe`
  would parse their arguments again.
- **Browser launcher** (loopback helper): it accepts only `http` and `https` URLs made of RFC 3986
  characters, and on POSIX passes the URL to `sh` as a positional parameter, never as code.

### Secrets

- Random values come from `getrandom`, `arc4random_buf` or `BCryptGenRandom`. There is no weaker
  fallback.
- Secrets are compared in constant time.
- The OAuth client wipes every block it frees, and the HTTP client wipes the `Authorization`
  header lines it built. Known gaps are listed in
  [AUTH-REVIEW.md](AUTH-REVIEW.md#specific-questions-for-the-reviewer) (question 7).
- The library writes no logs, so it cannot leak a secret into one.

### Assurance

- Twelve libFuzzer targets cover the parsers of peer data: JSON whole and in pieces, the JSON
  Schema validator, UTF-8 and base64, the server and client engines, URI templates, HTTP (with
  stream resumption), SSE, the HTTP agent, OAuth (metadata, redirects, registration and token
  responses) and both sides of stdio. The targets run on every pull request
  and nightly ([fuzz.yml](../.github/workflows/fuzz.yml)), and the HTTP parser has had 24 CPU-hours
  of fuzzing with no findings.
- CI runs the tests under AddressSanitizer and UndefinedBehaviorSanitizer (GCC and Clang),
  ThreadSanitizer and MemorySanitizer, and CodeQL's `security-extended` queries.
- The MCP conformance suite runs in CI, including 39 authorization scenarios.

## The host's responsibilities

- Run the built-in HTTP server behind a reverse proxy that terminates TLS and limits connections
  and request rates ([DEPLOYMENT.md](DEPLOYMENT.md)). libkamak does no rate limiting.
- Set `allowed_hosts` and `allowed_origins` to the public names. Use `"*"` only when the proxy
  checks them.
- Validate tokens in `verify` (signature, issuer, or introspection). The library does not parse
  JWTs.
- Check tool arguments. By default the library does not validate them;
  `kamak_server_options.validate_tool_arguments` checks them against the tool's `inputSchema`
  before the handler runs. Handlers must still check what the schema does not express.
- Keep tool handlers from blocking all worker threads: defer slow work with `KAMAK_PENDING`.
- Keep `requestState` keys secret and share them only with the server's other instances.
- Store the tokens that the OAuth client reports, if they should be kept, in a safe place.
- Treat everything a server sends, and every URL in a URL-mode elicitation, as untrusted before
  showing it to a user or a model.
- Use an allocator that is safe to call from several threads.

## Accepted risks and known limits

- **Without authorization, ids are the only protection.** Anyone who learns a session or task id
  can use it. Use authorization on any server reachable by more than one user.
- **`requestState` can be replayed** by the same principal, for the same request, until it
  expires. It is not single-use.
- **Tasks and subscriptions live in one process.** A server with several instances must route
  task requests to the instance that holds them ([DEPLOYMENT.md](DEPLOYMENT.md#scaling-out)).
- **Denial of service by a peer that stays within the limits** (many slow requests, long-lived
  streams) is left to the proxy and the host's limits.
- **Authorization limits:** the blocking OAuth flow, mix-up attacks against authorization servers
  without RFC 9207, and local processes that slow the loopback wait down. See
  [AUTH-REVIEW.md](AUTH-REVIEW.md#known-limits-and-decisions).
- **Not reviewed yet:** the authorization module awaits its independent review, which is planned
  before 1.0.
