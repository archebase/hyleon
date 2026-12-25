# SQL compatibility and limitations

This page is for clients migrating from PostgreSQL. It records SQL behavior that differs from
PostgreSQL expectations: object lifecycle, display contract, maintenance statements, indexes, space
and statistics, transactions and error codes. Behavior is defined by the code, regression expected
output and [GLOSSARY.md](../GLOSSARY.md); each section lists its verification entry points.

The baseline is the current `main` branch. Versions `v0.2.0-rc.16` and earlier had the differences in
Section 2; those are fixed on `main`.

## 1 Remaining differences

| Topic | Current behavior | Suggested usage | Verification entry |
| --- | --- | --- | --- |
| Primary keys and unique constraints | Recorded only; plain `INSERT` does not check them; `UNIQUE` indexes are unsupported and raise 0A000 | Use `ON CONFLICT` or strict mode | `create_table_constraints` |
| Lifecycle | `DROP` is a logical delete, `RESTORE` recovers, `PURGE` physically removes | See 1.1 | `catalog_lifecycle_restore`, `purge` |
| Catalog and display | `pg_catalog` is the only display surface, with extension columns, `pg_relations` and `INCLUDE DROPPED` | See 1.2 | `catalog`, `catalog_lifecycle_restore` |
| Maintenance statements | Use `OPTIMIZE` / `VACUUM` and `ANALYZE TABLE`; maintain indexes through `CREATE INDEX` modes | See 1.3 | `maintenance_smoke` |
| Space and statistics | Space is computed at query time, not stored; statistics rows are kept per dataset version | See 1.4 | `catalog_statistics` |
| Indexes | Single-column, natively implemented by Lance, first-class catalog objects; all modes return `Mode`/`Target`/`MetricsJSON` | See 1.5 | `vector_columns`, `index_incremental_modes` |
| `DELETE ... RETURNING` | Unsupported; SQLSTATE 0A000 | Query first and then delete, or use `MERGE ... RETURNING` | `dml_delete` |
| `EXPLAIN` | Only `physical_plan`, no `logical_plan` | Use `EXPLAIN ANALYZE` for measurements | `explain_plan` |
| BLOB length | Returns BIGINT, not integer | Use the byte count and CAST when required | `blob_functions_test` |
| COPY | File paths resolve on the server | Use binary format for migration with matching column order and types | `copy_file_binary` |
| DDL in transactions | Rejected; `SAVEPOINT` is a syntax error | Keep DDL outside transactions | `known_differences` |

### 1.1 Lifecycle: DROP, RESTORE and PURGE

`database`, `schema` and `table` share one lifecycle. `column`, `index` and `statistics` are derived
objects that follow their parent and have no state of their own. There are only three states: `live`,
`dropped` and `purged`.

- `DROP` is a logical delete: the object becomes invisible and no longer resolves by name (42P01),
  its catalog row remains as a tombstone and the Lance data stays. `DROP DATABASE` and `DROP SCHEMA`
  recursively tombstone the whole subtree. `DROP SCHEMA` has no `CASCADE` variant and errors if it
  is given; it always processes the whole subtree. The default database cannot be dropped; `USE`
  another database first.
- `RESTORE` is the inverse of `DROP`: `RESTORE DATABASE|SCHEMA|TABLE <name> [AS <new_name>]` restores
  the object, its subtree and attached objects (statistics, indexes, comments), keeping `id` and
  `location`. `AS` accepts one new name without catalog or schema qualification; it renames only the
  object itself, leaving catalog and schema unchanged. `RESTORE DATABASE ... AS` also rewrites the
  storage location's owner record. If a `live` object already holds the name, it raises 42P07.
- `PURGE` is the only physical cleanup and the only irreversible action. It accepts only `dropped`
  objects and deletes the catalog row, subtree rows and Lance data. It refuses when another catalog
  row (`live` or `dropped`) still points to the same dataset. `PURGE` is restartable: it first writes
  `purge_started_at`, leaves the object `dropped` if it fails midway and resumes from that point on a
  retry. An object that was partially purged cannot be restored (55000).
