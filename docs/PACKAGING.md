# Packaging libkamak

Notes for distribution and port maintainers. The releases so far are pre-releases. Before 1.0,
every minor release may break the ABI and changes the SONAME (`libkamak.so.0.<minor>`); see
[VERSIONING.md](../VERSIONING.md). Distributions that ship a runtime package per SONAME may prefer to
wait for 1.0.

## vcpkg and Conan

libkamak is in neither vcpkg's nor ConanCenter's registry yet. A port and a recipe for the latest
release are kept in `packaging/`, and the `packaging` workflow builds them on Linux, macOS and
Windows. Both build against their package manager's yyjson. To use them from a clone:

```sh
vcpkg install 'libkamak[http-client]' --overlay-ports=packaging/vcpkg/ports
conan create packaging/conan/recipes/libkamak/all --version 0.4.0 --build=missing
```

- **vcpkg:** the HTTP client is the feature `http-client`, off by default. The triplet chooses a
  static or a shared library.
- **Conan:** the option `with_libcurl` (default `True`) controls the HTTP client, and `shared`
  (default `False`) the kind of library. With Visual Studio 2026, which the recipe's CMake 3
  does not know, add `-c tools.cmake.cmaketoolchain:generator=Ninja`.

After a release, update the version and the archive's checksum: `SHA512` in `portfile.cmake` and
`version` in `vcpkg.json`; `config.yml` and `conandata.yml` for Conan; and the version in the command
above and in `.github/workflows/packaging.yml`.

## Configuring

A typical distribution build:

```sh
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=None \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DBUILD_SHARED_LIBS=ON \
  -DKAMAK_WITH_CURL=ON \
  -DKAMAK_USE_SYSTEM_YYJSON=ON
cmake --build build
ctest --test-dir build --output-on-failure
DESTDIR="$pkgdir" cmake --install build
```

