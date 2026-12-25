# Interfaces and data boundaries

This page pairs each implementation with its regression entry points so contributors can find the
boundaries that need verification. It does not promise full PostgreSQL compatibility; SQL and wire
behavior are defined by the current code and regression expected output.

| Boundary | Implementation or authoritative contract | Verification entry |
| --- | --- | --- |
| PostgreSQL wire, authentication and sessions | [`src/pgwire/`](../../src/pgwire/) | [`src/pgwire/test/`](../../src/pgwire/test/), [`integration_test/driver/`](../../integration_test/driver/) |
| SQL, types, catalog and transaction behavior | [`integration_test/regress/sql/`](../../integration_test/regress/sql/) and the corresponding expected output | [Regression runner notes](../../integration_test/README.md); compare results from identical frozen inputs |
| Server configuration fields and validation | [`config.hpp`](../../src/hyleon_server/config.hpp), [`config.cpp`](../../src/hyleon_server/config.cpp) | [`config_test.cpp`](../../src/hyleon_server/test/config_test.cpp) |
| Metadata identity, location, lifecycle state, index rows and statistics retention | [`metadata_store.hpp`](../../src/metadata/include/metadata/metadata_store.hpp) | [`metadata_store_test.cpp`](../../src/metadata/test/metadata_store_test.cpp) |
| Object lifecycle DDL (`DROP`, `RESTORE`, `PURGE`) | [`lance_catalog_statements.cpp`](../../src/physical_ai/lance/lance_catalog_statements.cpp), [GLOSSARY.md](../../GLOSSARY.md) | [`catalog_lifecycle_restore.sql`](../../integration_test/regress/sql/catalog_lifecycle_restore.sql), [`purge.sql`](../../integration_test/regress/sql/purge.sql) |
| Client display contract (`pg_catalog`, `SHOW`, spatial functions) | [`catalog_display.cpp`](../../src/pgwire/catalog_display.cpp), [`catalog_compat.cpp`](../../src/pgwire/catalog_compat.cpp), [`sql-compatibility.md`](../sql-compatibility.md) | [`catalog_compat_test.cpp`](../../src/pgwire/test/catalog_compat_test.cpp), `catalog_display.sql`, `show_statements.sql` |
| Lance datasets, scans and execution pushdown | [`src/physical_ai/lance/`](../../src/physical_ai/lance/) | SQL regressions such as `exec_pushdown_*` and the Lance crate tests |
| Primary-key and unique-constraint declarations, visibility and write behavior | [unique-constraints.md](../unique-constraints.md) | [`create_table_constraints.sql`](../../integration_test/regress/sql/create_table_constraints.sql) |
| Vector column types, KNN search and vector indexes | [vector-search.md](../vector-search.md) | [`vector_columns.sql`](../../integration_test/regress/sql/vector_columns.sql), [`index_assertions_test.cpp`](../../src/physical_ai/explain/test/index_assertions_test.cpp) |
| BLOB byte-length scalar functions | [`src/physical_ai/blob/`](../../src/physical_ai/blob/) | [`blob_functions_test.cpp`](../../src/physical_ai/blob/test/blob_functions_test.cpp), `scripts/run_integration.sh sql_surface` |
| `src/physical_ai` row access entry points, type dispatch and null semantics | [`physical_ai_types.hpp`](../../src/physical_ai/types/include/physical_ai_types.hpp); see "Row access entry points" | [`physical_ai_types_row_reads_test.cpp`](../../src/physical_ai/types/test/physical_ai_types_row_reads_test.cpp) |

## BLOB scalar functions

`length`, `octet_length` and `size` return the byte count (`BIGINT`) when given a BLOB argument. The
semantics match PostgreSQL's `length(bytea)` and `octet_length(bytea)`; the return type is BIGINT,
whereas PostgreSQL returns integer. `NULL::BLOB` returns NULL and an empty BLOB returns 0;
`length(VARCHAR)` still counts characters and is unaffected. Untyped `length(NULL)` fails as an
ambiguous overload, as does the engine's `octet_length(NULL)`; write `length(NULL::BLOB)` explicitly.
PostgreSQL resolves `length(NULL)` to the text overload and returns NULL; this is a known difference.

| Function | Signature | Source |
| --- | --- | --- |
| `length` | `length(BLOB) -> BIGINT` | Registered by this repository in [`blob_loader.cpp`](../../src/physical_ai/blob/blob_loader.cpp) and merged into the engine's `length` function set |
| `octet_length` | `octet_length(BLOB) -> BIGINT` | Provided by the engine; see `vendor/duckdb/src/function/scalar/string/length.cpp` |
| `size` | `size(BLOB) -> BIGINT` | Registered by this repository with the same implementation as `length(BLOB)`; it is a separate function entry, not a catalog alias. `size` is a repository-specific term recorded in `GLOSSARY.md` |

The length functions read the BLOB's `string_t` by byte count without copying data, so the client does
not need to fetch the chunk body first. The server still reads the column; no byte-length pushdown
exists for it, and Lance scans read the column normally.

Verification: [`blob_functions_test.cpp`](../../src/physical_ai/blob/test/blob_functions_test.cpp)
(suite `blob_functions`) and the BLOB length assertions in
[`run_integration.sh sql_surface`](../../scripts/run_integration.sh sql_surface).

## Row access entry points

