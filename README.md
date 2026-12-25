# Hyleon

[![CI](https://github.com/archebase/hyleon/actions/workflows/ci.yml/badge.svg)](https://github.com/archebase/hyleon/actions/workflows/ci.yml) [![License](docs/assets/badges/license.svg)](LICENSE) ![C++ standard](docs/assets/badges/cplusplus.svg) ![Rust toolchain](docs/assets/badges/rust.svg)

Hyleon (/ˈhaɪ.li.ɒn/), pronounced HIGH-lee-on, is a Serverless Lakehouse for Multimodal AI. Born from
real Physical AI workloads, it serves broader Multimodal AI scenarios, and its technical architecture is
positioned as a Serverless Lakehouse.

Hyleon takes its name from Aristotle’s concept of ὕλη (hylē), the underlying substrate from which things
come to be, persisting through change while taking on different forms. Inspired by this idea, Hyleon
brings data in all its forms together on a unified, open, and elastic foundation, where data persists
independently of compute, and computing takes place on demand.

The server speaks the PostgreSQL wire protocol and is built for the large, multimodal data that
robotics, autonomous driving and sensor logs produce.

## Overview

**Data: Lance datasets in object storage.** Tables are Lance datasets on local disk, S3, Azure Blob, GCS
or an S3-compatible endpoint. A dataset is immutable columnar files with deletion vectors, scalar,
vector and inverted indexes, and schema evolution, compacted in the background without blocking readers.
Filters and projections are pushed into the scanner, wide columns materialize after a filter passes, and
a sub-plan expressible as ExecIR runs in the Rust data plane.

**Catalog: a lakehouse over an open table format.** A table is a row in a metadata store recording its
location and dataset version, over a dataset in an open columnar format — the model DuckLake, Iceberg and
Delta Lake follow. Database, schema and table share one lifecycle: `DROP` is a logical delete that keeps
the row and the data, `RESTORE ... [AS]` brings the object back with its identity, location and subtree,
and `PURGE` deletes the row and the Lance data for good. `OPTIMIZE`, `VACUUM` and `OPTIMIZE INDEX`
reclaim the physical bytes, and `pg_catalog` is the single display surface. Writes are staged per
transaction and committed when it commits; one commit across every table it touched is the goal, and
today each dataset commits on its own.

**Engine: DuckDB's push-based pipelines.** Queries run on its vectorized, push-based executor: operators
push data chunks through pipelines that execute in parallel on a task scheduler. Hyleon's own operators are
streaming operators there, so a model call or an AI projection runs in the same plan as the scans and
joins around it.

**Workload: multi-modal SQL.** Video, depth images, keypoints and trajectories are first-class: SQL
functions decode H.264 frames from mcap recordings and depth images, extract keypoints, and compute
trajectory metrics. `AI_FILTER` and `AI_PROJECTION` call a model provider per row, images included.
`lance_vector_search`, `lance_fts` and `lance_hybrid_search` combine embedding and full-text retrieval in
one plan.

**Extension: function libraries.** A team adds its own C or C++ code as SQL functions, packaged with the
helper in `sdk/`.

## Getting started

New contributors should read [CONTRIBUTING.md](CONTRIBUTING.md) first. It links the architecture map and
the smallest useful verification commands.

The build needs CMake 3.28+, Ninja, a C++20 compiler, Clang tools for the format/tidy gates, Rust from
the pinned toolchain, Python 3.11+, and PostgreSQL 16 client/test tools. The GitHub Actions workflows
install this toolchain on Ubuntu 24.04; `.github/workflows/ci.yml` is the executable list.

```bash
git submodule update --init --recursive
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
export HYLEON_JOBS=2
source scripts/worktree_env.sh
cmake --preset release
cmake --build build/release --target hyleon_server
```

The local configuration entry point, [config.example.toml](config.example.toml), is a symlink to the
regression deployment template `integration_test/regress/deployments/rw.toml`. It listens only on
loopback, uses a dynamic port and a local temporary directory, and contains no cloud credentials.
`trust` authentication and unsigned test databases are intended for isolated local regression runs
only; do not use them in shared environments. The startup script below fills in the template paths.
Do not pass the template to the server directly while placeholders such as `@METADATA@` remain:

```bash
scripts/instance.sh start --config config.example.toml
source .agent.env                 # HYLEON_SERVER_ADDR / HYLEON_SERVER_PORT
scripts/instance.sh psql
```

```sql
CREATE TABLE telemetry (vehicle VARCHAR, speed DOUBLE);
INSERT INTO telemetry VALUES ('car-01', 12.5), ('car-02', 8.0);
SELECT vehicle, speed FROM telemetry ORDER BY speed DESC;
```

The catalog defaults to a local metadata file. Set `backend = "postgres"` and a `dsn` under `[metadata]`
to keep it in PostgreSQL instead. From here: register a dataset that is already on disk with
`CREATE TABLE ... LOCATION`, name a model provider secret for `AI_FILTER` and `AI_PROJECTION`, or package
a function library with the CMake helper in `sdk/`.

The [architecture map](docs/architecture/overview.md) describes the server, metadata, Lance and Physical AI
boundaries. [MAINTAINERS.md](MAINTAINERS.md) lists area owners; [COMMUNICATION.md](COMMUNICATION.md)
explains the discussion and review entry points. [GLOSSARY.md](GLOSSARY.md) defines repository terms.
For interfaces and data boundaries, see the [contract index](docs/contracts/README.md); for security
reporting, see [SECURITY.md](SECURITY.md); for SQL behavior that differs from PostgreSQL, see
[SQL compatibility and limitations](docs/sql-compatibility.md). The [architecture index](docs/architecture/README.md)
lists ADRs 0001–0003. Repository verification gates and pipeline constraints are documented in
[quality-rules.md](docs/quality-rules.md); numeric rounding for PGWire integer aggregates is covered in
[pgwire-numeric.md](docs/pgwire-numeric.md); a runnable Subtask annotation example is in the
[example README](docs/examples/subtask-annotation/README.md). The product reference manual lives under
`docs/reference/` and is built by `tools/reference-site/`.

## Build and test

Third-party dependencies are pinned as submodules and built during configure.

```bash
scripts/verify.sh --changed                        # gates picked from the diff
scripts/verify.sh --all
cmake --preset release                             # debug, asan and macos are the other presets
cmake --build build/release --target hyleon_server
cmake --build build/release --target hyleon_check   # formatting, lint, every suite
ctest --preset release -N                          # list every CTest test
ctest --preset release -R '^pg_regress$'           # run one CTest test
```

`-N` lists all CTest tests: the integration runners (`pg_regress`, `pgwire`, `udf_library`,
`sql_surface`, `server_cli`), the plan baseline, and one test per Catch2 `[suite]` tag, named after
the tag. A Catch2 tag is a CTest test in its own right and can be run with `-R '<tag>'`, but it is not
one of the integration runners.

| Platform | Status |
| --- | --- |
| Linux x86_64, Debian 12 ABI | Release packages are built here; verification CI uses Ubuntu 24.04. |
| Linux x86_64, developer host | Supported through the toolchain installed by the CI workflow. |
| macOS arm64 | Local development only: the server builds and answers a `psql` session. |

Terminology follows [GLOSSARY.md](GLOSSARY.md): one word per concept.

## License

Hyleon is distributed under the Apache License 2.0. See [LICENSE](LICENSE) for the full text.
