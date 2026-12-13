# OSS-Fuzz integration

[OSS-Fuzz](https://google.github.io/oss-fuzz/) fuzzes a project continuously and reports what it
finds privately. This directory holds the build script it runs. The other files of the
integration live in `projects/libkamak/` of [google/oss-fuzz](https://github.com/google/oss-fuzz)
and are given below.

OSS-Fuzz accepts projects that "have a significant user base and/or be critical to the global IT
infrastructure", so libkamak may have to wait for users before it is accepted. Until then the
[fuzz workflow](../../.github/workflows/fuzz.yml) fuzzes every target on each pull request and
nightly, and its `oss-fuzz-build` job keeps this script working.

## `build.sh`

[`build.sh`](build.sh) builds every `fuzz/fuzz_*.c` with the environment's `$CC`, `$CFLAGS` and
`$LIB_FUZZING_ENGINE`, through the build option `KAMAK_FUZZ_ENGINE=external`. It copies each
target to `$OUT` with its seed corpus `fuzz_<name>_seed_corpus.zip`, made from `fuzz/corpus/`
(plus the specification's examples for `fuzz_json`) as the CTest replays use.

When `$SRC/curl` holds a curl source tree, the script first builds it with the same flags, as a
static library with HTTP as its only protocol. `fuzz_oauth` then also reaches the OAuth client's
discovery documents, and no uninstrumented code is linked in, so MemorySanitizer can be enabled.

## Files for google/oss-fuzz

`projects/libkamak/project.yaml`. The primary contact must be a committer's address that is
linked to a Google account:

```yaml
homepage: "https://github.com/aoreshkov/libkamak"
language: c
primary_contact: "<maintainer address>"
main_repo: "https://github.com/aoreshkov/libkamak.git"
base_os_version: ubuntu-24-04
sanitizers:
  - address
  - undefined
  - memory
fuzzing_engines:
  - libfuzzer
  - afl
  - honggfuzz
  - centipede
```

`projects/libkamak/Dockerfile`. The curl tag is the one the `oss-fuzz-build` job checks; update
them together:

```dockerfile
FROM gcr.io/oss-fuzz-base/base-builder:ubuntu-24-04
RUN apt-get update && apt-get install -y cmake zip
RUN git clone --depth 1 https://github.com/aoreshkov/libkamak.git libkamak
RUN git clone --depth 1 --branch curl-8_24_0 https://github.com/curl/curl.git curl
WORKDIR $SRC/libkamak
COPY build.sh $SRC/
```

`projects/libkamak/build.sh`:

```sh
#!/bin/bash -eu
exec "$SRC/libkamak/fuzz/oss-fuzz/build.sh"
```

## Testing locally

With Docker and a clone of google/oss-fuzz holding the three files above:

```sh
python3 infra/helper.py build_image libkamak
python3 infra/helper.py build_fuzzers --sanitizer address libkamak
python3 infra/helper.py check_build libkamak
python3 infra/helper.py run_fuzzer libkamak fuzz_json
```

Without Docker, the `oss-fuzz-build` job shows how to run `build.sh` with the same flags on a
host with Clang.
