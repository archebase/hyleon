# Contributing on macOS

This guide is the macOS host path for building, running and verifying Hyleon. It supplements
[CONTRIBUTING.md](../.github/CONTRIBUTING.md), which covers repository conventions and review. The
`macos` preset is the supported local path on Apple Silicon (arm64). Intel Macs use the same
preset, but the local macOS path is not covered by CI.

## Host prerequisites

The macOS preset produces a local development build, not release packages. You need:

- macOS with Xcode Command Line Tools, which provide Apple Clang and the SDK.
- Homebrew.
- CMake 3.28+, Ninja and a C++20 compiler.
- Rust through rustup. The Lance crate pins the toolchain in
  `src/physical_ai/lance/rust-toolchain.toml`.
- Python 3.12+. The Python SDK itself needs 3.11+, but the pgwire driver tests require 3.12+.
- PostgreSQL 16 client and server tools. The integrated server path uses the built-in DuckDB
  metadata store and needs `psql` only; the PostgreSQL metadata tests and pg_regress need the
  PostgreSQL 16 tools.
- Bash 5. The repository check scripts use associative arrays; macOS `/bin/bash` is 3.2.
- About 30 GB of free disk space for vcpkg, Rust and the build trees, plus about 2 GB for the
  optional `llvm@18` and `gcc@13` full-check toolchain. The first build takes 20-30 minutes.

## Install the host tools

```bash
xcode-select --install
brew install cmake ninja pkg-config autoconf automake libtool nasm \
  rustup python@3.12 postgresql@16 bash
```

Put the Homebrew tools that are not linked into the default `PATH` ahead of the system
directories, and put `$HOME/.local/bin` first for user-installed tools. Add this line
to your shell profile (`~/.zshrc` for the default macOS shell), then open a new shell or source
the file:

```bash
export PATH="$HOME/.local/bin:$(brew --prefix rustup)/bin:$(brew --prefix postgresql@16)/bin:$(brew --prefix python@3.12)/libexec/bin:$(brew --prefix)/bin:$PATH"
```

`$(brew --prefix)/bin` must come before `/bin` so `#!/usr/bin/env bash` finds Bash 5. Verify the
commands resolve to the expected tools:

```bash
cmake --version
ninja --version
clang++ --version
python3 --version
psql --version
bash --version
```

Do not install Homebrew's `rust` formula for Hyleon. Use the `rustup` shims so Cargo sees the
pinned toolchain; Homebrew's rolling Rust has failed to build the pinned Lance dependency graph.
The first Cargo invocation reads `src/physical_ai/lance/rust-toolchain.toml` and installs the
pinned toolchain. To download it before the first build:

```bash
(cd src/physical_ai/lance && rustup show)
```

### Tools for the full check suite

The server build and unit tests need only the tools above. Formatting, clang-tidy, cppcheck,
include-cleaner and the pgwire driver tests need these additional packages and the pinned
cppcheck build below:

```bash
brew install llvm@18 gcc@13 ruff uv flock
export PATH="$(brew --prefix llvm@18)/bin:$PATH"
```

`llvm@18` is keg-only, so put its `bin` ahead of any other clang-tidy on `PATH`. It provides
clang-format 18, clang-tidy 18 and run-clang-tidy. `gcc@13` is also keg-only; it provides the
libstdc++ headers that clang-tidy 18 uses on macOS. GCC 13's libstdc++ supports the C++20 features
Hyleon uses and is parseable by clang-tidy 18, while the current Apple SDK's libc++ headers are
newer than clang-tidy 18 can parse. `scripts/check.sh` therefore prepares an analysis compilation
database with the SDK sysroot, GCC 13's libstdc++ headers and no binary PCH. It marks vendored
third-party headers as system headers, so clang-tidy reports on Hyleon sources. The normal build
keeps using Apple Clang and its PCH.

The codebase formats with clang-format 18 and analyzes with clang-tidy 18. `hyleon_check_include_cleaner`
uses clang-tidy's `misc-include-cleaner` check, so no separate include-cleaner binary is
required. `uv` and `ruff` support the Python checks and the pgwire driver tests; `uv` installs
the driver dependencies from `integration_test/driver/pyproject.toml`. `flock` serializes
concurrent pg_regress runs. `sccache` is optional; the check scripts use it when it is present,
but the build and checks work without it. If you already configured `build/macos`, rerun
`cmake --preset macos` after installing these tools so CMake creates the check targets.

The cppcheck gate baseline is calibrated against cppcheck 2.13.0 from the Ubuntu 24.04 dev
image. The current Homebrew cppcheck may be newer and report additional warnings. Build the
matching analyzer and export its path so the gate uses it:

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

