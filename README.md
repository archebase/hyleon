# Hyleon

[![CI](https://github.com/archebase/hyleon/actions/workflows/ci.yml/badge.svg)](https://github.com/archebase/hyleon/actions/workflows/ci.yml) [![License](docs/assets/badges/license.svg)](LICENSE) ![C++ standard](docs/assets/badges/cplusplus.svg) ![Rust toolchain](docs/assets/badges/rust.svg)

**Postgres on the wire. DuckDB under the hood. Lance on disk.**

Hyleon is a serverless lakehouse for multimodal AI: one SQL system to store, query, and process video,
images, sensor logs, embeddings, and relational data on object storage. It started with embodied-AI
data pipelines and is built on proven open-source components: the PostgreSQL wire protocol, DuckDB
execution, and Lance storage. Hyleon adds the catalog, transactions, multimodal operators, and
on-demand compute that turn them into a lakehouse.

## Architecture

![Hyleon Serverless architecture](docs/assets/hyleon-architecture.png)

The diagram shows the Serverless architecture: clients submit SQL over the PostgreSQL wire protocol
to a stateless coordinator, tasks run on Kubernetes worker pods, and data lives in Lance datasets on
object storage with catalog and transaction state in a metadata store. SQL queries are available
today through `hyleon-server` or embedded through `hyleon-python`; the Kubernetes task control plane
manages batch work on worker pods.

## Features

- **PostgreSQL-compatible SQL.** Connect with `psql`, PostgreSQL drivers, and BI tools.
- **DuckDB execution over Lance.** Vectorized, push-based SQL over columnar datasets on local disk or
  object storage, with scalar, vector, and full-text indexes.
- **Multimodal SQL.** Query mcap recordings, decode H.264 video, process depth images, sensor logs,
  keypoints, and trajectories, and combine `AI_FILTER`, `AI_PROJECTION`, and vector/full-text search
  in one query plan.
- **Extensible function libraries.** Package C/C++ functions with the helper in `sdk/`.
- **Embedded Python SDK.** Run Hyleon in-process from Python; source lives in `sdk/python/`.

## Quick start

Prerequisites: CMake 3.28+, Ninja, a C++20 compiler, Rust from the pinned toolchain, Python 3.11+, and
PostgreSQL 16 client/test tools. CI installs the exact toolchain on Ubuntu 24.04.

```bash
git clone --recurse-submodules https://github.com/archebase/hyleon.git
cd hyleon
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
export HYLEON_JOBS=2
source scripts/worktree_env.sh
cmake --preset release
cmake --build build/release --target hyleon_server
scripts/instance.sh start --config integration_test/regress/deployments/rw.toml
source .agent.env
scripts/instance.sh psql
```

The default configuration starts a loopback-only local instance with a temporary metadata file. Try a
query:

```sql
CREATE TABLE telemetry (vehicle VARCHAR, speed DOUBLE);
INSERT INTO telemetry VALUES ('car-01', 12.5), ('car-02', 8.0);
SELECT vehicle, speed FROM telemetry ORDER BY speed DESC;
```

## Documentation

- [Reference manual](reference_manual/content/en/preface/index.mdx) — SQL reference, functions, client
  guides, and operations (Chinese and English under `reference_manual/content/`).
- [Python SDK](sdk/python/README.md) — installation and usage.
- [Glossary](docs/GLOSSARY.md) — repository terminology.
- [Quality rules](docs/quality-rules.md) and [CI principles](docs/ci.md) — verification gates and
  pipeline policy.

## Contributing

Issues and pull requests are welcome. Read [CONTRIBUTING.md](.github/CONTRIBUTING.md) first; report
security vulnerabilities privately as described in [SECURITY.md](.github/SECURITY.md), and follow the
[Code of Conduct](.github/CODE_OF_CONDUCT.md).

## License

Hyleon is distributed under the Apache License 2.0. See [LICENSE](LICENSE) for the full text and
[THIRD_PARTY_NOTICES.md](docs/THIRD_PARTY_NOTICES.md) for third-party components.
