# Primary keys and unique constraints

## Declaration and visibility

`PRIMARY KEY` and `UNIQUE` in `CREATE TABLE` are accepted and written to the Lance dataset's schema
metadata. The key name is `duckdb_constraints`; the constant is defined as
`LANCE_SCHEMA_CONSTRAINTS_METADATA_KEY` in `src/physical_ai/lance/include/lance_common.hpp`. The
constraints are read back with the catalog entry, and the following four entry points see the same
declarations:

```sql
SELECT constraint_type, constraint_name FROM information_schema.table_constraints;
SELECT constraint_name, column_name FROM information_schema.key_column_usage;
SELECT * FROM pg_catalog.pg_constraint;
SELECT * FROM duckdb_constraints();
```

Hyleon overrides only `information_schema.columns`; see `src/pgwire/catalog_compat.cpp`. The remaining
information views use the engine's defaults, so tools reading PostgreSQL catalog views see the table
declarations.

`NOT NULL` is not subject to this limitation. It is stored as the Arrow field's non-nullable flag, and
`INSERT` with NULL is rejected. `integration_test/regress/sql/create_table_constraints.sql` pins this
behavior with SQLSTATE 58030.

## Append writes do not check declarations

Lance datasets have no unique index, and plain `INSERT` only appends. The same primary key can
therefore appear in multiple rows; this is the current behavior, locked in by regression cases.

For idempotent writes, use `INSERT ... ON CONFLICT (<key>) DO UPDATE` or `DO NOTHING`. The server
rewrites it to `MERGE INTO` (see `src/pgwire/pg_compat.cpp`); running the same statement twice leaves
the row count unchanged.

## Strict mode

`hyleon_strict_unique` is a boolean setting, `false` by default, enabled per connection with `SET`.
When set to `true`, `INSERT` into a table that declares `PRIMARY KEY` or `UNIQUE` without `ON CONFLICT`
fails with SQLSTATE `0A000`:

```text
ERROR:  Not implemented Error: INSERT into Lance table 'declared_primary_key' is refused while hyleon_strict_unique is on: the table declares PRIMARY KEY (id), which an append cannot check; state the conflict handling with ON CONFLICT (id) DO UPDATE or DO NOTHING, or SET hyleon_strict_unique = false
```

The error names the table, constraint type and columns, and gives both options: declare `ON CONFLICT`
or disable the setting. Tables without a declared unique constraint are unaffected. `COPY ... FROM`
uses the same insert plan and is rejected as well.

## Known limits

- Strict mode does not check that the `ON CONFLICT` columns match the declared primary key.
- Strict mode covers `INSERT` only; `UPDATE` can still change two rows to the same key.
- Concurrent writers are not serialized, so two concurrent `MERGE` statements can still insert one
  row each.
- Existing duplicate rows are not cleaned up and are not detected on write.
- `CREATE UNIQUE INDEX` is unsupported and raises 0A000; uniqueness is enforced only by write-side
  `ON CONFLICT` and strict mode.

To find existing duplicates:

```sql
SELECT id, count(*) FROM feature_table GROUP BY id HAVING count(*) > 1;
```

## Verification entry points

`integration_test/regress/sql/create_table_constraints.sql` covers `NOT NULL`, plain appends, catalog
visibility, strict-mode rejection and acceptance, and appends after the setting is disabled.
