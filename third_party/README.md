# Vendored third-party code

| Component | Version | Upstream commit | Licence | Used by |
|---|---|---|---|---|
| [yyjson](https://github.com/ibireme/yyjson) | 0.13.0 | `6447536015f3d600f3d65323b10976103b337ca7` | MIT | library (JSON backend) |
| [Monocypher](https://github.com/LoupVaillant/Monocypher) | 4.0.3 | `ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f` | BSD-2-Clause or CC0-1.0 (we use BSD-2-Clause) | library (XChaCha20-Poly1305, BLAKE2b for `requestState`) |
| [utest.h](https://github.com/sheredom/utest.h) | master | `fc4715da3b3e3bfa936cf69850f2cfe969ed85b7` | Unlicense | unit tests only |
| [JSON Schema Test Suite](https://github.com/json-schema-org/JSON-Schema-Test-Suite) | main | `c03f61e290a7f2d36f31ec16d2570c391c594797` | MIT | schema validator tests only |

Rules:

- Files are copied unmodified. Configuration happens through macros in the including file
  (see `src/core/json_yyjson.c`), never by editing vendored sources.
- Of the JSON Schema Test Suite, only the files the validator's tests read are copied:
  `validation/tests/<name>.json` into `tests/`, and two files of `validation/tests/optional/`
  into `tests/optional/` (the list is in `tests/unit/test_schema.c`), with the `LICENSE`.
- yyjson is compiled with internal linkage, so it never clashes with an application's own copy.
  Distributions can use an installed yyjson instead (`KAMAK_USE_SYSTEM_YYJSON`, see
  [DEPENDENCY_POLICY.md](../DEPENDENCY_POLICY.md)).
- Monocypher is compiled into `src/core/crypto_monocypher.c` with every external symbol renamed
  to `kamak__crypto_*` by `src/core/monocypher_prefix.h`, regenerated with
  `cmake -P scripts/gen_monocypher_prefix.cmake` after an update. Why it stays bundled is in
  [DEPENDENCY_POLICY.md](../DEPENDENCY_POLICY.md#why-monocypher-is-bundled).
- Updates follow [DEPENDENCY_POLICY.md](../DEPENDENCY_POLICY.md): bump in a dedicated PR,
  update this table and `NOTICE`, and run the full sanitizer and fuzz matrix.
- The release SBOM is generated from this table (`scripts/sbom.cmake`), so keep its format: a
  GitHub link, a version (or a branch name), the full commit, an SPDX licence expression with
  `or` for a choice (and `(we use X)` for the one taken), and in the last column `library ...` or
  `... tests only`. The `sbom` test fails on a row it cannot read.
