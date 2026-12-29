# Repository quality gates and verification

## Local verification

The entry point is `scripts/verify.sh`, which selects gates from the change. With no arguments, or
with `-h` / `--help`, it prints a one-line usage message and exits with status 2, meaning the request
or environment cannot produce a verdict. Each gate group has one of three outcomes: `PASS`, `FAIL`
or `NOT-RUN`. `NOT-RUN` means this machine cannot produce a verdict (for example, `build/release` is
not configured, a tool is missing or a preset cannot run). The summary lists reasons by group, and
`NOT-RUN` does not count as a pass. The summary separates passed groups from groups that produced a
verdict. Any `FAIL` exits with status 1; otherwise any `NOT-RUN` exits with status 2. Only when every
selected gate passes does it exit with status 0 and print `all selected gates passed`. Logs are
written under `build/verify/`.

| Invocation | Behavior |
| --- | --- |
| `scripts/verify.sh --changed` | Select gates from committed changes relative to `main`; exit 2 if no gate is selected |
| `scripts/verify.sh <gate>...` | Run only the named gates |
| `scripts/verify.sh --all` | Run all 10 gates listed below |
| `scripts/verify.sh --fix` | Run formatting and lint autofixes only; exit with status 2 if `build/release` is not configured |
| `scripts/verify.sh --configure [<gate>...]` | Configure `cmake --preset release` when `build/release` is missing, then run the gates |
| `scripts/verify.sh --print-gates --changed` | Print the gates selected by the change without running them |
| `scripts/verify.sh --print-gates --path FILE` | Print the gates selected by FILE without running them |

| Gate | What it checks |
| --- | --- |
| `docs` | All managed Markdown in the repository: no indented headings, no code fences indented by four spaces, no empty files |
| `ci` | `hyleon_check_rust_ffi`, `hyleon_check_nolint`, `hyleon_check_tidy_options` and `hyleon_check_python_sdk` targets |
| `format` | `clang-format --dry-run --Werror` on changed C++ sources and headers; on all managed C++ files when clang configuration changes. `SKIP` when clang-format is not installed |
| `cxx` | Build `hyleon_server hyleon_tests`, then run `ctest --preset release -LE "integration\|bench"` for all Catch2 suites outside the integration and bench labels |
| `tidy` | Incremental clang-tidy; with `HYLEON_TIDY_FULL_ANALYSIS=1`, analyze every `src` translation unit. `SKIP` when clang-tidy or `run-clang-tidy` is not installed |
| `rust` | Check the Lance crate's dependency policy, toolchain components, panic policy, FFI symbols and formatting scope, then run `cargo fmt --all --check`, `cargo test` and `cargo clippy` |
| `sanitize` | Build and run `hyleon_tests` under ASan and UBSan for every suite outside the integration label |
| `leaks` | `scripts/check.sh leaks`: build `hyleon_server` and `hyleon_tests` with ASan, run every suite outside the bench label under the `address` profile, and write logs to `build/verify/leaks-<timestamp>.log`. `SKIP` when `clang++` is missing |
| `integration` | `ctest --preset release -L integration`, covering `pg_regress`, `pgwire`, `udf_library` and `sql_surface` |
| `plan` | Build `hyleon_server`, then run `scripts/plan_baseline.py` to compare physical plans against the committed query baseline |

`cxx`, `tidy`, `rust`, `integration` and `plan` depend on `build/release`. If it is not configured and
`--configure` is not given, the result is `SKIP`, not a pass.

## Test configuration

C++ tests read optional settings from `test-config.toml` in the repository root when the file
exists; without it the PostgreSQL metadata cases are skipped and opt-in benchmarks stay off.
CI writes this gitignored file to run the PostgreSQL metadata suite. Supported keys:

```toml
[metadata]
dsn = "host=127.0.0.1 port=5432 dbname=hyleon_metadata_test user=hyleon password=hyleon"
require_postgres = true

[fragment_cache_benchmark]
count = 100000
backend = "duckdb"

[prepared_statement_visibility_benchmark]
enabled = true

[s3_benchmark]
uri = "s3://bucket/path"
access_key_id = "..."
secret_access_key = "..."
region = "us-east-1"
endpoint = "https://s3.example.com"
virtual_hosted_style_request = true

[python_sdk]
library_path = "/path/to/libhyleon.so"

[python_sdk_integration]
enabled = true
metadata_dsn = "postgresql://hyleon@localhost/hyleon"
catalog = "analytics"
role = "hyleon"
password = "..."
sql = "SELECT 1"
```

## Lint configuration

Lint configuration lives under `scripts/lint/`: `clang-format`, `clang-tidy` with
`clang-tidy-suppressions.txt`, `cppcheck.cfg` with `cppcheck-baseline.txt` and
`cppcheck-suppressions.txt`, and `ruff.toml`. The CMake targets and scripts pass these paths
explicitly. Direct tool invocations need the same paths:
`clang-format --style=file:scripts/lint/clang-format`, `clang-tidy --config-file=scripts/lint/clang-tidy`,
`cppcheck --options-file=scripts/lint/cppcheck.cfg`, and
`ruff check --config scripts/lint/ruff.toml <files>`. The pgwire driver tests under
`integration_test/driver/` keep their own `pyproject.toml` Ruff configuration.

## Pipeline triggers

Code CI is defined in `.github/workflows/ci.yml`, and the reference manual build and publishing are
defined in `.github/workflows/docs.yml`:

- Pull requests run `static` (script tests, CMake static-check targets and format) and the
  documentation site `build`.
- Pushes to `main` and manual `workflow_dispatch` runs add `cxx` (build and unit suites),
  `integration` (integration suites and plan baseline), `rust`, `sanitize` (ASan/UBSan matrix) and
  `deep` (full tidy, cppcheck, include-cleaner and leaks).
- The documentation workflow builds on `main` and then deploys GitHub Pages. Its path filter covers
  `reference_manual/content`, `reference_manual/site` and the workflow file itself.

A new commit on the same branch cancels the previous run. Heavy jobs that compile are not part of pull
request pipelines. Deployment and release pipelines are not part of code CI.

## hyleon_check_cppcheck and header propagation

`hyleon_check_cppcheck` does not compile, so it has no `build/release/compile_commands.json` with which
to expand a changed header into the translation units that include it. When
`scripts/changed_cxx_files.sh tidy --list-inputs` returns 3 or 4 because that file is missing,
`scripts/check.sh cppcheck` degrades: it uses `tidy --list-sources` to take the `.cpp` and `.cc`
files directly named by the diff and records in the log that header expansion was skipped and is
covered by tidy. The degradation drops only header propagation, not cppcheck: any `.cpp` or `.cc`
changed beyond the baseline still fails. If the diff contains only headers, the incremental scope is
empty and the job passes.

Header translation-unit propagation belongs to `verify.sh tidy`: it first runs
`cmake --preset release` to obtain `compile_commands.json`, then expands changed headers into
translation units.