Row loops in `src/physical_ai` do not call `Vector::GetValue` or `DataChunk::GetValue` directly for
scalar columns. Scalar columns use the `Read*` entry points in
[`physical_ai_types.hpp`](../../src/physical_ai/types/include/physical_ai_types.hpp). For columns whose
value semantics are defined by the type itself, such as STRUCT, LIST and MAP, check `RowIsNull` first,
then pass `Value` to `ReadImage`, `ReadCameraInfo`, `ReadPose`, `MetadataOf` or
`ParseAIImageArgument`.

Entry points fall into two groups by how they address arguments:

| Entry points | Arguments | Null values |
| --- | --- | --- |
| `ReadInteger`, `ReadBigInt`, `ReadDouble`, `ReadString` | `const Vector&`, row index | Return 0 or an empty string when `RowIsNull` is true |
| Same names | `const DataChunk&`, column index, row index | Delegate to the `Vector` entry points and return the same result |
| `ReadBlob` | `const DataChunk&`, column index, row index, column name | A null value throws `%s must not be NULL`; a non-BLOB type throws `%s must be a BLOB` |
| `RowIsNull` | A `Vector` and row index, or a `DataChunk`, column index and row index | Returns whether that row is null |

When callers must distinguish a real 0 from a null value, call `RowIsNull` before reading. When only the
numeric value matters, read directly and let null values use the default declared by `Read*`. Entry
points that take a column name throw only for null values and non-BLOB types; a missing column is a
separate condition. `DConstants::INVALID_INDEX` means the column does not exist, so callers must check
column presence before reading.

### Type dispatch

Integer physical-type dispatch has a single implementation: `IntegerAt` in the anonymous namespace of
`physical_ai_types.cpp`. It dispatches `INT8`, `INT16`, `INT32` and `INT64` to the narrow-pointer
readers by `PhysicalType`. `IntegerOf` is its only caller: it first checks `IsInteger` to decide
whether to read as BIGINT, then uses `IntegerAt`. The `Vector` and `DataChunk` variants of
`ReadInteger` and `ReadBigInt` both call `IntegerOf`, and `ReadBigIntList` calls `IntegerAt` for
list elements, so there is no second integer dispatch table. `ReadDouble` and `ReadString` each keep
one fallback that calls `GetValue` and `DefaultCastAs` when the type differs; the fallback does not
distinguish null values.

`IntegerAt` and `IntegerOf` live in the anonymous namespace of `physical_ai_types.cpp` and are not
visible to other translation units. Other modules can read values only through the `Read*` entry
points.

### Null semantics

- Reading a null integer returns 0, indistinguishable from a real 0; use `RowIsNull` when the
  distinction matters.
- `ReadString` does not distinguish null from an empty string; both return an empty string. Use
  `RowIsNull` to distinguish them.
- Columns of a different type are first cast with `DefaultCastAs` to the target type. DuckDB converts
  `NULL` to `NULL` for every type, so a null value stays null through the fallback and is not
  collapsed to 0.
- Call sites decide whether a null value becomes the default or skips assignment. In `mcap_copy`, the
  five optional columns keep the defaults from `bind` when null, while `t_ns`, `publish_time_ns` and
  `sequence` skip assignment when null. Each stage of `segment_frames` executes `continue` for null
  values; only a null `nominal_fps` is an error.

Verification: [`physical_ai_types_row_reads_test.cpp`](../../src/physical_ai/types/test/physical_ai_types_row_reads_test.cpp)
(suite `physical_ai_types`) covers the four arrival paths for integers, floating-point values, text and
null values.

## Meaning of configuration and data

- `[metadata]` selects the registry backend. The DuckDB backend uses a local file at an absolute path,
  and one process holds its write lock; use PostgreSQL when multiple processes must share the registry.
  Lance table data and the registry are separate assets and cannot substitute for each other during
  backup or cleanup.
- A catalog's `location` identifies the data location, while `storage` and `ownership` describe the
  metadata source and allowed modifications. Do not derive a physical path from a table name, and do
  not treat a schema or table version as proof that a Lance dataset has been validated.
- Object lifecycle states are `live`, `dropped` and `purged`. `DROP` leaves a tombstone and the data,
  `RESTORE` brings the object back, and `PURGE` irreversibly deletes both the row and the dataset.
  Read `pg_catalog.pg_relations.state` before calling `PURGE`. See
  [sql-compatibility.md](../sql-compatibility.md) for details.
- [config.example.toml](../../config.example.toml) points to the existing local regression template
  and must be populated through the `scripts/instance.sh start --config` entry point. Deployment code
  and managed secrets generate shared-environment configuration; do not copy authentication settings
  from the local template.
- `PRIMARY KEY` and `UNIQUE` declarations are recorded only in dataset metadata. Plain `INSERT`
  does not check them, so duplicate keys can be appended. Declare `ON CONFLICT` when idempotence is
  required; with `hyleon_strict_unique` enabled, `INSERT` without `ON CONFLICT` is rejected. See
  [unique-constraints.md](../unique-constraints.md) for details.
- External data synchronization is outside this repository. When engine support is needed, propose a
  specific SQL, wire or storage contract change here; do not add business scheduling state as an
  unreviewed engine extension.

## When changing a boundary

Read the actual implementation and the nearest regression case first, and state how inputs, results
or failure semantics will change before updating code and expected output. When changing documentation
only, verify paths and facts; explicitly label protocol, data or deployment tests that were not run.
Design proposals remain in the authoritative document linked from the task; do not copy a second
proposal into this directory.
