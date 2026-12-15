#!/bin/bash -eu
# SPDX-License-Identifier: Apache-2.0
#
# OSS-Fuzz build of the fuzz targets in fuzz/. The build environment provides $CC, $CXX, $CFLAGS,
# $CXXFLAGS, $LIB_FUZZING_ENGINE, $SRC, $WORK and $OUT; OSS-Fuzz's projects/libkamak/build.sh runs
# this script (see fuzz/oss-fuzz/README.md).
#
# If $SRC/curl holds a curl source tree, it is built first with the same flags, as a static
# library with HTTP as its only protocol. fuzz_oauth then also covers the OAuth client's discovery
# documents, and every line is instrumented, as MemorySanitizer needs. Without it, libkamak is
# built without libcurl.
#
# Writes to $OUT, for each fuzz/fuzz_<name>.c: the target fuzz_<name>, its seed corpus
# fuzz_<name>_seed_corpus.zip, and its dictionary fuzz_<name>.dict if fuzz/ has one.

root=$(cd "$(dirname "$0")/../.." && pwd)
jobs=$(nproc)

curl_args=(-DKAMAK_WITH_CURL=OFF)
if [ -d "$SRC/curl" ]; then
  cmake -S "$SRC/curl" -B "$WORK/curl-build" \
    -DCMAKE_BUILD_TYPE=None -DCMAKE_INSTALL_PREFIX="$WORK/curl" -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF \
    -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF \
    -DCURL_ENABLE_SSL=OFF -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DUSE_LIBIDN2=OFF \
    -DUSE_NGHTTP2=OFF -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF \
    -DCURL_DISABLE_LDAP=ON -DCURL_DISABLE_LDAPS=ON -DCURL_DISABLE_FTP=ON -DCURL_DISABLE_FILE=ON \
    -DCURL_DISABLE_DICT=ON -DCURL_DISABLE_GOPHER=ON -DCURL_DISABLE_IMAP=ON -DCURL_DISABLE_MQTT=ON \
    -DCURL_DISABLE_POP3=ON -DCURL_DISABLE_RTSP=ON -DCURL_DISABLE_SMTP=ON -DCURL_DISABLE_IPFS=ON \
    -DCURL_DISABLE_TELNET=ON -DCURL_DISABLE_TFTP=ON
  cmake --build "$WORK/curl-build" -j"$jobs"
  cmake --install "$WORK/curl-build"
  curl_args=(-DKAMAK_WITH_CURL=ON -DCMAKE_PREFIX_PATH="$WORK/curl")
fi

# Build type None: only the environment's flags, so assertions stay on and nothing overrides the
# optimisation level. Hardening flags are left out: zero-initialised locals would hide the
# uninitialised reads MemorySanitizer looks for.
cmake -S "$root" -B "$WORK/kamak-build" \
  -DCMAKE_BUILD_TYPE=None -DKAMAK_BUILD_FUZZERS=ON -DKAMAK_FUZZ_ENGINE=external \
  -DKAMAK_FUZZ_LINK_FLAGS="$LIB_FUZZING_ENGINE" -DKAMAK_BUILD_TESTS=OFF \
  -DKAMAK_BUILD_EXAMPLES=OFF -DKAMAK_INSTALL=OFF -DKAMAK_ENABLE_HARDENING=OFF \
  "${curl_args[@]}"
cmake --build "$WORK/kamak-build" -j"$jobs"

# Seed corpora, as fuzz/CMakeLists.txt lists them. Files are named by content, so that seeds
# from different directories cannot collide.
for src in "$root"/fuzz/fuzz_*.c; do
  target=$(basename "$src" .c)
  name=${target#fuzz_}
  cp "$WORK/kamak-build/fuzz/$target" "$OUT/"
  if [ -f "$root/fuzz/$target.dict" ]; then
    cp "$root/fuzz/$target.dict" "$OUT/"
  fi

  seeds=("$root/fuzz/corpus/$name"/*)
  case $name in
    json) seeds+=("$root"/spec/2026-07-28/examples/*/*.json) ;;
    text) seeds+=("$root"/fuzz/corpus/json/*) ;;
  esac
  dir="$WORK/seeds/$target"
  rm -rf "$dir"
  mkdir -p "$dir"
  for f in "${seeds[@]}"; do
    cp "$f" "$dir/$(sha1sum < "$f" | cut -c1-40)"
  done
  rm -f "$OUT/${target}_seed_corpus.zip"
  (cd "$dir" && zip -q -r "$OUT/${target}_seed_corpus.zip" .)
done