- Creation does not revive tombstones: `CREATE DATABASE`, `CREATE SCHEMA` and `CREATE TABLE` raise
  42P07 when they hit a tombstone with the same name. Only `CREATE OR REPLACE` explicitly removes the
  old object (tombstone and dataset) before creating the new one.
- Row-level deletes are irreversible: `DELETE` and `TRUNCATE` write deletion vectors and commit a new
  dataset version. `RESTORE TABLE` returns the whole table to its state at `DROP` time; it does not
  restore rows removed by `TRUNCATE` or `DELETE`.
- Read-only catalogs reject every state transition with SQLSTATE 25006.
- `CREATE DATABASE <name> [LOCATION '<uri>'] [WITH (READ_ONLY = true | false, ENDPOINT = '<endpoint>')]`:
  PostgreSQL has no `LOCATION` or `ENDPOINT` clause. When `LOCATION` is omitted, the server uses the
  default storage location from deployment configuration and errors if it is not configured.
  `READ_ONLY` is a registration mode, not session read-only mode. Supply `LOCATION` only through
  `LOCATION` and options only through `WITH`; `PATH`, `AT`, positional `READ ONLY` and `ENDPOINT`
  are syntax errors. `CREATE` supports `IF NOT EXISTS`; `DROP`, `RESTORE` and `PURGE` support
  `IF EXISTS`. When no object matches, they return a command tag without an error.
- Old lifecycle and maintenance spellings are syntax errors (42601) with no compatibility alias; use
  the banned-term list in [GLOSSARY.md](../GLOSSARY.md). `SHOW` still does not accept `ON <table>`;
  `CREATE INDEX` uses `ON <table>` as its current syntax, and the standalone `OPTIMIZE INDEX`
  statement is removed.
- Lifecycle DDL returns a command tag, not result rows. Maintenance statements (`OPTIMIZE`, `VACUUM`)
  return `Operation`, `Target` and `MetricsJSON`; every `CREATE INDEX` mode returns `Mode`, `Target`
  and `MetricsJSON`; `ANALYZE TABLE` returns a seven-column summary.

Visibility:

| State | `pg_catalog` | `SHOW` | Name resolution |
| --- | --- | --- | --- |
| `live` | Visible | Visible | Visible |
| `dropped` | Visible only in extension columns | Hidden by default; shown with `INCLUDE DROPPED` | 42P01 |
| `purged` | Invisible | Invisible | 42P01 |

### 1.2 Catalog and display

`pg_catalog` is the only display surface. The grammar extension parses `SHOW` and its transform
constructs equivalent `pg_catalog` queries directly; there is no text rewriting and no second set of
semantics.

- Extension columns: `pg_class` has `state`, `location`, `dataset_version`, `reltuples`,
  `fragments`, `bytes` and `purge_started_at`; `pg_database` has `location`, `storage`, `ownership`,
  `endpoint` and `state`; `pg_namespace` has `location` and `state`.
- `pg_relations` lists lifecycle objects: `object_type`, `catalog_name`, `schema_name`,
  `object_name`, `object_id`, `state`, `location` and `dataset_version`. It is the entry point for
  viewing tombstones. Only table rows carry `dataset_version`; database and schema rows carry NULL.
- `pg_index` and `pg_indexes` list Lance indexes, so tools that inspect system catalogs see them.
  Indexes are catalog objects and do not support path targets.
- `pg_catalog.hyleon_index` and `pg_catalog.hyleon_table` are read-only views for index coverage,
  uncovered fragments and table fragment snapshots. They expose metadata mirrors synchronized with
  the current `dataset_version` and add no table functions.
- `pg_stats` remains as a PostgreSQL-compatible view, but column statistics are not collected or
  stored today, so it returns no rows.
- `pg_tables` lists only tables in `current_database()`. The default `memory` database is removed;
  `temp` is the session temporary directory and does not appear in `SHOW DATABASES` or `pg_database`.
