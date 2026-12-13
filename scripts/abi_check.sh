#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Compares the ABI of the shared library at BASE with the working tree, using libabigail's
# abidiff. Only types reachable from the public headers count.
# Usage:
#   scripts/abi_check.sh [--report] BASE
#   scripts/abi_check.sh [--report] --release
# BASE is any commit, branch or tag. --release compares with the ABI baseline: the newest local
# release tag vX.Y.Z whose version is not above the working tree's project(VERSION). Without such
# a tag there is nothing to compare, and the script exits 0. Fetch the tags first.
# An incompatible change needs a new SONAME, which project(VERSION) sets: libkamak.so.0.<minor>
# before 1.0, libkamak.so.<major> from 1.0 (docs/VERSIONING.md).
# Builds both into build/abi/ (RelWithDebInfo, so the library has the DWARF abidiff reads),
# prints the report and writes it to build/abi/report.txt. Exit status:
#   0  no change, compatible changes only, or incompatible changes with a new SONAME
#   1  incompatible changes with the same SONAME (0 with --report, which only prints the verdict)
#   2  usage, build or tool error
# Needs git, cmake, a C compiler and libabigail (abidiff). Extra CMake arguments for both builds
# can be passed in ABI_CMAKE_ARGS, e.g. -G Ninja.
set -euo pipefail

usage() {
  echo "usage: $0 [--report] BASE | [--report] --release" >&2
  exit 2
}
report=0
if (($# > 0)) && [[ "$1" == --report ]]; then
  report=1
  shift
fi
(($# == 1)) || usage
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${ROOT}/build/abi"
SRC_BASE="${OUT}/base-src"
read -r -a EXTRA <<<"${ABI_CMAKE_ARGS:-}"

version() { # version SOURCE_DIR: the project VERSION from CMakeLists.txt
  sed -n 's/^ *VERSION \([0-9][0-9.]*\).*/\1/p' "$1/CMakeLists.txt" | head -n 1
}
soname() { # soname VERSION: the SONAME that src/CMakeLists.txt gives this version
  local major="${1%%.*}" rest="${1#*.}"
  if ((major == 0)); then echo "libkamak.so.0.${rest%%.*}"; else echo "libkamak.so.${major}"; fi
}
head_ver="$(version "${ROOT}")"

if [[ "$1" == --release ]]; then
  BASE=""
  while read -r tag; do
    # The tags come in ascending order, so the last one at or below head_ver wins.
    if [[ "$(printf '%s\n%s\n' "${tag#v}" "${head_ver}" | sort -V | tail -n 1)" == "${head_ver}" ]]; then
      BASE="${tag}"
    fi
  done < <(git -C "${ROOT}" tag -l 'v*' | { grep -E '^v[0-9]+\.[0-9]+\.[0-9]+$' || true; } | sort -V)
  if [[ -z "${BASE}" ]]; then
    echo "ABI: no release tag at or below ${head_ver}, so there is no baseline yet"
    exit 0
  fi
  echo "ABI baseline: release ${BASE}"
else
  BASE="$1"
  [[ "${BASE}" != -* ]] || usage
fi

base_sha="$(git -C "${ROOT}" rev-parse --verify "${BASE}^{commit}")" || exit 2
rm -rf "${OUT}"
mkdir -p "${OUT}"
# The base source tree, without touching the working tree or the index.
mkdir -p "${SRC_BASE}"
git -C "${ROOT}" archive "${base_sha}" | tar -x -C "${SRC_BASE}"
if [[ ! -d "${SRC_BASE}/include/kamak" ]]; then
  echo "error: ${BASE} has no include/kamak; it predates the rename to libkamak" >&2
  exit 2
fi

build() { # build SOURCE_DIR BUILD_DIR
  cmake -S "$1" -B "$2" "${EXTRA[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_SHARED_LIBS=ON \
    -DKAMAK_BUILD_TESTS=OFF -DKAMAK_BUILD_EXAMPLES=OFF -DKAMAK_BUILD_FUZZERS=OFF -DKAMAK_INSTALL=OFF \
    >"$2.log" 2>&1 &&
    cmake --build "$2" --target kamak >>"$2.log" 2>&1 || {
    cat "$2.log" >&2
    echo "error: building $1 failed" >&2
    exit 2
  }
}
build "${SRC_BASE}" "${OUT}/base"
build "${ROOT}" "${OUT}/head"

lib() { # lib BUILD_DIR: the real file, not a SONAME symlink
  local f
  f="$(find "$1" -name "libkamak.so.*.*.*" -type f | head -n 1)"
  if [[ -z "${f}" ]]; then
    echo "error: no libkamak.so.X.Y.Z under $1" >&2
    exit 2
  fi
  echo "${f}"
}
base_ver="$(version "${SRC_BASE}")"

set +e
abidiff \
  --headers-dir1 "${SRC_BASE}/include/kamak" --headers-dir1 "${OUT}/base/include/kamak" \
  --headers-dir2 "${ROOT}/include/kamak" --headers-dir2 "${OUT}/head/include/kamak" \
  "$(lib "${OUT}/base")" "$(lib "${OUT}/head")" >"${OUT}/report.txt" 2>&1
rc=$?
set -e
cat "${OUT}/report.txt"

# abidiff's status is a bit field: 1 error, 2 usage, 4 ABI change, 8 incompatible change.
if ((rc & 3)); then
  echo "error: abidiff failed (status ${rc})" >&2
  exit 2
fi
base_so="$(soname "${base_ver}")"
head_so="$(soname "${head_ver}")"
echo "base ${base_sha:0:12} (${base_ver}, ${base_so}) -> working tree (${head_ver}, ${head_so})"
if ((rc == 0)); then
  echo "ABI: no change"
elif (((rc & 8) == 0)); then
  echo "ABI: compatible changes only"
elif [[ "${base_so}" != "${head_so}" ]]; then
  echo "ABI: incompatible changes, with a new SONAME"
elif ((report)); then
  echo "ABI: incompatible changes with the same SONAME ${head_so} (report only)"
else
  next="a new major version"
  [[ "${head_ver%%.*}" == 0 ]] && next="a new minor version, since this is before 1.0"
  echo "ABI: incompatible changes with the same SONAME ${head_so}." >&2
  echo "Raise project(VERSION) in CMakeLists.txt to ${next}." >&2
  exit 1
fi