Export `CPPCHECK` in the same shell before running `hyleon_check_cppcheck` or
`scripts/check.sh cppcheck`; the CMake target inherits it. The Linux dev image remains the
authoritative environment for the exact CI cppcheck, clang-tidy and clang-format versions.

## Bootstrap, build and run

```bash
git clone --recurse-submodules https://github.com/archebase/hyleon.git
cd hyleon
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
cmake --preset macos
cmake --build build/macos --target hyleon_server hyleon_tests
```

The `macos` preset is a Release build using vcpkg's host triplet (arm64-osx on Apple Silicon). The
first configure installs the vcpkg manifest dependencies (OpenSSL, curl, FFmpeg, gRPC, libpq, and
others) and can take several minutes. The first build downloads and compiles the pinned Rust
toolchain and the Lance crate; expect 10+ minutes. The build trees are `build/macos` for C++ and
`build/cargo` for Rust.

The `release`, `asan` and `ubsan` presets target the Linux x64 CI image and are not used on
macOS. The `macos` preset sets `DISABLE_VPTR_SANITIZER=ON` because the Linux sanitizer presets do
not apply to this host, and it sets `HYLEON_BUILD_PRESET=macos` so the check scripts select the
same build directory.

The example configuration runs the server with the built-in DuckDB metadata store and no object
store. Start it from the repository root:

```bash
./build/macos/src/hyleon_server/hyleon-server --config config.example.toml
```

In another terminal, create a local-disk catalog in the always-available `system` catalog, then
connect to it:

```bash
psql -h 127.0.0.1 -p 5432 -U hyleon -d system \
  -c "CREATE DATABASE IF NOT EXISTS hyleon LOCATION '/tmp/hyleon-data';"
psql -h 127.0.0.1 -p 5432 -U hyleon -d hyleon
```

```sql
CREATE TABLE telemetry (vehicle VARCHAR, speed DOUBLE);
INSERT INTO telemetry VALUES ('car-01', 12.5), ('car-02', 8.0);
SELECT vehicle, speed FROM telemetry ORDER BY speed DESC;
```

The DuckDB metadata file is `/tmp/hyleon-metadata.duckdb` and the catalog data is under
`/tmp/hyleon-data`. No PostgreSQL server or object-store account is needed for this path.

## Tests

Run the unit suite from the repository root:

```bash
ctest --preset macos -L unit --output-on-failure
```

The `metadata_store` tests use DuckDB by default and skip the PostgreSQL backend unless a DSN is
configured. To exercise both metadata backends, start the temporary PostgreSQL 16 instance from
`scripts/postgres.sh` and require the PostgreSQL backend:

```bash
eval "$(scripts/postgres.sh start)"
export HYLEON_METADATA_TEST_REQUIRE_POSTGRES=1
ctest --preset macos -R '^metadata_store$' --output-on-failure
scripts/postgres.sh stop
```

Use `ctest --preset macos -L unit --output-on-failure` with the same environment to run the
whole suite against both backends. `scripts/postgres.sh` exports `LC_ALL=C` because PostgreSQL 16
on macOS aborts at startup with "postmaster became multithreaded during startup" when the locale is
not fixed. The helper keeps its cluster under `$TMPDIR/hyleon-postgres`.

### Integration tests and pg_regress

Homebrew's `postgresql@16` ships `psql`, `initdb` and `pg_ctl` but not `pg_regress`. Build
`pg_regress` from the matching PostgreSQL 16 source. The `--prefix` is important: pg_regress
looks for `psql` under the prefix compiled into the binary, so point it at Homebrew's PostgreSQL
installation. Do not `make install`; only the test driver is needed.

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

If you change the PostgreSQL prefix and re-run configure, remove the stale `pg_regress` binary
and objects under `src/test/regress/` before rebuilding; a wrong-prefix `pg_regress` fails
with `<prefix>/bin/psql: No such file or directory`.

The integration runner needs `pg_regress`, `psql`, `flock` and the built server binary:

```bash
./scripts/run_integration.sh pg_regress build/macos/src/hyleon_server/hyleon-server
./scripts/run_integration.sh pgwire build/macos/src/hyleon_server/hyleon-server
```

`ctest --preset macos -L integration --output-on-failure` runs the same suites through CTest,
including `udf_library`, `sql_surface`, `server_cli` and `plan`. Set `HYLEON_PG_REGRESS`
before invoking CTest if `pg_regress` is not on `PATH`. The pgwire driver tests invoke `uv`
and require Python 3.12.