| Setting | Default | For a distribution build |
|---|---|---|
| `CMAKE_BUILD_TYPE` | `Debug` when unset | Set one. Without it the build is unoptimised and gets no `_FORTIFY_SOURCE`. `None` uses only the distribution's `CFLAGS` for optimisation and debug information; Debian's debhelper passes it. |
| `BUILD_SHARED_LIBS` | `OFF` | `ON` for the shared library. To ship the static archive as well, see [Static and shared together](#static-and-shared-together). |
| `KAMAK_WITH_CURL` | `AUTO` | `ON`, so a missing libcurl fails the configure step instead of silently leaving out the HTTP client. `OFF` builds without libcurl: the client functions then return `KAMAK_ERR_UNSUPPORTED`, and `KAMAK_HAS_HTTP_CLIENT` in `kamak/config.h` is 0. |
| `KAMAK_USE_SYSTEM_YYJSON` | `OFF` | `ON` where yyjson 0.10.0 or later is packaged. See [Bundled code](#bundled-code). |
| `KAMAK_BUILD_TESTS` | `ON` at top level | Keep it on to run `ctest`. |
| `KAMAK_BUILD_EXAMPLES` | `ON` at top level | Keep it on with the tests: several tests run the examples. The examples are not installed. |
| `KAMAK_ENABLE_HARDENING` | `ON` | See [Compiler flags](#compiler-flags). |
| `KAMAK_WARNINGS_AS_ERRORS` | `OFF` | Leave off: a newer compiler can add warnings. |
| `KAMAK_BUILD_FUZZERS`, `KAMAK_SANITIZE`, `KAMAK_ENABLE_COVERAGE` | off | Development only. |
| `KAMAK_INSTALL` | `ON` at top level | Install rules; off when libkamak is a subproject. |

## Compiler flags

CMake reads `CFLAGS` and `LDFLAGS` from the environment, but not `CPPFLAGS`. Append `CPPFLAGS` to
`CFLAGS` (debhelper does this) so that flags such as `-D_FORTIFY_SOURCE` are applied.

With `KAMAK_ENABLE_HARDENING=ON`, libkamak adds the flags of the OpenSSF Compiler Options
Hardening Guide that the compiler supports (see `cmake/KamakCompilerFlags.cmake`):

- compiler: `-fstack-protector-strong`, `-fstack-clash-protection`,
  `-ftrivial-auto-var-init=zero`, `-fcf-protection=full` or `-mbranch-protection=standard`,
  `-fno-delete-null-pointer-checks`, `-fno-strict-overflow`, `-fno-strict-aliasing`, and in
  builds other than `Debug`, `-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3`;
- linker, on ELF platforms: `-Wl,-z,relro`, `-Wl,-z,now`, `-Wl,-z,noexecstack`;
- MSVC: `/guard:cf`, `/sdl`, `/DYNAMICBASE`, `/NXCOMPAT`.

These are set on libkamak's own targets, so they come after `CMAKE_C_FLAGS` on the command line
and win where the two disagree. For example, a distribution's `-D_FORTIFY_SOURCE=2` becomes
level 3. To build with the distribution's flags alone, set `KAMAK_ENABLE_HARDENING=OFF`.

## Tests

`ctest` needs no network access. The tests talk only to servers they start on the local machine;
one of them briefly listens on all interfaces, on a port the system picks.

The `install_consumer` test installs libkamak into a scratch prefix in the build tree. It then
builds a program against it twice: through `find_package(kamak)` and through `pkg-config`. It is
skipped in cross builds, in sanitizer and coverage builds, and when any of
`CMAKE_INSTALL_LIBDIR`, `CMAKE_INSTALL_INCLUDEDIR` or `CMAKE_INSTALL_BINDIR` is absolute.

## Installed files

A shared build on Debian, where debhelper sets `CMAKE_INSTALL_LIBDIR` to `lib/<multiarch>`:

| Path | Package |
|---|---|
| `usr/lib/<multiarch>/libkamak.so.0.4.0` and the SONAME link `libkamak.so.0.4` | runtime, for example `libkamak0.4` |
| `usr/lib/<multiarch>/libkamak.so` | `-dev` |
| `usr/include/kamak/*.h`, including the generated `config.h` | `-dev` |
| `usr/lib/<multiarch>/pkgconfig/kamak.pc` | `-dev` |
| `usr/lib/<multiarch>/cmake/kamak/` | `-dev` |
| `usr/lib/<multiarch>/libkamak.a`, if shipped | `-dev` |
| `usr/share/licenses/kamak/`: `LICENSE`, `NOTICE`, `monocypher/LICENCE.md` and, with the bundled yyjson, `yyjson/LICENSE` | Replace with the distribution's own mechanism (`debian/copyright`, `%license`). |

`kamak.pc` finds its prefix from its own location, so the installed tree can be moved. An
absolute `CMAKE_INSTALL_LIBDIR` or `CMAKE_INSTALL_INCLUDEDIR` is written into it as it is.

libkamak exports only `kamak_*` symbols. The bundled code has internal linkage or renamed
symbols, so it never appears in the dynamic symbol table.

## Static and shared together

Each build installs one variant. A second build installed into the same prefix overwrites the
first build's `kamakTargets*.cmake`, `kamak/config.h` and `kamak.pc`. To ship both on Linux and
other ELF platforms:

1. Build and install the shared library as above.
2. Build again with `BUILD_SHARED_LIBS=OFF` and the same options, and copy only
   `libkamak.a` from that build tree (`src/libkamak.a`) next to the shared library.

The installed files from step 1 then serve both variants:

- `kamak/config.h` differs between the two only in `KAMAK_SHARED`, which matters only on Windows
  and Cygwin (`__declspec(dllimport)`).
- `kamak.pc` has the same `Libs.private` and `Requires.private` in both.
- The objects are built as position-independent code, so the archive can also be linked into
  shared objects.

CMake consumers get the shared library. To link the archive with pkg-config, use
`-Wl,-Bstatic -lkamak -Wl,-Bdynamic` and the other flags of `pkg-config --static --libs kamak`.

On Windows, install each variant into its own prefix, because `kamak/config.h` differs.

## Bundled code

| Component | Version | In the binary | Replaceable |
|---|---|---|---|
| yyjson | 0.13.0 | yes, with internal linkage | `KAMAK_USE_SYSTEM_YYJSON=ON` (0.10.0 or later) |
| Monocypher | 4.0.3 | yes, symbols renamed to `kamak__crypto_*` | no; see [why](../DEPENDENCY_POLICY.md#why-monocypher-is-bundled) |
| utest.h | pinned commit | no, tests only | not needed |
| JSON Schema Test Suite | pinned commit | no, tests only | not needed |

- **Pinned commits** of all four are listed in [third_party/README.md](../third_party/README.md),
  and the copies are unmodified.
- **Licences:** each component's licence is in its `third_party/<name>/` directory and in
  `NOTICE`.
- **yyjson before 0.13.0:** these releases lack an upstream fix for an uninitialised read in the
  number parser (commit `1e4b0d8`), which untrusted input can reach. A distribution building
  against such a release should carry that one-line fix.
- **Fedora:** the bundling policy asks for `Provides: bundled(monocypher) = 4.0.3`, and
  `Provides: bundled(yyjson) = 0.13.0` when building with the bundled yyjson.

## Release archives

Each release has a source archive `libkamak-<version>.tar.gz`, an SPDX 2.3 SBOM
`libkamak-<version>.spdx.json`, a `SHA256SUMS` file covering both, and two signed attestations for
the archive: its build provenance and the SBOM. To check an archive:

```sh
sha256sum -c SHA256SUMS
gh attestation verify libkamak-<version>.tar.gz --repo aoreshkov/libkamak
gh attestation verify libkamak-<version>.tar.gz --repo aoreshkov/libkamak \
  --predicate-type https://spdx.dev/Document/v2.3
```

The SBOM lists the bundled code with its upstream commit, version, licence and package URL, the
specification files the tests use, and libcurl as an optional system dependency. It describes the
archive, not a build: a build with `KAMAK_USE_SYSTEM_YYJSON=ON` does not contain the bundled yyjson.
`scripts/sbom.cmake` generates it from `third_party/README.md` and `spec/VERSIONS`.

The archive can be rebuilt from the tag in a clone of the repository. This prints the checksum to
compare with the one in `SHA256SUMS`:

```sh
git -c tar.umask=0002 archive --format=tar --prefix=libkamak-<version>/ v<version> \
  | gzip -6 -n | sha256sum
```

This is the command the release workflow runs (`scripts/release_assets.sh`), with GNU gzip. If your gzip compresses differently,
compare the uncompressed tar streams instead:

```sh
gzip -dc libkamak-<version>.tar.gz | sha256sum
git -c tar.umask=0002 archive --format=tar --prefix=libkamak-<version>/ v<version> | sha256sum
```

`scripts/release_assets.sh <dir>`, run in a clone with the tag checked out, writes all three files
as the release workflow does, so `<dir>/SHA256SUMS` should match the published one. The SBOM
records the archive's checksum, so it matches only where the archive does.
