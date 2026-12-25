#!/usr/bin/env bash
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
out="${1:?usage: build_library.sh <output directory> [duckdb include directory] [add offset]}"
include="${2:-$repo/vendor/duckdb/src/include}"
offset="${3:-}"
mkdir -p "$out"

build_dir="$out/library-build"
cmake -S "$here" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release \
  -DHYLEON_UDF_SDK_DIR="$repo/sdk" -DHYLEON_UDF_INCLUDE_DIR="$include" \
  ${offset:+-DHYLEON_UDF_TEST_OFFSET="$offset"} > /dev/null
cmake --build "$build_dir" --target hyleon_test_udf --target hyleon_test_udf_twin > /dev/null

primary=""
for target in hyleon_test_udf hyleon_test_udf_twin; do
  built="$build_dir/$target.duckdb_extension"
  if [[ ! -f "$built" ]]; then
    echo "the function library $target was not built" >&2
    exit 1
  fi
  cp "$built" "$out/"
  primary="${primary:-$out/$(basename "$built")}"
done
echo "$primary"