- `SHOW DATABASES` and `SHOW CATALOGS` are synonyms. `SHOW SCHEMAS FROM`, `SHOW TABLES FROM`,
  `SHOW INDEXES FROM` and `SHOW CREATE TABLE` show `live` objects by default; add `INCLUDE DROPPED`
  to show `dropped` objects. Supply the target with `FROM`; `ON` is not accepted.
- `SHOW CREATE TABLE` returns two columns, `table_name` and `create_sql`. `create_sql` is
  deterministic: it emits `CREATE TABLE` first, then each index's `CREATE INDEX` in index-name order.
- Type mapping has one source: `FLOAT[4]` displays as `float4[]` in `pg_attribute` and
  `information_schema.columns`, and `format_type` uses the same mapping.

### 1.3 Maintenance statements

```sql
OPTIMIZE [TABLE] <table> [WITH (...)]
VACUUM [TABLE] <table> [WITH (...)]
CREATE INDEX <index> [WITH (mode = 'append' | 'merge' | 'retrain' | 'consolidate', ...)]
```

- The target is a table name resolved through `search_path` or a Lance dataset path; the `TABLE`
  keyword is optional. Targetless `OPTIMIZE`, `OPTIMIZE TABLE` and `VACUUM TABLE` are errors. Bare
  `VACUUM` runs the maintenance statement over all live tables in the current default database and
  does not fall back to the engine. Standalone `OPTIMIZE INDEX` syntax is removed; the old spelling
  returns `42601`.
- Index maintenance uses the `CREATE INDEX` modes. With only an index name, `ON` may be omitted;
  `append` requires `ON` to define a new index when the index does not exist, while `merge`,
  `retrain` and `consolidate` require an existing index.
- `OPTIMIZE` compacts data: it merges fragments, materializes deletes and rewrites files to produce a
  new dataset version. By default it maintains existing indexes inline in the same pass, controlled
  by `index_maintenance`, `index_mode` and `num_indices_to_merge`. It does not reclaim disk space.
- `VACUUM` removes only manifest versions outside the retention set and unreferenced files. It does
  not merge fragments.
- The two steps are separate: running only `OPTIMIZE` leaves old files behind, and running only
  `VACUUM` does not reorganize fragments.
- The `append`, `merge`, `retrain` and `consolidate` modes of `CREATE INDEX` perform standalone index
  maintenance. Every mode returns `Mode`, `Target` and `MetricsJSON`; options are covered in 1.5 and
  [CREATE INDEX](reference/en/sql-language/ddl/create-index.mdx).
- There is no background automatic maintenance or automatic compaction; nothing is reorganized unless
  you issue a statement.
- Maintenance statements return `Operation`, `Target` and `MetricsJSON`; `CREATE INDEX` returns
  `Mode`, `Target` and `MetricsJSON`. Both must run under autocommit; an explicit transaction returns
  `0A000`.

### 1.4 Space and statistics

Space is computed at query time from Lance metadata and is not stored:

| Function | Returns |
| --- | --- |
| `pg_relation_size(oid)` | Bytes of files referenced by the current dataset version |
| `pg_total_relation_size(oid)` | Bytes of all files under the dataset prefix, including old versions, indexes, deletion vectors and manifests |
| `pg_reclaimable_bytes(oid)` | Bytes of old versions, old indexes and old transaction files that the next `VACUUM` removes; 0 after `VACUUM` |
| `pg_database_size(name)` | Sum of `pg_total_relation_size` for all tables in the database, including `dropped` tables |

- Table functions accept `regclass` or an integer oid; `pg_database_size` accepts a database name.
  Functions execute synchronously and respect `statement_timeout`; a timeout raises 57014 without
  returning partial results.
- `ANALYZE TABLE <table>` writes one summary row for the current dataset version: `snapshot_id`,
  `row_count` and `collected_at`. It no longer accepts `WITH (...)` and does not collect or store
  column statistics. Fragment counts and byte counts are not stored; they are computed from Lance
  metadata at query time.
- Each table keeps one ANALYZE summary row for the current dataset version; there is no configurable
  row-retention count.
