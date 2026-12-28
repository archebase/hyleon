#!/usr/bin/env bash
# Build the hyleon-python wheel with libhyleon.so and libduckdb.so bundled.
set -euo pipefail

usage() {
  cat <<'USAGE'
usage: scripts/build_wheel.sh [--lib PATH] [--duckdb-lib PATH] [--out DIR]
                             [--version VERSION] [--platform-tag TAG]

Build hyleon-python into a wheel that carries the Hyleon runtime libraries.

  --lib PATH           libhyleon.so from the Hyleon SDK build; default HYLEON_LIBHYLEON_PATH
  --duckdb-lib PATH    libduckdb.so that libhyleon.so links; default HYLEON_LIBDUCKDB_PATH
  --out DIR            wheel output directory, default dist
  --version VERSION    PEP 440 release version stamped into the wheel; default
                       HYLEON_PYTHON_VERSION, then hyleon/_version.py
  --platform-tag TAG   wheel platform tag; default HYLEON_PYTHON_PLATFORM_TAG,
                       then manylinux_2_36_x86_64
  -h, --help           show this help

The platform tag states the release ABI baseline (glibc 2.36, GLIBCXX 3.4.30,
CXXABI 1.3.13). Building the libraries on a newer glibc is a release error, not a
tag to change.

The wheel is copied without Python bytecode and validated with check_wheel.py before
the script returns: every entry is listed in RECORD with a matching digest and size,
no bytecode is shipped, and both native libraries are present.

Example:
  cmake --build build/release --target hyleon
  scripts/build_wheel.sh ${BS}--lib build/release/src/hyleon/libhyleon.so ${BS}
      --duckdb-lib build/release/vendor/duckdb/src/libduckdb.so ${BS}
      --version 0.1.0rc1 ${BS}
      --out dist
USAGE
}

lib_path=""
duckdb_path=""
out_dir="dist"
version="${HYLEON_PYTHON_VERSION:-}"
platform_tag="${HYLEON_PYTHON_PLATFORM_TAG:-manylinux_2_36_x86_64}"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --lib) lib_path="$2"; shift 2 ;;
    --duckdb-lib) duckdb_path="$2"; shift 2 ;;
    --out) out_dir="$2"; shift 2 ;;
    --version) version="$2"; shift 2 ;;
    --platform-tag) platform_tag="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "build_wheel.sh: error: unknown argument $1" >&2; usage >&2; exit 2 ;;
  esac
done

repo_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
lib_path="${lib_path:-${HYLEON_LIBHYLEON_PATH:-}}"
duckdb_path="${duckdb_path:-${HYLEON_LIBDUCKDB_PATH:-}}"
for pair in "libhyleon.so:${lib_path}" "libduckdb.so:${duckdb_path}"; do
  name="${pair%%:*}"
  path="${pair#*:}"
  if [[ -z "$path" || ! -f "$path" ]]; then
    echo "build_wheel.sh: error: $name not found; pass --lib/--duckdb-lib or set HYLEON_LIBHYLEON_PATH/HYLEON_LIBDUCKDB_PATH" >&2
    exit 1
  fi
done
if ! command -v python3 >/dev/null 2>&1; then
  echo "build_wheel.sh: error: python3 is required" >&2
  exit 1
fi

if [[ -z "$version" ]]; then
  version="$(sed -n 's/^__version__ = "\(.*\)"$/\1/p' "${repo_root}/hyleon/_version.py")"
fi
if [[ ! "$version" =~ ^[0-9]+(\.[0-9]+)*((a|b|rc)[0-9]+)?(\.post[0-9]+)?(\.dev[0-9]+)?(\+[a-z0-9]+(\.[a-z0-9]+)*)?$ ]]; then
  echo "build_wheel.sh: error: version is not PEP 440: $version" >&2
  exit 1
fi
if [[ ! "$platform_tag" =~ ^(manylinux_[0-9]+_[0-9]+|linux)_[a-z0-9_]+$ ]]; then
  echo "build_wheel.sh: error: unsupported platform tag: $platform_tag" >&2
  exit 1
fi

# Build from a copy so the release version is stamped without touching the checkout.
build_root="$(mktemp -d "${TMPDIR:-/tmp}/hyleon-python-build.XXXXXX")"
trap 'rm -rf "$build_root"' EXIT
cp "${repo_root}/setup.py" "${repo_root}/pyproject.toml" "${repo_root}/README.md" "$build_root/"
cp -a "${repo_root}/hyleon" "$build_root/hyleon"
find "$build_root/hyleon" -type d -name __pycache__ -prune -exec rm -rf {} +
find "$build_root/hyleon" -type f -name '*.pyc' -delete
printf '__version__ = "%s"\n' "$version" >"$build_root/hyleon/_version.py"

target_dir="${build_root}/hyleon/lib"
mkdir -p "$target_dir" "$out_dir"
cp "$lib_path" "$target_dir/libhyleon.so"
cp "$duckdb_path" "$target_dir/libduckdb.so"

# libhyleon.so resolves libduckdb.so through RUNPATH; make it look next to itself so
# the wheel works from site-packages regardless of the build tree.
if command -v patchelf >/dev/null 2>&1; then
  patchelf --set-rpath '$ORIGIN' "$target_dir/libhyleon.so"
else
  echo "build_wheel.sh: warning: patchelf not found; libhyleon.so keeps its build-tree RUNPATH" >&2
fi

mkdir -p "$out_dir"
out_dir="$(cd "$out_dir" && pwd)"
PYTHONDONTWRITEBYTECODE=1 HYLEON_PYTHON_PLATFORM_TAG="$platform_tag" python3 -m pip wheel --no-deps --wheel-dir "$out_dir" "$build_root"

wheel="$out_dir/hyleon_python-$version-py3-none-$platform_tag.whl"
if [[ ! -f "$wheel" ]]; then
  echo "build_wheel.sh: error: expected $wheel; the wheel tag or version did not match the request" >&2
  ls -1 "$out_dir"/hyleon_python-*.whl >&2 || true
  exit 1
fi
python3 "$repo_root/scripts/check_wheel.py" "$wheel" || {
  echo "build_wheel.sh: error: the built wheel failed validation: $wheel" >&2
  exit 1
}
echo "build_wheel.sh: wheel written to $wheel"
