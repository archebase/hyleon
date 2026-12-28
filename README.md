# Hyleon

[![CI](https://github.com/archebase/hyleon/actions/workflows/ci.yml/badge.svg)](https://github.com/archebase/hyleon/actions/workflows/ci.yml) [![License](docs/assets/badges/license.svg)](LICENSE) ![C++ standard](docs/assets/badges/cplusplus.svg) ![Rust toolchain](docs/assets/badges/rust.svg)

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

Hyleon ships one binary, `hyleon-server`. It starts as the coordinator by default and runs as a
worker with `--role worker`. Serverless execution is disabled by default: the coordinator executes
all DDL, DML, and DQL locally. Enabling `[serverless] enabled = true` keeps the SQL surface
unchanged: maintenance statements such as `ALTER TABLE`, `CREATE INDEX`, and `OPTIMIZE` issued
through psql are planned internally by the coordinator, launched as a distributed task graph on
Kubernetes worker pods, and returned with their normal maintenance results.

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
- **Serverless execution (opt-in).** Kubernetes-backed elastic worker pods scale on demand to run
  index maintenance, schema evolution, compaction, and other management jobs when users execute the
  standard maintenance SQL directly.

## Quick start

Prerequisites: CMake 3.28+, Ninja, a C++20 compiler, Rust, Python 3.11+, and PostgreSQL 16 client tools.

```bash
git clone --recurse-submodules https://github.com/archebase/hyleon.git
cd hyleon
vendor/vcpkg/bootstrap-vcpkg.sh -disableMetrics
cmake --preset release
cmake --build build/release --target hyleon_server
./build/release/src/hyleon_server/hyleon-server --config config.example.toml
```

The same binary starts a worker when its pod runs it with `--role worker`.

In another terminal, connect with `psql` and try a query:

```bash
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
- [Python SDK](sdk/python/README.md) — installation and usage.
- [Glossary](docs/GLOSSARY.md) — repository terminology.
- [Quality rules](docs/quality-rules.md) and [CI principles](docs/ci.md) — verification gates and
  pipeline policy.

## Contributing

Issues and pull requests are welcome. Read [CONTRIBUTING.md](.github/CONTRIBUTING.md) first. Report
security vulnerabilities privately as described in [SECURITY.md](.github/SECURITY.md), and follow the
[Code of Conduct](.github/CODE_OF_CONDUCT.md).

## License

Hyleon is distributed under the Apache License 2.0. See [LICENSE](LICENSE) for the full text and
[THIRD_PARTY_NOTICES.md](docs/THIRD_PARTY_NOTICES.md) for third-party components.