pg_regress uses the fixed data directory `/tmp/hyleon-pg-regress` and locks
`/tmp/hyleon-pg-regress.lock`. Do not run pg_regress directly outside the runner, and do not run
two regressions on one machine at the same time. On macOS, `/tmp` and `/etc` resolve to
`/private/tmp` and `/private/etc`. The server records the resolved storage path, and `psql`
widens table columns around it. The cases that print those paths keep a Darwin transcript under
`integration_test/regress/expected-darwin/expected/`; the runner selects it on Darwin and falls
back to `expected/` for every other case. Update both transcripts when intentionally changing such
a case. The same `/tmp` resolution is why `SHOW DATABASES` reports `/private/tmp/hyleon-data`
after creating a catalog under `/tmp/hyleon-data`; this is expected.

### Full check suite

The full-check workflow runs the static checks, the Rust checks and the tests separately. From the
repository root after the build, the static targets are:

```bash
cmake --build build/macos --target \
  hyleon_check_format hyleon_check_tidy_options \
  hyleon_check_python_sdk \
  hyleon_check_rust_deps hyleon_check_rust_ffi \
  hyleon_check_nolint
cmake --build build/macos --target hyleon_check_cppcheck
HYLEON_TIDY_FULL_ANALYSIS=1 cmake --build build/macos --target hyleon_check_tidy_diff
cmake --build build/macos --target hyleon_check_include_cleaner
cmake --build build/macos --target hyleon_test_rust hyleon_check_rust_clippy hyleon_check_rust_fmt
python3 scripts/check_markdown.py
```

The CMake targets pass `HYLEON_BUILD_PRESET=macos` to the check scripts. If you invoke
`scripts/check.sh` directly, set that variable yourself. `hyleon_check_cppcheck` scans the
changed translation units from the diff base and falls back to the whole `src/` tree when no diff
base is available. `hyleon_check_tidy_diff` is incremental by default; the
`HYLEON_TIDY_FULL_ANALYSIS=1` form above is the full-check equivalent. `hyleon_check_include_cleaner`
runs clang-tidy's include cleaner over the sources the diff selects. These checks require Bash 5
and the tools installed in the previous section. The tidy and include-cleaner targets use the
analysis compilation database prepared by `scripts/check.sh`: it carries the SDK sysroot, GCC 13's
libstdc++ headers and no binary PCH, and marks vendored headers as system headers. Install `llvm@18`
and `gcc@13`, and put `llvm@18`'s `bin` first on `PATH` as described above. On macOS the gate
skips its optional page-cache trim because `posix_fadvise` is unavailable; the analysis is unchanged.
The cppcheck gate expects the pinned 2.13.0 binary described in the tools section. The
include-cleaner gate's header mappings are calibrated to the Linux dev image. On macOS, clang-tidy
can report include-cleaner findings in code that is clean on Linux because POSIX and standard-library
headers are mapped differently; use the dev image for the authoritative include-cleaner verdict.

## Slow downloads in China

If downloads are slow, configure mirrors before the first configure or tool install:

- Rust toolchain: `export RUSTUP_DIST_SERVER=https://rsproxy.cn` and
  `export RUSTUP_UPDATE_ROOT=https://rsproxy.cn/rustup`. The repository's `.cargo/config.toml`
  already replaces crates.io with the rsproxy sparse index.
- uv and PyPI: `export UV_DEFAULT_INDEX=https://pypi.tuna.tsinghua.edu.cn/simple`. The pgwire
  driver project already declares Tsinghua as its default index; the environment variable also
  speeds up any `uv` helper installs.
- Homebrew: point `HOMEBREW_API_DOMAIN`, `HOMEBREW_BOTTLE_DOMAIN`, `HOMEBREW_BREW_GIT_REMOTE`
  and `HOMEBREW_CORE_GIT_REMOTE` at a mirror that publishes Homebrew bottles. For example, USTC
  publishes the values `https://mirrors.ustc.edu.cn/homebrew-bottles/api`,
  `https://mirrors.ustc.edu.cn/homebrew-bottles`, `https://mirrors.ustc.edu.cn/brew.git` and
  `https://mirrors.ustc.edu.cn/homebrew-core.git`. Check the mirror's current instructions
  before exporting them if the paths change.
- PostgreSQL source: the official `ftp.postgresql.org` URL in the pg_regress steps can be
  replaced with a regional mirror, for example
  `https://mirrors.aliyun.com/postgresql/source/v${PG_VERSION}/postgresql-${PG_VERSION}.tar.bz2`.
- vcpkg: the first configure fetches sources for the manifest ports. If a port stalls, the
  configure log names the URL. Fetch the same archive, verify the SHA512 listed in the port, place
  it in `vendor/vcpkg/downloads/` under the expected filename, and rerun configure. vcpkg resumes
  from that cache. Keep the manifest and port versions authoritative.
- cppcheck source: the pinned 2.13.0 archive is downloaded from GitHub. If GitHub is slow, fetch the
  same tag through a GitHub mirror or run the cppcheck gate in the Linux dev image.

## Platform notes

