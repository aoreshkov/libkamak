# Contributing

Thank you for helping. This project follows the Model Context Protocol organisation's conventions
so it can be proposed as an official SDK later.

## Ground rules

- **Developer Certificate of Origin.** Sign off every commit (`git commit -s`), certifying the
  [DCO](https://developercertificate.org/).
- **Licensing.** Code contributions are Apache-2.0; documentation contributions are CC-BY-4.0.
- **Code of conduct.** See [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md).
- **Security issues.** Report them privately as described in [SECURITY.md](SECURITY.md), never in
  a public issue or pull request.

## Workflow

1. Open or find an issue. Bigger changes start with a short design note in the issue.
2. Branch, implement, and add tests (unit tests, plus a fuzz target for any new parser of untrusted input).
3. Run locally:
   ```sh
   cmake --preset dev && cmake --build --preset dev && ctest --preset dev
   cmake --preset asan && cmake --build --preset asan && ctest --preset asan
   clang-format -i $(git ls-files '*.c' '*.h' ':!third_party')
   ```
   CI uses LLVM 21 for clang-format, clang-tidy and coverage. To check line coverage as CI does
   (Clang, llvm-cov and jq; the gate is 85% of the lines in `src/`):
   ```sh
   CC=clang CXX=clang++ cmake --preset coverage && cmake --build --preset coverage
   scripts/coverage.sh 85
   ```
   Every public declaration needs a Doxygen comment: `mkdir -p build/docs && doxygen docs/api/Doxyfile` must finish
   without a warning (CI pins Doxygen 1.15.0, in `.github/scripts/install-doxygen.sh`). After a
   merge, the `pages` workflow publishes the reference of `main` to
   <https://aoreshkov.github.io/libkamak/>. To check the ABI as CI does (libabigail's
   `abidiff`): `git fetch --tags && scripts/abi_check.sh --release` compares with the latest
   release, and `scripts/abi_check.sh --report origin/main` lists the changes against `main`.
   A change that users see also updates the [user guide](docs/guide/README.md). Its C blocks are
   compiled with the tests (target `kamak_guide_snippets`): each chapter's blocks form one C file,
   so they hold declarations and definitions only.
4. Add a line under `Unreleased` in [CHANGELOG.md](CHANGELOG.md) for any user-visible change.
5. Open a pull request and fill in the template. CI runs the full platform, sanitizer, fuzz,
   static-analysis and format matrix.

## Coding standard (summary)

- C17 implementation; public headers C11, and usable from C++11 on (`tests/headers/cxx.cpp` is built as C++11, 17 and 20). No VLAs, no compiler extensions in headers.
- Public symbols `kamak_*`, internal `kamak__*` (hidden). Macros `KAMAK_*`.
- Every fallible function returns `kamak_status`; no `errno`, no global state, no `abort()` in the library.
- All size arithmetic through the checked helpers in `src/core/internal.h`.
- No direct `malloc`/`free`/stdio in portable code (`scripts/check_freestanding.cmake` enforces it).
- Document ownership of every pointer parameter (borrowed vs. transferred) in the header.

## Issue triage

Labels follow the [issue triage labels](https://modelcontextprotocol.io/community/sdk-tiers#issue-triage-labels)
of the MCP SDK tiering policy (SEP-1730). `scripts/labels.sh` creates them on the repository.

- **Type**, one per issue: `bug`, `enhancement`, `question`. The issue form sets it.
- **Status**, one per issue, set by a maintainer:
  - `needs confirmation`: unclear if still relevant;
  - `needs repro`: not enough information to reproduce;
  - `ready for work`: enough information to start;
  - `good first issue`: good for newcomers;
  - `help wanted`: contributions welcome from those familiar with the code.
- **Priority**, only if actionable:
  - `P0`, critical: a security vulnerability with a CVSS score of 7.0 or more, or a failure that
    prevents connecting, exchanging messages or using tools, resources or prompts;
  - `P1`: a significant bug affecting many users;
  - `P2`: a moderate issue, or a valuable feature request;
  - `P3`: a nice to have, or a rare edge case.
- `breaking`: the change breaks the API or ABI ([VERSIONING.md](VERSIONING.md#breaking-change-process)).

Response targets, the Tier 1 values:

| Step | Target |
|---|---|
| Triage: a status label, a priority if actionable, and a decision whether the issue is valid | 2 business days |
| Fix a `P0` issue (`P0` label to close) | 7 days |

Security issues are reported privately, with the same targets ([SECURITY.md](SECURITY.md)).