- `pg_class.reltuples` comes from the statistics row; `fragments` and `bytes` are computed by space
  functions at query time.

### 1.5 Indexes

```sql
CREATE INDEX [IF NOT EXISTS] <index>
  [ON <table> [USING <type>] (<column>)]
  [WITH (<option> = <value>, ...)]
  [FROM (<fragment-query>)]
DROP INDEX [IF EXISTS] <index>
```

- An index is a derived object and a first-class catalog object: `CREATE` writes a `hyleon_index` row
  and `DROP` deletes it. Indexes accept table names only; `ON '<path>'` raises 0A000. Index names are
  globally unique within the registry.
- The `mode` of `CREATE INDEX` is one of `create`, `append`, `merge`, `retrain` or `consolidate`
  (default `create`). Every mode returns `Mode`, `Target` and `MetricsJSON`. `mode = 'append'` can
  pass fragment IDs through `FROM (<query>)` and supports `max_rows_per_task` and
  `max_rows_per_segment` for row-based splitting.
- `CREATE INDEX IF NOT EXISTS` is idempotent for an existing index name; `IF NOT EXISTS` and
  `replace` are valid only with `create`.
- An index covers one column. Multi-column indexes raise 0A000; create multiple single-column indexes
  for combined filters.
- `UNIQUE` is unsupported and explicitly raises 0A000: append-only and multi-version storage cannot
  enforce uniqueness cheaply.
- Lance natively implements all index types: vector indexes `IVF_FLAT`, `IVF_PQ`, `IVF_SQ`, `IVF_RQ`,
  `IVF_HNSW_FLAT`, `IVF_HNSW_PQ` and `IVF_HNSW_SQ`; scalar indexes `BTREE`, `BITMAP`, `ZONEMAP`,
  `BLOOMFILTER`, `INVERTED`, `NGRAM` and `LABELLIST`.
- For complete `WITH` options, type parameters, mode constraints and `params` JSON pass-through, see
  [CREATE INDEX](reference/en/sql-language/ddl/create-index.mdx). The SQL layer validates options;
  downstream layers return remaining errors.
- Query index coverage through `pg_catalog.hyleon_index` (`dataset_version`,
  `covered_fragments`, `uncovered_fragments`, `metadata` and others) and `pg_catalog.hyleon_table`
  (`fragments`). Snapshots come from metadata synchronized with the current dataset version. With
  partial coverage, `rows_indexed` counts active rows only in covered fragments, and `size_bytes`
  comes from the current segment file list.
- `DROP INDEX` removes metadata only; index files are reclaimed by `VACUUM`. `DROP TABLE` keeps index
  rows visible during the tombstone period; `RESTORE` brings them back and `PURGE` deletes them.

### 1.6 EXPLAIN

Plain `EXPLAIN` returns only one `physical_plan` row; there is no PostgreSQL `logical_plan`.
`EXPLAIN ANALYZE` returns `analyzed_plan`, where Lance scans include actual row counts, decoded bytes
and pushed-down predicates in the extra information. `EXPLAIN ANALYZE` executes the statement for
real, including INSERT, UPDATE and DELETE; omit ANALYZE when you only want the plan.
`EXPLAIN (FORMAT JSON)` returns JSON text.

The `time` value in a plan is **accumulated across threads**, not wall-clock time: DuckDB's
`OperatorMetrics::time` accumulates separately in each thread and sums at the end, so a parallel scan
reports the sum of that operator's time across all workers. With one thread (`threads=1`) it matches
wall-clock time; with multiple threads it can be several times the wall-clock time, and `time` cannot
be compared directly with psql's `Time:`.

Lance scans therefore provide two extra fields for real elapsed time:

- `scan_wall`: wall-clock time from scan initialization to EOF. The timer stops when the scan ends,
  excluding later aggregation and sorting tails, so it aligns with psql's `Time:`.
- `scan_parallelism`: scan parallelism (`min(threads, fragment count)`; 1 for scans that use the
  dataset scanner).

