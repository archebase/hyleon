# Integration tests

This directory verifies hyleon-server's compatibility with PostgreSQL from the client side and has two
paths.

`regress/` uses pg_regress to run psql over the statements in `sql/` and compares the output
byte-for-byte with the matching file in `expected/`. This layer pins client-visible output: statement
echo, column headings, alignment, command tags, row counts, text rendering for each type, values read
back from `SHOW` and `SET`, `information_schema` content, and `\copy` row formatting.

`driver/` uses asyncpg to verify driver-side behavior: parameters and result types, prepared statement
reuse, transaction status bytes, COPY and authentication failures. It does not repeat what psql can
cover.

Neither layer compares protocol frames. Clients consume frames, so correct client behavior is the
requirement.

## Running

```bash
./scripts/run_integration.sh pg_regress build/release/src/hyleon_server/hyleon-server

cd integration_test/driver
HYLEON_PGWIRE_ADDR=127.0.0.1:55432 uv run pytest
```

CI runs the `pg_regress` and `pgwire` suites.

Regression tests always use the single fixed directory `/tmp/hyleon-pg-regress` (lake, read-only lake,
metadata, `\copy` directory and a separate `scratch/<name>` per file), which is cleared before each
run. The path must be fixed because error messages contain dataset paths and expected output is
compared byte-for-byte; this literal path is part of the recording environment. `/tmp/hyleon-pg-regress`
in `sql/` and `expected/` is the single source of truth, with no override switch. `scripts/worktree_env.sh`
does not touch it, so the result is the same whether or not it is sourced.

The data directory is shared. Concurrent runs on the same machine are serialized by
`scripts/run_integration.sh pg_regress` using `flock` on `/tmp/hyleon-pg-regress.lock`: a later run
waits for the previous one to finish, with a 1800-second limit and an error on timeout. Do not run
`pg_regress` directly outside the runner, or concurrent runs will delete each other's state.

`HYLEON_PG_REGRESS_OUTPUT_DIR` only controls where `results/` and `regression.diffs` are written; it
does not participate in comparison. `scripts/worktree_env.sh` sets it to
`<worktree>/.agent-tmp/pg-regress/out`; when unset, output goes to `out/` under a `mktemp` directory.
When running multiple worktrees in parallel, give each one its own output directory.

## Source of expected output

For statements PostgreSQL can express, expected output must come from PostgreSQL. Record on the same
PostgreSQL version, review the diff line by line, and then commit:

```bash
env -u PGOPTIONS -u PGDATESTYLE -u PGTZ LC_ALL=C LANG=C \
  PGHOST=127.0.0.1 PGPORT=5432 PGUSER=probe \
  psql -X -a -q -d regression -v HIDE_TABLEAM=on -v HIDE_TOAST_COMPRESSION=on \
  < integration_test/regress/sql/types.sql > integration_test/regress/expected/types.out
```

Match the session time zone to the server before recording (`-c timezone=UTC`); otherwise assertions
after `RESET TimeZone` vary with the environment. CI installs the PostgreSQL 16 toolchain, which
provides both psql and pg_regress.

Statements PostgreSQL cannot express (Lance semantics) are recorded by this server, including
`catalog_*`, `dml_*`, `namespace_*`, `scan_*`, `exec_pushdown_*`, `maintenance_*`, `tpch`,
`retrieval_recall` and similar files. These files use the same transcript format, and `expected/`
records the server's current behavior.

## Rules for regression cases

- Each statement verifies one contract. Use `VALUES` subqueries for prerequisite data rather than
  `INSERT` (see known differences).
- Query results must be deterministic: each query either returns one row, includes `ORDER BY` (with a
  second sort key for ties), or aggregates. OLAP parallel execution makes unsorted output vary across
  runs.
- Files containing DDL are grouped separately in `schedule`, one per line as `test: <name>`. Files in the
  same group run concurrently; two files that create or drop the same schema or view trigger a
  dependency check (`Cannot drop entry … because there are entries that depend on it`). Group by
  catalog conflicts, not by runtime.
- End statements with semicolons. psql merges a line without a semicolon with the next line into one
  multi-statement request, and the server rejects the entire request when other statements follow
  `COPY … TO STDOUT`.
- For statements whose messages contain build-machine paths, crate line numbers or engine-internal
  names, use `\set VERBOSITY sqlstate` and compare only SQLSTATE.
- Do not add `EXPLAIN ANALYZE` to regression cases: `time=`, `act_bytes`, `bytes_decoded` and
  `rows_scanned` vary between runs.

## Known differences

`sql/known_differences.sql` is a record, not a to-do list. Expected output records the server's current
behavior; the nine numbered items at the top of the file are the single source of truth, and details
are defined by the file. The probe marked `resolved` now matches PostgreSQL; it is kept only to prevent
regressions and does not count as a current difference. Today there is one resolved item: numeric
without a typmod keeps its parse-time scale. The other eight describe behavior PostgreSQL answers
differently from this server: write statements return an extra result set; `current_setting` and
`set_config` do not see session settings; `octet_length()` resolves literals through engine overloads;
integer division by zero returns Infinity; SAVEPOINT and ROLLBACK TO SAVEPOINT are syntax errors; DDL
inside a transaction is rejected; error messages keep the `Catalog Error: ` prefix; and
`regexp_extract` returns an empty string for group extraction. This directory does not close current
differences.

## Adding a regression case

```bash
./scripts/run_integration.sh pg_regress build/release/src/hyleon_server/hyleon-server
```

Each case must clean up the namespaces, tables and schemas it creates. The same server executes all
cases, so later cases can observe leftover state.

## Tests outside this directory

Behavior observable only in-process and invisible to clients is covered by each module's Catch2 unit
tests:

- Plans and profile fields: `src/physical_ai/explain/test/explain_assertions_test.cpp`
- Tree EXPLAIN rendering: `src/physical_ai/explain/test/explain_tree_test.cpp`
- `SHOW INDEXES` and index internals: `src/physical_ai/explain/test/index_assertions_test.cpp`
- Search indexes: `src/physical_ai/explain/test/search_assertions_test.cpp`
- AI functions and mock server: `src/physical_ai/ai/test/ai_assertions_test.cpp`
- Unopenable metadata stores, read-only engine files, cross-connection visibility and concurrent
  writes: `src/physical_ai/lance/test/session_assertions_test.cpp`
- Metadata store contract and both backends: `src/metadata/test/metadata_store_test.cpp`
- Sessions, transaction state machine, server lifecycle and configuration parsing:
  `src/pgwire/test/` and `src/hyleon_server/test/`
