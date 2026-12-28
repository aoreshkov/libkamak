# libkamak API reference {#mainpage}

libkamak is a C17 implementation of the Model Context Protocol (MCP) with C11
public headers: servers, clients, and their stdio and Streamable HTTP transports.

Include `kamak/kamak.h` for everything, or a single header:

| Header | Contents |
|---|---|
| kamak/core.h | Status codes, strings, allocators, arenas, version, event-loop descriptors |
| kamak/json.h | JSON parser, reader and builder, and an accumulator for values that arrive in pieces |
| kamak/schema.h | JSON Schema (draft 2020-12) validator |
| kamak/sse.h | Incremental parser for server-sent events |
| kamak/protocol.h | Protocol versions, method names, error codes and shared types |
| kamak/server.h | Server engine: tools, resources, prompts, calls, sessions |
| kamak/client.h | Client engine and the client transport interface |
| kamak/stdio.h | stdio transports for servers and clients |
| kamak/http.h | Streamable HTTP endpoint and built-in HTTP server |
| kamak/http_client.h | Streamable HTTP client transport (libcurl) |
| kamak/http_agent.h | Streaming HTTP requests to any server (libcurl) |
| kamak/auth.h | Authorization for servers (protected resource) |
| kamak/oauth.h | OAuth 2.1 client and the loopback redirect helper |
| kamak/export.h | Export, attribute and linkage macros |
| kamak/config.h | Version and build configuration |

The copy at <https://aoreshkov.github.io/libkamak/> documents the development
version on `main`; the branch and commit appear next to the project name.
The releases so far are pre-releases, and the API may change until 1.0.

The conventions every header follows are listed in kamak/core.h. The
[user guide](https://github.com/aoreshkov/libkamak/blob/main/docs/guide/README.md)
explains each feature with examples.
