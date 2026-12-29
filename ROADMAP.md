# Roadmap

libkamak aims at the [SDK tiers](https://modelcontextprotocol.io/community/sdk-tiers) bar of the
Model Context Protocol (SEP-1730): Tier 2 at 1.0, then Tier 1. Tiers are assigned to official SDKs
only, and libkamak is a community implementation, so the table below is a self-assessment against
that bar. The detailed plan and its history are in [docs/PLAN.md](docs/PLAN.md).

Updated 2026-12-29.

## Tier requirements

| Requirement | Tier 2 | Tier 1 | libkamak today |
|---|---|---|---|
| Conformance tests | 80% | 100% | 100% on `main` for both revisions it targets (see [below](#conformance)) |
| New protocol features | within 6 months | before the spec release | 2026-07-28 is implemented; it landed after that revision's release. The next revision: see [Toward Tier 1](#toward-tier-1) |
| Issue triage | within a month | within 2 business days | Target: 2 business days ([CONTRIBUTING.md](CONTRIBUTING.md#issue-triage)) |
| Critical bug (`P0`) resolution | within two weeks | within 7 days | Target: 7 days. No `P0` issue so far |
| Stable release | at least one | with clear versioning | Not yet: [0.4.0](https://github.com/aoreshkov/libkamak/releases/tag/v0.4.0) (2026-12-29) is a pre-release, 1.0 comes at the end of [P7](#before-10). Versioning and the breaking-change policy: [VERSIONING.md](VERSIONING.md), with the ABI checked in CI |
| Documentation | core features | every feature, with examples | The [user guide](docs/guide/README.md) covers every feature, every public declaration is documented in the [API reference](https://aoreshkov.github.io/libkamak/), and each feature area has a runnable example in [examples/](examples/) |
| Dependency policy | published | published | [DEPENDENCY_POLICY.md](DEPENDENCY_POLICY.md), Dependabot for GitHub Actions and npm |
| Roadmap | plan toward Tier 1 | published | this document |

### Conformance

CI runs the [conformance suite](https://github.com/modelcontextprotocol/conformance) on every pull
request and every push to `main` (jobs `conformance` and `conformance-client`). Known failures would
be listed in `tests/conformance/conformance-baseline.yml`; the list is empty.

| Revision | Server | Client |
|---|---|---|
| 2026-07-28 | 50/50 scenarios, the Tasks extension's included | 7/7 core, 25/25 authorization |
| 2025-11-25 | 33/33 scenarios | 4/4 core, 14/14 authorization |

## Specification components

Every non-experimental component of the two revisions, optional capabilities included:

| Component | Status |
|---|---|
| Lifecycle: `server/discover` (2026-07-28); `initialize` and sessions (2025-11-25), on the same server | done |
| Transports: stdio; Streamable HTTP server (framework-neutral adapter and built-in HTTP/1.1 server) and client (libcurl); SSE resumption on both sides | done |
| Client fallback to HTTP+SSE (2024-11-05) servers | done (deprecated by the specification) |
| Tools, resources and resource templates, prompts, completion | done |
| Resource subscriptions: `subscriptions/listen` (2026-07-28), `resources/subscribe` (2025-11-25); list-changed notifications | done |
| Elicitation (form and URL mode) | done |
| Sampling, roots, logging | done (deprecated by the specification; reported at compile and run time) |
| Input requests: multi round-trip requests (2026-07-28), server-to-client requests (2025-11-25) | done |
| Progress, cancellation, pagination, `ping` (2025-11-25), `_meta`, trace context | done |
| Authorization: protected resource side (metadata, Bearer challenges, a verify callback); OAuth 2.1 client (discovery, PKCE, CIMD, Dynamic Client Registration, step-up, refresh) | done; independent review pending |
| Deprecated features surfaced to users ([Tier 1 obligation](https://modelcontextprotocol.io/community/feature-lifecycle)) | done |
| Tasks extension (`io.modelcontextprotocol/tasks`; not required for any tier) | done |
| Extension points ([SEP-3371](https://github.com/modelcontextprotocol/modelcontextprotocol/pull/3371), accepted, not merged yet): extension registration and custom methods on the server | done; middleware waits for the SEP ([design](docs/design/extension-points.md)), the client side is not designed yet |

## Milestones

### 0.1.0: first pre-release (done 2026-12-13)

- [Released](https://github.com/aoreshkov/libkamak/releases/tag/v0.1.0) from the tag `v0.1.0`. The release workflow built and tested the source
  archive and attested its provenance and its SPDX SBOM; the published files match a rebuild from
  the tag.
- CI now checks every pull request's ABI against the latest release.

### 0.2.0: HTTP requests, partial JSON and schema validation (done 2026-12-15)

[Released](https://github.com/aoreshkov/libkamak/releases/tag/v0.2.0) from the tag `v0.2.0`; the published files match a rebuild
from the tag. New public APIs, all additive:

- Raw JSON values in the builder (`kamak_json_mut_raw()`), JSON output rules that hold across
  releases, and `kamak_json_mut_parse_ex()`.
- The server-sent events parser (`kamak/sse.h`).
- A streaming HTTP agent for requests to any server (`kamak/http_agent.h`). The Streamable HTTP
  client transport now runs on it.
- An accumulator for JSON values that arrive in pieces (`kamak_json_partial`).
- A JSON Schema 2020-12 validator (`kamak/schema.h`), with opt-in checks of tool arguments in the
  server and of structured tool results in the client.

### 0.3.0: server extensions and fixes (done 2026-12-29)

[Released](https://github.com/aoreshkov/libkamak/releases/tag/v0.3.0) from the tag `v0.3.0`; the published files match a rebuild
from the tag. New public APIs, all additive:

- Extensions and custom methods on the server (`kamak_server_add_extension()`,
  `kamak_server_add_method()`), two of the three extension points of SEP-3371
  ([guide](docs/guide/extensions.md)).
- Diagnostics from the server (`kamak_server_options.on_warning`) and the expiry of dynamically
  registered client secrets (`kamak_oauth_credentials.client_secret_expires_at`).

The release also fixes many defects in the transports, the client, the OAuth client and the schema
validator; see the [changelog](CHANGELOG.md).

### 0.4.0: the API for 1.0 (done 2026-12-29)

[Released](https://github.com/aoreshkov/libkamak/releases/tag/v0.4.0) from the tag `v0.4.0`; the published files match a rebuild
from the tag, and the ABI check now compares against it.

The last planned pre-release before 1.0. It breaks the API once more, so that it can stay as it is
from 1.0: structs that could not grow get a `struct_size`, 0 selects the default of every JSON
limit, and a few functions and types get clearer names. Server extensions and the Tasks extension
are marked experimental ([VERSIONING.md](VERSIONING.md#experimental-api)). The
[changelog](CHANGELOG.md) has the migration notes.

### Before 1.0

Phase P7 of the plan:

- An independent review of the authorization code (brief: [docs/AUTH-REVIEW.md](docs/AUTH-REVIEW.md)).
- OSS-Fuzz onboarding for the fuzz targets in [fuzz/](fuzz/). The build script and the
  project files are ready ([fuzz/oss-fuzz/](fuzz/oss-fuzz/README.md)); OSS-Fuzz accepts projects
  with a significant user base, so the application may have to wait for adoption.
- Triage against the targets in [CONTRIBUTING.md](CONTRIBUTING.md#issue-triage), with the issue
  labels of the tiering policy (on the repository since 2026-12-13).
- An API freeze. From 1.0, changes follow [VERSIONING.md](VERSIONING.md).
- A run of the conformance suite's `tier-check`, published with the release.

### 1.0

The first stable release, meeting the Tier 2 bar. A tier request needs an official SDK, so it
follows the adoption steps in [docs/PLAN.md](docs/PLAN.md) (§12, Next, item 6).

### Toward Tier 1

- **Next specification revision.** Implement accepted SEPs as they are finalised, so that support
  ships before the revision's release. Run the revision's conformance scenarios in CI, without
  gating, as soon as the suite has them. Release within 30 days of the specification release.
- **Response times.** Triage within 2 business days and `P0` fixes within 7 days, measured by
  `tier-check` over time.
- **A second maintainer** ([MAINTAINERS.md](MAINTAINERS.md)), so that the response times do not
  depend on one person.

## Not planned for 1.0

- TLS or HTTP/2 in the built-in HTTP server, which is meant to run behind a reverse proxy
  ([docs/DEPLOYMENT.md](docs/DEPLOYMENT.md)).
- The HTTP+SSE (2024-11-05) transport on the server side.
- JWT and JWKS validation (tokens are checked by a callback). JSON Schema validation is opt-in: the
  validator in `kamak/schema.h` is there for applications to call.
- A freestanding or RTOS build. The protocol core makes no OS calls, which CI checks, so a port
  stays possible.
- MCP Apps and other optional extensions apart from Tasks. Applications can add their own
  ([guide](docs/guide/extensions.md)).
