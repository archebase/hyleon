# Hyleon

[![PR checks](https://github.com/archebase/hyleon/actions/workflows/pr-check.yml/badge.svg)](https://github.com/archebase/hyleon/actions/workflows/pr-check.yml) [![License](docs/assets/badges/license.svg)](LICENSE) ![C++ standard](docs/assets/badges/cplusplus.svg) ![Rust toolchain](docs/assets/badges/rust.svg)

Hyleon (/ˈhaɪ.li.ɒn/, pronounced HIGH-lee-on) is a serverless lakehouse for multimodal AI: one SQL
system to store, query, and process video, images, sensor logs, embeddings, and relational data on
object storage. Born from real Physical AI workloads, Hyleon is built on proven open-source
components: the PostgreSQL wire protocol, DuckDB execution, and Lance storage, plus the catalog,
transactions, multimodal operators, and on-demand compute that turn them into a lakehouse.

## Architecture

![Hyleon Serverless architecture](docs/assets/hyleon-architecture.png)

The diagram shows the Serverless architecture: clients submit SQL over the PostgreSQL wire protocol
to a stateless coordinator, tasks run on Kubernetes worker pods, and data lives in Lance datasets on
object storage with catalog and transaction state in a metadata store. SQL queries are initiated and
executed through the coordinator, or embedded in-process through `hyleon-python`. The Kubernetes task
control plane manages batch work on worker pods.

Hyleon ships one binary, `hyleon-server`. It starts as the coordinator by default and accepts
`--role worker` for the worker role. Serverless execution is disabled by default: the coordinator
executes all DDL, DML, and DQL locally. The `[serverless] enabled` switch is reserved for future
serverless computations; enabling it currently reports an unsupported error.

## Features

- **PostgreSQL wire protocol compatibility.** Connect existing PostgreSQL clients, drivers, and BI
  tools to Hyleon through the PostgreSQL wire protocol and reuse the PostgreSQL ecosystem.
- **DuckDB execution engine.** A state-of-the-art vectorized execution engine with rich extensibility
  across the parser, optimizer, functions, and storage.
- **Lance datasets.** The default storage format, offering fast random reads and writes, scalar
  indexes such as B-tree and zone map, vector indexes including HNSW and quantization variants,
  full-text inverted indexes, and efficient hybrid retrieval.
- **ACID transactions.** Full ACID transactions across multiple datasets and tables, with snapshot
  isolation as the default isolation level.
- **Multimodal functions and operators.** Built-in H.264 video and depth encoding/decoding functions,
  plus LLM-powered semantic operators such as `AI_FILTER` and `AI_PROJECTION`.
- **Embeddable with Python.** `hyleon-python` lets Python applications embed Hyleon and connect
  directly to the metadata store and object storage to read, write, and process data.
- **Serverless execution (reserved).** Kubernetes-backed elastic worker pods and the coordinator
  control plane are scaffolded, while distributed serverless computation is not implemented yet.

## Quick start

Prerequisites: CMake 3.28+, Ninja, a C++20 compiler, Rust, Python 3.11+, and PostgreSQL 16 client tools. See [CONTRIBUTING.md](.github/CONTRIBUTING.md) for the Linux development environment and verification workflow, or [CONTRIBUTING_MACOS.md](.github/CONTRIBUTING_MACOS.md) for macOS.

```bash
git clone --recurse-submodules https://github.com/archebase/hyleon.git
cd hyleon
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
cmake --preset release
cmake --build build/release --target hyleon_server
./build/release/src/hyleon_server/hyleon-server --config config.example.toml
```

The same binary starts a worker when its pod runs it with `--role worker`.

`config.example.toml` uses the built-in DuckDB metadata store and a local disk catalog location. In another terminal, create the catalog in the `system` database once, then connect and try a query:

```bash
psql -h 127.0.0.1 -p 5432 -U hyleon -d system -c "CREATE DATABASE hyleon LOCATION '/tmp/hyleon-data';"
psql -h 127.0.0.1 -p 5432 -U hyleon -d hyleon
```

```sql
CREATE TABLE telemetry (vehicle VARCHAR, speed DOUBLE);
INSERT INTO telemetry VALUES ('car-01', 12.5), ('car-02', 8.0);
SELECT vehicle, speed FROM telemetry ORDER BY speed DESC;
```

## Documentation

- [Reference manual](reference_manual/content/en/preface/index.mdx) — user documentation in English
  and Chinese.
- [Python SDK](sdk/python/README.md) — package overview and principles; usage lives in the reference manual.
- [Glossary](docs/GLOSSARY.md) — repository terminology.
- [CI principles and pipeline constraints](docs/CI.md) — verification and pipeline policy.
- [macOS development](.github/CONTRIBUTING_MACOS.md) — host setup, build, run and verification on macOS.

## Contributing

Issues and pull requests are welcome. Read [CONTRIBUTING.md](.github/CONTRIBUTING.md) first. Report
security vulnerabilities privately as described in [SECURITY.md](.github/SECURITY.md), and follow the
[Code of Conduct](.github/CODE_OF_CONDUCT.md).

## License

Hyleon is distributed under the Apache License 2.0. See [LICENSE](LICENSE) for the full text and
[THIRD_PARTY_NOTICES.md](docs/THIRD_PARTY_NOTICES.md) for third-party components.
