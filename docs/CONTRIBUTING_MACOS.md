# Contributing on macOS

Hyleon builds and runs on Apple Silicon macOS; the same `macos` preset is available on Intel, but local macOS is not covered by CI. This guide covers the macOS host path; shared conventions and CI policy live in [CONTRIBUTING.md](../.github/CONTRIBUTING.md) and [CI.md](CI.md).

## Overview

- **Build and run**: Apple Clang, vcpkg and rustup; the built-in DuckDB metadata store with a local disk catalog.
- **Verify**: unit, integration, PostgreSQL metadata and pg_regress tests, then the full-check suite. This layer adds `uv`, `flock`, LLVM 18, GCC 13 and `ruff`; the Linux dev image is authoritative for exact CI versions and include-cleaner mappings.
- **Path**: [Host tools](#host-tools) → [Build and run](#build-and-run) → [Tests](#tests) → [Full checks](#full-checks); reference: [Platform notes](#platform-notes), [Troubleshooting](#troubleshooting), [China mirrors](#china-mirrors).

## Host tools

Install [Homebrew](https://brew.sh), then the host packages and put the keg-only tools on `PATH`:

```bash
xcode-select --install
brew install cmake ninja pkg-config autoconf automake libtool nasm \
  rustup python@3.12 postgresql@16 bash
export PATH="$HOME/.local/bin:$(brew --prefix rustup)/bin:$(brew --prefix postgresql@16)/bin:$(brew --prefix python@3.12)/libexec/bin:$(brew --prefix)/bin:$PATH"
```

Add the `export PATH=...` line to `~/.zshrc` and open a new shell. Homebrew's `bin` must precede `/bin` so scripts find Bash 5 (macOS ships Bash 3.2). Verify:

```bash
cmake --version && ninja --version && clang++ --version
python3 --version && psql --version && bash --version
```

Use `rustup`, not Homebrew `rust`: the Lance crate pins its toolchain in `src/physical_ai/lance/rust-toolchain.toml`. The first Cargo invocation installs it; see [Build and run](#build-and-run) for the pre-download command.

### Test and full-check tools

The test and full-check layers add `llvm@18`, `gcc@13`, `ruff`, `uv` and `flock`. Put LLVM 18 ahead of any other clang-tidy:

```bash
brew install llvm@18 gcc@13 ruff uv flock
export PATH="$(brew --prefix llvm@18)/bin:$PATH"
```

LLVM 18 supplies clang-format 18 and clang-tidy 18. GCC 13 supplies libstdc++ headers that clang-tidy 18 can parse; the current Apple SDK's libc++ headers are newer than it. `scripts/check.sh` prepares an analysis-only compilation database with the SDK sysroot, GCC 13 headers and no binary PCH; the normal build keeps Apple Clang and its PCH. `uv` and `ruff` drive the Python checks and pgwire tests, and `flock` serializes pg_regress. Re-run `cmake --preset macos` after installing these tools so the check targets are created.

The cppcheck gate is calibrated to 2.13.0 from the Ubuntu 24.04 dev image; current Homebrew cppcheck may report extra warnings. Build the matching version and export it for the gate:

```bash
CPPCHECK_VERSION=2.13.0
TOOLS_DIR="${TMPDIR:-/tmp}/hyleon-tools"
REPO_ROOT="$PWD"
mkdir -p "$TOOLS_DIR"
cd "$TOOLS_DIR"
curl -fL --retry 3 -o "cppcheck-${CPPCHECK_VERSION}.tar.gz" \
  "https://github.com/danmar/cppcheck/archive/refs/tags/${CPPCHECK_VERSION}.tar.gz"
tar xzf "cppcheck-${CPPCHECK_VERSION}.tar.gz"
make -C "cppcheck-${CPPCHECK_VERSION}" -j"$(sysctl -n hw.ncpu)" cppcheck
export CPPCHECK="$TOOLS_DIR/cppcheck-${CPPCHECK_VERSION}/cppcheck"
cd "$REPO_ROOT"
```

## Build and run

```bash
git clone --recurse-submodules https://github.com/archebase/hyleon.git
cd hyleon
(cd src/physical_ai/lance && rustup show)
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
cmake --preset macos
cmake --build build/macos --target hyleon_server hyleon_tests
```

`macos` is a Release preset using vcpkg's host triplet; the Linux `release`, `asan` and `ubsan` presets are not used here. It sets `DISABLE_VPTR_SANITIZER=ON` and `HYLEON_BUILD_PRESET=macos` so CMake check targets use `build/macos`. The first configure/build populates vcpkg and builds the Lance crate; expect about 30 GB and 20-30 minutes, with C++ in `build/macos` and Rust in `build/cargo`. The `rustup show` step pre-downloads the pinned toolchain before the build.

The example configuration uses the built-in DuckDB metadata store and no object store. Start the server from the repository root, then create a local-disk catalog and connect:

```bash
./build/macos/src/hyleon_server/hyleon-server --config config.example.toml
```

```bash
psql -h 127.0.0.1 -p 5432 -U hyleon -d system \
  -c "CREATE DATABASE IF NOT EXISTS hyleon LOCATION '/tmp/hyleon-data';"
psql -h 127.0.0.1 -p 5432 -U hyleon -d hyleon
```

The metadata file is `/tmp/hyleon-metadata.duckdb`, the catalog data is under `/tmp/hyleon-data`, and no PostgreSQL server or object-store account is required. The [README quick start](../README.md#quick-start) has a first query.

## Tests

Run the unit suite:

```bash
ctest --preset macos -L unit --output-on-failure
```

`metadata_store` uses DuckDB by default and skips PostgreSQL unless a DSN is configured. To exercise both backends, start the temporary PostgreSQL 16 instance, require PostgreSQL and run the suite (or use `-R '^metadata_store$'` for just that target):

```bash
eval "$(scripts/postgres.sh start)"
export HYLEON_METADATA_TEST_REQUIRE_POSTGRES=1
ctest --preset macos -L unit --output-on-failure
scripts/postgres.sh stop
```

`scripts/postgres.sh` exports `LC_ALL=C` (macOS PostgreSQL otherwise aborts at startup with "postmaster became multithreaded during startup") and keeps its cluster under `$TMPDIR/hyleon-postgres`.

### Integration tests and pg_regress

Homebrew PostgreSQL ships `psql`, `initdb` and `pg_ctl` but not `pg_regress`. Build the matching driver from PostgreSQL 16 source, pointing `--prefix` at Homebrew's installation so it finds `psql`; do not `make install`.

```bash
PG_BUILD_DIR="${TMPDIR:-/tmp}/hyleon-pg-build"
REPO_ROOT="$PWD"
mkdir -p "$PG_BUILD_DIR"
cd "$PG_BUILD_DIR"
PG_VERSION="$(psql --version | awk '{print $3}')"
curl -fL --retry 3 -o "postgresql-${PG_VERSION}.tar.bz2" \
  "https://ftp.postgresql.org/pub/source/v${PG_VERSION}/postgresql-${PG_VERSION}.tar.bz2"
tar xjf "postgresql-${PG_VERSION}.tar.bz2"
cd "postgresql-${PG_VERSION}"
LC_ALL=C LANG=C ./configure --prefix="$(brew --prefix postgresql@16)" \
  --without-readline --without-zlib --without-icu --without-openssl --without-ldap \
  --without-python --without-perl --without-tcl --without-libxml --without-libxslt
LC_ALL=C LANG=C make -C src/test/regress pg_regress
export HYLEON_PG_REGRESS="$PG_BUILD_DIR/postgresql-${PG_VERSION}/src/test/regress/pg_regress"
cd "$REPO_ROOT"
```

Run the suites through the runner or CTest; the pgwire tests use `uv` and Python 3.12:

```bash
./scripts/run_integration.sh pg_regress build/macos/src/hyleon_server/hyleon-server
./scripts/run_integration.sh pgwire build/macos/src/hyleon_server/hyleon-server
ctest --preset macos -L integration --output-on-failure
```

pg_regress uses `/tmp/hyleon-pg-regress` and its lock; run it through the runner, not in parallel. On standard macOS, `/tmp` and `/etc` resolve to `/private/...`; the runner uses `expected-darwin` for cases that print resolved paths and falls back to the normal expected files when those resolutions differ. Update both transcripts when changing such a case. See [integration_test/README.md](../integration_test/README.md#platform-specific-output).

## Full checks

The full-check workflow runs static checks, Rust checks and tests separately. From the repository root after the build:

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

The CMake targets pass `HYLEON_BUILD_PRESET=macos` themselves; export it if you call `scripts/check.sh` directly. `hyleon_check_cppcheck` scans changed translation units from the diff base and falls back to the whole `src/` tree when none is available. Tidy and include-cleaner are incremental by default; the tidy command above sets `HYLEON_TIDY_FULL_ANALYSIS=1` for a full tidy. The cppcheck gate expects the pinned 2.13.0 binary. The include-cleaner header mappings are calibrated to the Linux dev image; on macOS, Apple-SDK mapping differences can appear, so use the dev image for the authoritative include-cleaner verdict.

## Platform notes

- Local storage paths are canonicalized with `weakly_canonical`, so `/tmp/...` and `/etc/...` appear as `/private/...`. This detects aliases of the same physical directory; `SHOW DATABASES` reporting `/private/tmp/hyleon-data` is expected.
- The Lance crate enables DataFusion `recursive_protection`; macOS's small default thread stack overflows on deep plans without it. Keep it when updating DataFusion or Lance.
- Apple libc++ lacks the C++20 `std::atomic<std::shared_ptr>` specialization; `ai_provider_gate.cpp` has a mutex-backed fallback. Keep it.
- libc++'s small-string optimization can invalidate moved `std::string_view`s; `SqlText` stores its SQL before tokenizing. Keep that ordering.
- The full static link exceeds Apple ld's compact-unwind table limit and repeats several static libraries. `cmake/hyleon_project.cmake` passes Apple ld's `-no_warn_duplicate_libraries` and `-no_warn_eh_frame_too_large`; those warnings are expected.
- FFmpeg's arm64 swscale/MJPEG output differs from x86_64 by one digest in the stereo characterization test; the test pins both digests.

## Troubleshooting

- **CMake cannot find Cargo**: `cmake --preset macos` records `CARGO_BIN` from `PATH`. Ensure the rustup `bin` is on `PATH`, remove `build/macos/CMakeCache.txt` and reconfigure, or pass `-DCARGO_BIN` once.
- **`declare -A: invalid option`**: a check script ran under macOS Bash 3.2. Put Homebrew's `bin` before `/bin` on `PATH`, open a new shell and rerun.
- **A check target is missing or clang-tidy cannot read the PCH/libc++ headers**: install `llvm@18` and `gcc@13`, put `llvm@18`'s `bin` first on `PATH` and reconfigure. Do not point clang-tidy at `build/macos`; the check targets prepare the analysis database.
- **The Rust build fails in `ethnum`**: Cargo is using Homebrew rust. Fix `PATH`, open a new shell and rebuild; the toolchain file under `src/physical_ai/lance/` is authoritative.
- **`The Rust archive cannot be built for universal macOS`**: do not set `CMAKE_OSX_ARCHITECTURES` to more than one architecture; the Lance static library targets the host architecture only.
- **PostgreSQL test helper does not start**: inspect the log under `$TMPDIR/hyleon-postgres`, export `LC_ALL=C` if you start PostgreSQL manually, and stop a stale cluster with `scripts/postgres.sh stop`.
- **`pg_regress: .../bin/psql: No such file or directory`**: pg_regress was built with a different prefix. Reconfigure with `--prefix="$(brew --prefix postgresql@16)"`, remove the `src/test/regress` objects and binary, rebuild and update `HYLEON_PG_REGRESS`.

## China mirrors

If downloads are slow, configure mirrors before the first configure or tool install:

- Rust toolchain: `export RUSTUP_DIST_SERVER=https://rsproxy.cn` and `export RUSTUP_UPDATE_ROOT=https://rsproxy.cn/rustup`. `.cargo/config.toml` already uses the rsproxy sparse index.
- uv/PyPI: `export UV_DEFAULT_INDEX=https://pypi.tuna.tsinghua.edu.cn/simple`; the pgwire driver project also declares Tsinghua as its default index.
- Homebrew: set `HOMEBREW_API_DOMAIN`, `HOMEBREW_BOTTLE_DOMAIN`, `HOMEBREW_BREW_GIT_REMOTE` and `HOMEBREW_CORE_GIT_REMOTE` to a mirror that publishes bottles. USTC values are `https://mirrors.ustc.edu.cn/homebrew-bottles/api`, `https://mirrors.ustc.edu.cn/homebrew-bottles`, `https://mirrors.ustc.edu.cn/brew.git` and `https://mirrors.ustc.edu.cn/homebrew-core.git`; check the mirror's current instructions if paths change.
- PostgreSQL source: replace the `ftp.postgresql.org` URL above with a regional mirror, for example `https://mirrors.aliyun.com/postgresql/source/v${PG_VERSION}/postgresql-${PG_VERSION}.tar.bz2`.
- vcpkg: if a port stalls, the configure log names the URL. Fetch that archive, verify the SHA512 in the port, place it in `vendor/vcpkg/downloads/` under the expected filename and rerun configure; vcpkg resumes from the cache. Keep the manifest and port versions authoritative.
- cppcheck: fetch the 2.13.0 archive through a GitHub mirror, or run the cppcheck gate in the Linux dev image.

Before opening a pull request, run the tests and check targets relevant to your change and record the commands and results in the PR. Follow [CONTRIBUTING.md](../.github/CONTRIBUTING.md#conventions) for commit and review conventions.
