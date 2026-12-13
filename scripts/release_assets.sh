#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Creates the release assets of the commit checked out, as the release workflow does:
#
#   scripts/release_assets.sh <dir>
#
#   <dir>/libkamak-<version>.tar.gz     source archive
#   <dir>/libkamak-<version>.spdx.json  SPDX SBOM of the archive (scripts/sbom.cmake)
#   <dir>/SHA256SUMS
#
# <version> is project(VERSION) in CMakeLists.txt. Both files are reproducible: the same commit gives
# the same bytes (see docs/PACKAGING.md).
set -euo pipefail

if [ $# -ne 1 ]; then
  echo "usage: $0 <dir>" >&2
  exit 2
fi
mkdir -p "$1"
dir=$(cd "$1" && pwd)
cd "$(dirname "$0")/.."

version=$(sed -n 's/^  VERSION \([0-9][0-9.]*\)$/\1/p' CMakeLists.txt | head -n1)
if [ -z "$version" ]; then
  echo "$0: no project(VERSION) in CMakeLists.txt" >&2
  exit 1
fi
name="libkamak-$version"

# tar.umask is pinned because it changes the file modes in the archive, gzip -n leaves out the
# time stamp.
git -c tar.umask=0002 archive --format=tar --prefix="$name/" HEAD | gzip -6 -n > "$dir/$name.tar.gz"
# The SBOM's creation time is the commit time.
cmake "-DOUT=$dir/$name.spdx.json" "-DARCHIVE=$dir/$name.tar.gz" -P scripts/sbom.cmake
(cd "$dir" && sha256sum "$name.tar.gz" "$name.spdx.json" > SHA256SUMS)
