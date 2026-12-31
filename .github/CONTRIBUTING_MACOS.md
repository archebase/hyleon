# Contributing on macOS

Hyleon builds and runs on Apple Silicon macOS; the `macos` preset is available on Intel but is not CI-covered. Shared conventions and CI policy live in [CONTRIBUTING.md](CONTRIBUTING.md) and [CI.md](../docs/CI.md). The Linux dev image is authoritative for exact CI tool versions and include-cleaner mappings.

## Overview

- Build and run: Apple Clang, vcpkg and rustup; the built-in DuckDB metadata store with a local disk catalog.
- Verify: unit and PostgreSQL metadata tests, integration/pg_regress, then the full-check suite.
- Flow: [Host tools](#host-tools) → [Build and run](#build-and-run) → [Tests](#tests) → [Full checks](#full-checks); optional [mirrors](#mirrors).

## Host tools

```bash
xcode-select --install
brew install cmake ninja pkg-config autoconf automake libtool nasm \
  rustup python@3.12 postgresql@16 bash uv flock llvm@18 gcc@13 ruff
export PATH="$HOME/.local/bin:$(brew --prefix rustup)/bin:$(brew --prefix postgresql@16)/bin:$(brew --prefix python@3.12)/libexec/bin:$(brew --prefix)/bin:$PATH"
```

Use rustup, not Homebrew rust; keep Homebrew's `bin` ahead of `/bin` for Bash 5. The Rust toolchain is pinned in `src/physical_ai/lance/rust-toolchain.toml`.

## Build and run

```bash
git clone --recurse-submodules https://github.com/archebase/hyleon.git
cd hyleon
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
cmake --preset macos
cmake --build build/macos --target hyleon_server hyleon_tests
```

Use the `macos` preset for local builds and checks. The example configuration uses the built-in DuckDB metadata store and a local disk catalog:

```bash
./build/macos/src/hyleon_server/hyleon-server --config config.example.toml
```

In another terminal, create the catalog and connect:

```bash
psql -h 127.0.0.1 -p 5432 -U hyleon -d system -c "CREATE DATABASE IF NOT EXISTS hyleon LOCATION '/tmp/hyleon-data';"
psql -h 127.0.0.1 -p 5432 -U hyleon -d hyleon
```

The [README quick start](../README.md#quick-start) has a first query.

## Tests

```bash
ctest --preset macos -L unit --output-on-failure
```

For both metadata backends, start the helper, require PostgreSQL and rerun the suite:

```bash
eval "$(scripts/postgres.sh start)"
export HYLEON_METADATA_TEST_REQUIRE_POSTGRES=1
ctest --preset macos -L unit --output-on-failure
scripts/postgres.sh stop
```

Build `pg_regress` from the matching PostgreSQL 16 source with `--prefix="$(brew --prefix postgresql@16)"`, export `HYLEON_PG_REGRESS` to the resulting binary, then run:

```bash
ctest --preset macos -L integration --output-on-failure
```

See the [integration test README](../integration_test/README.md) for the runner and the Darwin expected-output layout.

## Full checks

After the normal build, add LLVM 18 for the check tools and reconfigure:

```bash
export PATH="$(brew --prefix llvm@18)/bin:$PATH"
cmake --preset macos
```

Use LLVM 18 and GCC 13; set `CPPCHECK` to 2.13.0 to match the Linux dev image. Then run:

```bash
cmake --build build/macos --target \
  hyleon_check_format hyleon_check_tidy_options hyleon_check_python_sdk \
  hyleon_check_rust_deps hyleon_check_rust_ffi hyleon_check_nolint
cmake --build build/macos --target hyleon_check_cppcheck
HYLEON_TIDY_FULL_ANALYSIS=1 cmake --build build/macos --target hyleon_check_tidy_diff
cmake --build build/macos --target hyleon_check_include_cleaner
cmake --build build/macos --target hyleon_test_rust hyleon_check_rust_clippy hyleon_check_rust_fmt
python3 scripts/check_markdown.py
```

## Compatibility

Preserve the existing macOS compatibility guards and their tests when touching Darwin/libc++-specific code; the code and tests record the details.

## Mirrors

For slow downloads in China:

```bash
export RUSTUP_DIST_SERVER=https://rsproxy.cn
export RUSTUP_UPDATE_ROOT=https://rsproxy.cn/rustup
export UV_DEFAULT_INDEX=https://pypi.tuna.tsinghua.edu.cn/simple
export HOMEBREW_API_DOMAIN=https://mirrors.ustc.edu.cn/homebrew-bottles/api
export HOMEBREW_BOTTLE_DOMAIN=https://mirrors.ustc.edu.cn/homebrew-bottles
export HOMEBREW_BREW_GIT_REMOTE=https://mirrors.ustc.edu.cn/brew.git
export HOMEBREW_CORE_GIT_REMOTE=https://mirrors.ustc.edu.cn/homebrew-core.git
```

For PostgreSQL source use a regional mirror; for vcpkg/cppcheck mirror the URL in the build log.

Before opening a PR, run the tests and checks relevant to your change and record the commands and results. Follow [CONTRIBUTING.md](CONTRIBUTING.md#conventions).
