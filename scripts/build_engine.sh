#!/usr/bin/env bash
# Build the libyeptris shared library from the engine checkout named by
# ENGINE_SRC and print its path on the LAST stdout line.
#
# Contract: leptris/.github docs/runtime-native-release.md §3.2. The
# shared rust-crate-ci.yml checks the engine out at the SSOT engine tag
# (v<engine_version>), runs this script, and exports the printed path as
# YEPTRIS_LIB_PATH for cargo build/test/clippy (build.rs links it).
#
#   ENGINE_SRC=/path/to/yeptris bash scripts/build_engine.sh
#
# The cmake build tree lives outside both the engine checkout and this
# repository (a scratch directory under TMPDIR, or ENGINE_BUILD_DIR).
set -euo pipefail

: "${ENGINE_SRC:?ENGINE_SRC must name the libyeptris checkout (the engine source tree)}"
if [ ! -d "$ENGINE_SRC" ]; then
  echo "build_engine.sh: ENGINE_SRC is not a directory: $ENGINE_SRC" >&2
  exit 1
fi

if [ -n "${ENGINE_BUILD_DIR:-}" ]; then
  build_dir="$ENGINE_BUILD_DIR"
  mkdir -p "$build_dir"
else
  build_dir="$(mktemp -d "${TMPDIR:-/tmp}/yeptris-engine-build.XXXXXX")"
fi

cmake -S "$ENGINE_SRC" -B "$build_dir" \
  -DCMAKE_BUILD_TYPE=Release \
  -DYEPTRIS_BUILD_SHARED=ON -DYEPTRIS_BUILD_STATIC=OFF \
  -DBUILD_TESTING=OFF -DYEPTRIS_BUILD_CLI=OFF \
  -DYEPTRIS_BUILD_BENCHMARKS=OFF
cmake --build "$build_dir" --config Release --parallel

lib=""
for candidate in \
  "$build_dir/src/libyeptris.dylib" \
  "$build_dir/src/libyeptris.so" \
  "$build_dir/libyeptris.dylib" \
  "$build_dir/libyeptris.so"; do
  if [ -e "$candidate" ]; then
    lib="$candidate"
    break
  fi
done
if [ -z "$lib" ]; then
  lib="$(find "$build_dir" \( -name 'libyeptris.dylib' -o -name 'libyeptris.so' \) -print -quit 2>/dev/null || true)"
fi
if [ -z "$lib" ]; then
  echo "build_engine.sh: no libyeptris shared library under $build_dir" >&2
  exit 1
fi

printf '%s\n' "$lib"