In tree format, both fields appear only with `ANALYZE` and timing enabled. The `timing` option itself
is handled by pgwire; DuckDB's parser does not recognize it. Forms such as
`EXPLAIN (ANALYZE, TIMING OFF)` and `TIMING false` / `0` / `no` have the option rewritten away and
fall back to `FORMAT tree_notiming`, which contains no timing fields, like plain `EXPLAIN`. Forms such
as `TIMING ON` and `TIMING true` / `yes` / `1` also rewrite the option away but keep timing (adding
`FORMAT 'tree'` when `FORMAT` is omitted). Both forms execute directly and no longer fail with
`syntax error at or near "ON"` or `Unimplemented explain type: timing` (`FORMAT JSON` extra fields
still include these keys when timing is enabled).

Tables with far more fragments than rows (for example, a writer that lands one row per batch) pay one
object-store round trip per fragment per scan. The decision uses the row-count ceiling of **every**
fragment: only when there are at least 256 fragments and every fragment has at most 16 rows does the
scan switch to the dataset scanner, with `scan_mode` reporting `dataset`. Mixed-size tables (many
small fragments plus one large fragment) still take the per-fragment path. Prefetch for this path is
controlled separately by `lance_small_fragment_readahead` (default 64);
`lance_fragment_readahead` still controls all other scans. The proper fix for the write shape is
writer batching and compaction, not read-side tuning.

### 1.7 BLOB length

`length`, `octet_length` and `size` accept a BLOB argument and return the byte count as BIGINT.
PostgreSQL's `length(bytea)` returns integer, so clients that expect integer should account for the
width.

`length(VARCHAR)` still counts characters. `length(NULL)` and `octet_length(NULL)` have overload
ambiguity and require an explicit CAST, for example `length(NULL::BLOB)`. Signatures and sources are
in the [contract index](contracts/README.md).

### 1.8 COPY and file locations

`COPY FROM` and `COPY TO` are available with both CSV and binary formats, and both files and
STDIN/STDOUT work in either direction. File paths resolve on the server, regardless of the client
machine. Binary format requires matching column order and types; validate a small sample before
migrating across versions. Regression cases: `copy_file_binary` and `copy_binary_arrays`.

### 1.9 DDL in transactions and SAVEPOINT

DDL inside an explicit transaction is rejected with SQLSTATE 0A000: lifecycle DDL, maintenance
statements and DuckDB-side DDL that reaches the Lance catalog share one check. `SAVEPOINT` and
`ROLLBACK TO SAVEPOINT` are parser errors. `DELETE`, `INSERT`, `UPDATE` and `MERGE` can run in a
transaction and roll back. Keep multi-step DDL outside transactions and compensate step by step on
failure. Other dialect differences are covered by the `known_differences` regression.

## 2 Behavior already matching PostgreSQL expectations

Versions `v0.2.0-rc.16` and earlier had the five differences below; `main` fixes them and locks them
with regression or unit tests.

| Topic | Current behavior | Verification entry |
| --- | --- | --- |
| JSON columns | INSERT, UPDATE and MERGE use one layout; different lengths and NULL can be mixed | `json_typed_dml` |
| Variable-length `DOUBLE[]` | After declaring a list at table creation, INSERT accepts any length; append does not rewrite the existing schema | `session_assertions` |
| DELETE subqueries and `USING` | Deletes by row id, matching PostgreSQL results | `dml_delete` |
| `ADD COLUMN IF NOT EXISTS` | Idempotent; existing columns keep their type and data | `alter_table_test` |
| `length(BLOB)` | Registered; see 1.7 | `blob_functions_test` |

### 2.1 Variable-length arrays and COPY

INSERT accepts variable-length lists. `COPY ... TO (FORMAT lance, mode 'create')` defaults
`normalize_vectors` to `true`, which infers a `DOUBLE[N]` shape for float lists from the first batch.
Set `normalize_vectors false` to keep variable-length lists; append mode does not rewrite the
existing schema.

