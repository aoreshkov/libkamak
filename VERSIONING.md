# Versioning and compatibility policy

libkamak follows [Semantic Versioning 2.0.0](https://semver.org/).

## Before 1.0 (0.y.z)

- Any **minor** release may break the API or ABI. The shared-library SONAME is `libkamak.so.0.<minor>`.
- Patch releases are API- and ABI-compatible.

## From 1.0

- **Major**: may break API or ABI. SONAME `libkamak.so.<major>`.
- **Minor**: adds API in a backward-compatible way; ABI-compatible, except for
  [experimental](#experimental-api) functions and types.
- **Patch**: bug and security fixes only.

A minor release may also change behaviour that an application can set but did not:

- the default of an option or limit, such as a timeout or `kamak_json_limits.max_depth`;
- the protocol revisions offered when `version_count` is 0, and `KAMAK_PROTOCOL_LATEST`;
- new status codes, enum values and flag bits passed to the application. Treat a status you do
  not know as an error, and ignore an enum value or flag bit you do not know.

An application that depends on one of these sets it explicitly. The changelog lists each change.

## Experimental API

Some functions and types are marked **Experimental** in the headers. They are supported, but their
design may still change, so a minor release may change or remove them, also from 1.0. The changelog
says so, with a migration note. A function that changes incompatibly gets a new name, so that a
program built for the old one fails to link or load instead of misbehaving.

Experimental today:

- server extensions and custom methods (`kamak_server_add_extension()`, `kamak_server_add_method()`
  and what belongs to them);
- the Tasks extension (`io.modelcontextprotocol/tasks`), on the server and the client. Its
  specification is separate from the protocol's.

Leaving this list is a compatible change.

## How the ABI stays stable

- Handles are opaque; their layout is never public.
- Option structs start with `uint32_t struct_size`. The library accepts smaller (older) structs,
  filling defaults for missing fields, and rejects larger (newer) ones with `KAMAK_ERR_UNSUPPORTED`.
- A struct the library fills in, such as the transport a constructor returns, works the same way
  in reverse: the caller sets `struct_size` with the `*_INIT` macro first, and the library writes
  only that many bytes.
- A new member goes at the end of such a struct, and starts at or after the end (`sizeof`) of the
  previous release's struct. It never goes into padding, neither between members nor after the last
  one: the size of the struct would stay the same, and the library would read what an older program
  happened to leave there. Where the last member leaves padding, a new small member needs explicit
  reserved members before it, or a type with a larger alignment.
- `kamak_client_message`, which the library fills in and passes to a transport, sets `struct_size` to
  the size the library knows. It grows in the same way.
- One extensible struct never embeds another by value, which would move the outer struct's later
  fields when the inner one grows. It points to it instead, with NULL meaning the defaults.
- A struct without `struct_size` (such as `kamak_str`, `kamak_implementation`, `kamak_tool_annotations`,
  `kamak_trace_context` or `kamak_cache_hint`) may be embedded by value or used in arrays, so from 1.0
  its layout is frozen until the next major release. New members go into the structs that use it.
- Enum values are never renumbered; new values are appended.
- Only `kamak_*` symbols are exported; everything else has hidden visibility.

## How CI checks it

The ABI baseline is the latest release: the newest tag `vX.Y.Z` whose version is not above
`project(VERSION)` in `CMakeLists.txt`. Every pull request compares the shared library's ABI with
it, using libabigail (`scripts/abi_check.sh --release`, which you can also run locally after
fetching the tags). The check fails on any change that keeps the SONAME, except new symbols and new
members after the end of a struct that begins with `struct_size`. A member in the struct's padding
fails too. Any other change
raises `project(VERSION)` in the same pull request: to the next minor version before 1.0,
or the next major version from 1.0. The first baseline is `v0.1.0`.

The same job also reports the ABI changes against the pull request's base branch, for review. A
new member at the end of an option struct is a compatible change.

## Protocol versions

Each release documents the MCP protocol revisions it supports. Currently these are `2026-07-28`,
`2025-11-25`, `2025-06-18` and `2025-03-26`, and `2024-11-05` in the client only. Deprecated protocol features are marked `KAMAK_DEPRECATED` in headers for at least the
specification's deprecation window, and are removed only in a major release.

- The compile-time warnings cover functions in C and C++, and struct members in C only.
- `KAMAK_NO_DEPRECATION_WARNINGS`, defined before including any libkamak header, silences them, for
  applications that must keep supporting such a feature.
- At run time, the `on_deprecation` hooks of the server, client and OAuth client options report
  the first use of each deprecated feature (`kamak_deprecation` in `kamak/protocol.h`).

## Breaking-change process

Breaking changes need an issue labelled `breaking`, a migration note in [`CHANGELOG.md`](CHANGELOG.md), and, after 1.0,
one minor release in which the old API is deprecated before it is removed.
