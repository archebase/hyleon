# Architecture baseline

Hyleon separates PostgreSQL wire/session behavior, DuckDB planning and execution, metadata store records, Lance datasets, and reader publication. The current boundary map is documented in [`overview.md`](overview.md).

The `docs/architecture-decisions/` records explain accepted boundaries and release integrity. Implementation changes must update the relevant code, regression suite, and contract documentation together.

## Index

- [`overview.md`](overview.md): boundary map, request path and code entry points.
- [`0001: Keep the query and storage boundaries explicit`](../architecture-decisions/0001-boundary-map.md)
- [`0002: Reproducible build boundary`](../architecture-decisions/0002-reproducible-build-boundary.md)
- [`0003: Release integrity and rollback`](../architecture-decisions/0003-release-integrity.md)