- The server canonicalizes local storage locations with `weakly_canonical`. On macOS that turns
  `/tmp/...` into `/private/tmp/...` and `/etc/...` into `/private/etc/...`. The server and
  tests use the resolved path; the pg_regress Darwin transcripts and the integration path
  normalization account for it. Do not remove the canonicalization: it is what detects two catalog
  names pointing at the same physical directory through different symlinks.
- `scripts/postgres.sh` forces `LC_ALL=C` for the temporary PostgreSQL 16 cluster. If you start
  PostgreSQL manually on macOS and see "postmaster became multithreaded during startup", export
  `LC_ALL=C` in the server's environment.
- Use rustup, not Homebrew `rust`. The pinned toolchain is part of the build contract. The Lance
  crate also enables DataFusion's `recursive_protection` feature. macOS has a small default thread
  stack, and deep physical-expression planning overflows the stack without it. Keep that feature
  when updating DataFusion or Lance.
- Apple libc++ does not provide the C++20 `std::atomic<std::shared_ptr>` specialization that
  libstdc++ provides. `ai_provider_gate.cpp` has a mutex-backed fallback for libc++. libc++'s
  small-string optimization also moves the string storage when a short `std::string` is moved, so
  `SqlText` stores its SQL before tokenizing the views that point into it. Keep these fallbacks in
  mind when touching those files.
- The full static link exceeds Apple ld's compact-unwind table limit and repeats several static
  libraries. `cmake/hyleon_project.cmake` adds Apple ld's documented
  `-no_warn_duplicate_libraries` and `-no_warn_eh_frame_too_large` flags on Darwin. The warnings
  are expected for this link shape and do not indicate a failed link.
- FFmpeg's arm64 swscale and MJPEG output differs from x86_64 by one digest in the stereo
  characterization test. The test pins the arm64 digest separately from the x86_64 digest.

## Troubleshooting

- **CMake cannot find Cargo**: `cmake --preset macos` records `CARGO_BIN` from `PATH`.
  Verify `$(brew --prefix rustup)/bin` is on `PATH`, remove `build/macos/CMakeCache.txt`, and
  reconfigure, or pass `-DCARGO_BIN="$(brew --prefix rustup)/bin/cargo"` once.
- **`declare -A: invalid option`**: a check script ran under macOS `/bin/bash` 3.2. Ensure
  `$(brew --prefix)/bin` precedes `/bin` on `PATH`, open a new shell and rerun.
- **`pg_regress: /tmp/pg16/bin/psql: No such file or directory`**: pg_regress was configured
  with a different prefix. Reconfigure the PostgreSQL source with
  `--prefix="$(brew --prefix postgresql@16)"`, remove the `src/test/regress/pg_regress` binary
  and objects, rebuild, and point `HYLEON_PG_REGRESS` at the new binary.
- **pg_regress reports `/private/tmp` differences**: the runner selects the Darwin transcripts
  from `integration_test/regress/expected-darwin/expected/` on macOS. If a new case prints a
  resolved path, record its Darwin transcript as well. Do not replace the Linux `expected/` file.
- **PostgreSQL test helper cannot start**: inspect the server log under
  `$TMPDIR/hyleon-postgres` after `scripts/postgres.sh start` fails. Export `LC_ALL=C` if you
  started PostgreSQL outside the helper. A stale cluster can be stopped with
  `scripts/postgres.sh stop` before the next run.
- **The Rust build fails while compiling `ethnum`**: Cargo is using Homebrew's `rust` rather
  than the pinned rustup toolchain. Fix `PATH`, open a new shell, and rebuild. The toolchain file
  in `src/physical_ai/lance/` is authoritative.
- **`The Rust archive cannot be built for universal macOS`**: do not set
  `CMAKE_OSX_ARCHITECTURES` to more than one architecture. The Lance static library is built for
  the host architecture only.
- **A check target is missing**: clang-format, clang-tidy or run-clang-tidy was not found when
  CMake configured. Install `llvm@18` and `gcc@13`, put `$(brew --prefix llvm@18)/bin` on
  `PATH`, and reconfigure. The server build and unit tests do not require these tools.
- **clang-tidy cannot read the PCH or standard-library headers**: clang-tidy 18 cannot consume
  Apple Clang's newer PCH format or the current SDK's libc++ headers. The check targets prepare
  their own analysis compilation database; use `llvm@18`'s clang-tidy with `gcc@13`'s libstdc++
  headers and put `llvm@18`'s `bin` first on `PATH`. Do not point clang-tidy at `build/macos`
  directly.

Before opening a pull request, run the unit and integration suites and the static checks that match
your change, and record the commands and results in the pull request's verification section. Use
[CONTRIBUTING.md](../.github/CONTRIBUTING.md#commits-and-review) for commit, review and merge
conventions.
