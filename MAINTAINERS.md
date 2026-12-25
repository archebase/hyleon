# Maintainer responsibilities

See [COMMUNICATION.md](COMMUNICATION.md) for discussion entry points. Maintainers review changes by
area; the current assignee of a task decides who executes it.

| Area | When to involve |
| --- | --- |
| Product goals and acceptance criteria | Changes to requirements, scope and business standards |
| Architecture, terminology and cross-area contracts | Changes to SQL, wire, storage boundaries or architecture docs |
| Developer entry points, skills, development images and CI configuration | Toolchain, verification scripts and contribution process changes |
| SQL, DuckDB and pgwire implementation | Parser, binder, optimizer, execution and compatibility changes |
| Lance, Rust and storage | Dataset, index, Rust and FFI changes |
| Independent verification and user experience | Data correctness, performance, deployment acceptance and onboarding paths |
| Unclear ownership and cross-area coordination | Assigning the next owner or coordinating area dependencies |
| Release and deployment | Release, tag and deployment changes |
| Sync service | Sync service changes |

The release executor is named in the corresponding delivery task and must hold authorization for the
target environment. This table does not grant deployment permissions.