Vector columns must be declared as fixed-length arrays for KNN search; the search entry point is
`lance_vector_search`. See [vector columns and vector search](vector-search.md) for syntax, indexes
and migration.

## 3 Error codes

| Operation | Scenario | SQLSTATE |
| --- | --- | --- |
| RESTORE | Tombstone does not exist | 42P01, 3D000, 3F000 |
| RESTORE | A live object with the same name exists | 42P07, 42P04, 42P06 |
| RESTORE | Object was partially purged | 55000 |
| PURGE | Object is not dropped | 55000 |
| PURGE | Active reader or lock conflict | 55P03 |
| PURGE | Storage I/O failure | 58030 |
| Space functions | Scan timeout | 57014 |
| Any DDL | Read-only catalog | 25006 |
| Any DDL | Inside an explicit transaction | 0A000 |
| Any DDL | CAS conflict | 40001 |
| Any DDL | Syntax error | 42601 |

## 4 Client checklist

- Classify by SQLSTATE: 0A000 means the capability is unsupported; 55000 means the object state does
  not allow the operation; 25006 means read-only rejection; 57014 means statement timeout; 40001
  means a concurrent conflict that can be retried.
- For idempotent writes, use `ON CONFLICT (<key>) DO UPDATE` or `DO NOTHING`; enable
  `hyleon_strict_unique` in production when needed.
- Read catalog information only from `pg_catalog`: `pg_class`, `pg_database`, `pg_namespace`,
  `pg_index`, `pg_indexes`, `pg_catalog.hyleon_index`, `pg_catalog.hyleon_table` and
  `pg_relations`. `SHOW` is a shortcut; do not assume it returns additional columns.
- Use space functions for space numbers; do not walk object storage yourself.
- For restore and cleanup, `RESTORE` applies only to `dropped` objects and `PURGE` is irreversible;
  read `pg_relations.state` first.
- After migrating connection pools, rerun `information_schema` and `pg_catalog` queries to confirm
  constraint declarations are readable.
- When quantifying a plan with `EXPLAIN ANALYZE`, first confirm the statement can be executed
  repeatedly to avoid duplicate writes.

## 5 Verification entry points

- Regressions: `catalog_lifecycle_restore` (DROP/RESTORE/PURGE and `AS`), `catalog_databases`
  (database lifecycle and `pg_database`), `purge` (`PURGE` boundaries), `lifecycle_grammar` (grammar
  and errors for the three verbs), `show_statements` (`SHOW` shortcuts and `INCLUDE DROPPED`),
  `pg_relations` (tombstone listing), `relation_size` (space functions), `catalog_display`
  (extension columns and type mapping), `catalog_statistics` (ANALYZE and statistics retention),
  `maintenance_smoke` / `maintenance_sql_surface` (`OPTIMIZE` / `VACUUM`), `index_catalog` /
  `vector_columns` / `index_incremental_views` / `index_incremental_modes` /
  `index_incremental_options` (indexes and coverage views), `create_table_constraints`,
  `dml_delete`, `explain_plan`, `copy_file_binary` and `known_differences`.
- Unit tests: `src/pgwire/test/catalog_compat_test.cpp`,
  `src/metadata/test/metadata_store_test.cpp`, `src/physical_ai/lance/test/alter_table_test.cpp`,
  `session_assertions_test.cpp` and `src/physical_ai/blob/test/blob_functions_test.cpp`.

When `CREATE DATABASE <name>` omits `LOCATION`, the server derives the location from the deployment
configuration's `server.default_storage_location` plus the database name; local paths and `tos://`
and `s3://` prefixes keep their scheme. If that key is not configured, omitting `LOCATION` is an
error.

`SHOW DATABASES` / `SHOW CATALOGS` also list `memory`, `system` and `temp`; `SHOW SCHEMAS FROM system`
lists `pg_catalog`, `information_schema` and `main`; `SHOW TABLES FROM system.pg_catalog` lists
system tables such as `pg_database` and `pg_class`. `pg_database` also contains these system database
rows, with extension columns set to NULL.
