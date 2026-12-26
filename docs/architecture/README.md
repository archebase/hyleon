# Architecture baseline

Hyleon separates PostgreSQL wire/session behavior, DuckDB planning and execution, metadata store records, Lance datasets, and reader publication. The current boundary map is documented in [`overview.md`](overview.md).

Implementation changes must update the relevant code, regression suite, and contract documentation together.

## Index

- [`overview.md`](overview.md): boundary map, request path and code entry points.
