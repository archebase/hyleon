# Glossary

One concept, one word. The word comes from PostgreSQL or DuckDB; where neither has the concept, it is
ours and must be registered here. A term that is neither upstream's nor in this file is invented, and an
invented term is a defect. This file wins over any other document or older wording; only the code
outranks it.

Each entry names the implementation symbol that owns the behavior. For a runnable example, follow
the linked SQL file in `integration_test/regress/sql/` and its matching expected output in
`integration_test/regress/expected/`; unit-test examples live beside the implementation under
`src/*/test/`.

## Rules

1. **Take the owner's word.** PostgreSQL owns the wire protocol, the session, and the SQL vocabulary a
   client sends and reads back. DuckDB owns the engine: catalogs, schemas, tables, table functions,
   operators, EXPLAIN output, settings. Invent nothing else.
2. **A colliding word carries a qualifier.** `catalog`, `namespace`, `version`, `registry`, `probe`,
   `release`, `package`, `suite`, `staging`, `maintenance`, `statistics`, `restore`, `purge`. Never write one bare.
3. **A rename is one round.** Code, tests, expected regress output and this file change
   together. No deprecated alias.
4. **The last table is a ban list.** A word listed there is not written anywhere, including in an
   error message.

## PostgreSQL

| Term | Our code |
|---|---|
| session | `Session`, `SessionOptions` |
| connection | `active_connections_` |
| StartupMessage | `ParseStartup` |
| message | `AppendCommandComplete`, `AppendCopyData` |
| portal | `Session::Portal` |
| prepared statement | `Session::Statement` |
| transaction status | `TransactionState`, `StatusByte` |
| command tag | `BuildCommandTag` |
| SQLSTATE | `ErrorFields`, `errors.hpp` |
| COPY FROM STDIN / TO STDOUT | `CopyDirection` |
| run-time configuration parameter | `kSettingDefinitions` |
| compatibility setting | `RegisterCompatibilitySettings` |
| OID alias type | `kOidAliasTypes` |
| role | `kAuthUser` |
| savepoint | `IsRollbackToSavepoint` |
| system catalog (`pg_catalog`) | `InstallCatalogCompatibility` |
| database | `__hyleon_create_database` |
| schema | `SchemaInfo` |
| table | `TableInfo`, `LanceTableEntry` |
| view | `VIEW_ENTRY` |
| VACUUM | `__lance_cleanup_old_versions` |
| pg_class / pg_attribute / pg_database / pg_namespace / pg_index / pg_indexes / pg_stats | `InstallCatalogCompatibility`, `InstallCatalogDisplay` |
| pg_relation_size / pg_total_relation_size / pg_database_size | size functions in `catalog_compat.cpp` |

## DuckDB

| Term | Our code |
|---|---|
| catalog | `CatalogInfo`, `LanceCatalog` |
| database instance (engine) | `DatabaseInstance` |
| catalog entry | `LanceTableEntry` |
| table function | `__lance_table_scan` |
| bind data | `LanceScanBindData` |
| projection pushdown / filter pushdown | `ProjectionRequest` |
| optimizer extension | `RewriteFilter` |
| physical operator | `PhysicalAIFilter` |
| setting / extension option | `AddExtensionOption` |
| secret | `AI_PROVIDER_SECRET_TYPE` |
| ATTACH / DETACH | `db_type = "lance"` |
| EXPLAIN / EXPLAIN ANALYZE | `ExplainTreeRenderer` |
| operator | `operator_name` |
| rows / actual rows | `ESTIMATED_CARDINALITY`, `CARDINALITY` |
| intermediate size | `intermediate_size_bytes` |
| extra info | `show_details_`, `FormatDetail` |
| DataChunk | `DataChunk` |

## Lance, the format we store

| Term | Our code |
|---|---|
| dataset | `lance_open_dataset` |
| dataset version | `lance_dataset_version` |
| manifest | `Dataset::manifest` |
| fragment | `lance_dataset_list_fragments` |
| deletion vector | `get_deletion_vector` |
| row address | `RowAddress` |
| stable row id | `uses_stable_row_ids` |
| scan / take | `__lance_scan`, `lance_create_dataset_take_stream` |
| vector index / scalar index | `is_vector_index_type`, `lance_dataset_create_index` |
| inverted index (full-text search) | `IndexType::Inverted`, `lance_fts` |
| nprobes / refine_factor / k | `Scanner::nprobes` |
| schema evolution | `add_columns`, `drop_columns` |
| flat search | `flat scan` |

## Ours, because neither database has it

| Term | Meaning | Our code |
|---|---|---|
| Hyleon | The product and project name: a Serverless Lakehouse for Multimodal AI | — |
| metadata store | The process-wide control plane behind the metadata tables | `MetadataStore` |
| metadata service | The PostgreSQL or DuckDB metadata backend shared by hyleon-server processes | `MetadataStore`, `MetadataConfig` |
| metadata tables | The `hyleon_catalog` / `hyleon_schema` / `hyleon_table` / `hyleon_index` and transaction rows in the metadata store, the only answer to "does the object exist" | `MetadataStore` |
| registration | One row: location, dataset version key, statistics, lifecycle state | `RegistrationPath` |
| lifecycle object | A database, schema or table: the objects `DROP`, `RESTORE` and `PURGE` apply to | `hyleon_catalog`, `hyleon_schema`, `hyleon_table` |
| derived object | A column, index or statistics row: it follows its table and has no state of its own | `hyleon_index`, `hyleon_statistics` |
| live / dropped / purged | The three states of a lifecycle object: resolvable by name; tombstoned with its row and data kept; gone with both deleted | `deleted`, `purge_started_at` |
| content digest | sha256 of a file's or a value's bytes, as the engine's `sha256()` reports it; named after what is hashed (`content_digest`, `source_content_identity_digest`), and never a signature | `DigestOfFile`, `FunctionInfo::content_digest` |
| function library | A DuckDB extension a client built against the engine's C API and the server loads: what `CREATE FUNCTION ... LANGUAGE C` names | `ResolveLibraryPath` |
| function registration | The `hyleon_function` row behind a declared function: the function, its library, the content digest, the dropped flag. One row per function of the instance, because a loaded extension's functions are global | `FunctionInfo`, `hyleon_functions()` |
| tombstone | The row a `DROP` leaves: the object is dropped, the row and the Lance data are kept, and `RESTORE` reads it back | `kDeleteTable` |
| DROP | Logical delete: the object becomes dropped, its row stays as a tombstone and its Lance data is kept | `lance_storage.cpp`, `lance_catalog_statements.cpp` |
| RESTORE | The inverse of `DROP`: `RESTORE DATABASE / SCHEMA / TABLE <name> [AS <new_name>]` makes a dropped object live again, with its id, location and subtree. `AS` takes a bare new name and changes the object's own name only | `__hyleon_restore_database`, `__hyleon_restore_schema`, `__hyleon_restore_table` |
| PURGE | The physical cleanup, and the only operation with no inverse: it accepts a dropped object only, deletes its row, subtree and Lance data, and refuses while another row still names the same dataset | `__hyleon_purge_database`, `__hyleon_purge_schema`, `__hyleon_purge_table` |
| purge_started_at | The marker a `PURGE` sets before it deletes: the object stays dropped and a repeat `PURGE` continues from there | `purge_started_at` |
| row version | The compare-and-swap counter of a registry row: a DDL reads it and fails with 40001 when it moved | `TableInfo::version` |
| owner file | `.hyleon_catalog_owner` in a storage location, naming the database that owns the datasets below it | `LANCE_CATALOG_OWNER_FILE` |
| default storage location | The deployment-configured location `CREATE DATABASE` would use when `LOCATION` is omitted; a deployment that configures none requires the clause | `CREATE DATABASE` |
| OPTIMIZE | Compaction: rewrite fragments, materialize deletions and commit a new dataset version | `__lance_compact_files` |
| OPTIMIZE INDEX | Index maintenance: append, merge or retrain a Lance index | `__lance_optimize_index` |
| maintenance statement | `OPTIMIZE`, `VACUUM` and `OPTIMIZE INDEX`: physical work a client runs by hand; there is no background maintenance | `__lance_*` |
| transaction GC | Timed-out transaction abort, visibility-history pruning and GC task execution; an explicit job calls `hyleon_transaction_gc()`, never the read path | `LanceRunTransactionGc` |
| timestamp oracle | The single-row commit timestamp allocator; table `hyleon_timestamp_oracle`, value `last_commit_tsn` | `hyleon_timestamp_oracle`, `NextCommitTsn` |
| transaction DDL operation | A DDL operation held in transaction-local memory and applied atomically by `CommitPreparedTransaction`; there is no pending DDL metadata table | `DdlOperation`, `CommitPreparedTransaction` |
| GC claimant | Identifier of the current GC execution that claimed a task; stored in `claimed_by` and matched by complete/fail | `claimed_by`, `LanceRunTransactionGc` |
| snapshot isolation | Default transaction isolation: one `snapshot_tsn` is fixed on a transaction's first metadata access and reused by all its statements; own writes are visible through local overlays and MemWAL ranges | `EnsureSnapshot`, `snapshot_tsn` |
| write mode | The conflict policy of a participant: `append_only` allows concurrent MemWAL appends, `modify_existing` checks the transaction snapshot, and `base_write` reserves base/table publication | `write_mode`, `TransactionParticipant` |
| base version | The visible Lance base dataset version at the transaction snapshot, excluding MemWAL overlay ranges | `TransactionParticipant::base_version` |
| dataset path | The absolute path or URI stored in transaction metadata; it matches the resolved location shown by `SHOW TABLES` / `pg_relations.location` | `LanceTableEntry::DisplayUri`, `dataset_path` |
| GC task claim TTL | How long a claimed GC task stays hidden from other workers; default 3600 seconds, one task claimed at a time without renewal | `gc_task_claim_seconds`, `ClaimGcTasks` |
| MemWAL visibility range | Visibility artifact stored in `memwal_ranges`: `shard,start,end` WAL entry positions joined by `;`, then `|`, then `shard,generation` sstable entries joined by `;`; multiple rows are joined with `~` on read | `memwal_ranges`, `format_wal_ranges` |
| SHOW shortcut | `SHOW DATABASES` / `CATALOGS` / `SCHEMAS` / `TABLES` / `INDEXES` / `CREATE TABLE`, each a shortcut over `pg_catalog`, with `INCLUDE DROPPED` for tombstoned objects | `InstallCatalogDisplay`, `catalog_display.cpp` |
| pg_relations | The view listing lifecycle objects with object_type, catalog_name, schema_name, object_name, object_id, state, location and dataset_version | `catalog_display.cpp` |
| pg_reclaimable_bytes | The bytes the next `VACUUM` can reclaim: old versions, old index files and old transaction files; zero after `VACUUM` | size functions in `catalog_display.cpp` |
| table identity | The row id; rename, swap and `SET SCHEMA` keep it | `catalog_table_identity.sql` |
| location | The address a row records; relative ones resolve against the catalog root | `TableInfo.location` |
| storage (`local` / `remote`) | Where the metadata lives, not where the data lives | `CatalogStorage` |
| ownership | `managed`, `read-write`, `read-only`; a declaration, not an ACL | `CatalogOwnership` |
| snapshot_id | `lance-version:000000000012`, the dataset version as a sortable key; not a snapshot | `SnapshotIdForDatasetVersion` |
| exec pushdown | Encoding the sub-plan into ExecIR and running it in Rust | `__lance_exec` |
| statement family | Which of the server-owned statement shapes a statement is, decided by the grammar extension's productions | `lance_*_grammar` rules |
| dynamic_library_path | Where a bare function library name is searched, and the boundary a library path may not leave | `[engine] dynamic_library_path` |
| pushdown gate | The single place deciding whether an expression may leave; answers with a verdict | `LancePushdownVerdict` |
| ExprIR / FilterIR / ExecIR | The three line formats, `LUE1`, `LFT1`, `LEX1` | `lance_*_ir.cpp` |
| ai_provider | A secret type; never a vendor | `AI_PROVIDER_SECRET_TYPE` |
| ai_secret | The setting naming the secret AI calls read; never a vendor | `AI_OPTION_SECRET` |
| CREATE TABLE ... LOCATION | Registers a dataset already on disk as a table | `__hyleon_register_table` |
| json_schema | Structured-output schema; unrelated to a database schema | `batch_schema` |
| AI_FILTER / AI_PROJECTION | Operators carrying `ai_pred*` and `ai_eval*` | `PhysicalAIFilter` |
| regress suite / expected output | One `sql/<name>.sql` and its `expected/<name>.out` | `pg_regress` |
| size | The byte length of a BLOB, the value `length(BLOB)` also reports. Neither PostgreSQL nor DuckDB has the name; it exists because a client asked for it | `LoadBlob`, `size(BLOB)` |

## Serverless control plane

These words name the generic task execution path. They are ours; SQL task semantics and SQL plans
are not part of this vocabulary.

| Term | Meaning | Our code |
|---|---|---|
| Coordinator | The default role of `hyleon-server`: serves SQL through the Hyleon pgwire server and, when serverless is enabled, runs the control-plane reconciler that creates/deletes Worker Pods and requeues Tasks whose worker Pod is no longer live | `Coordinator`, `CoordinatorConfig`, `hyleon-server --role coordinator` |
| Worker | The role of `hyleon-server` inside a Worker Pod that claims batches of Tasks from PostgreSQL, executes them, and conditionally commits results | `Worker`, `WorkerConfig`, `hyleon-server --role worker` |
| Worker Pod | The batch-executor Kubernetes Pod that can execute multiple Tasks; not one Pod per Task | `WorkerPodTemplate`, pod name `hyleon-worker-<slot>` |
| Task | A generic unit of work with an opaque payload; never a SQL job or a Kubernetes Job | `TaskRecord`, `hyleon_task` |
| attempt | The monotonic per-task attempt number; it is also the fencing token | `attempt` |
| worker_pod | The Worker Pod that currently owns a RUNNING Task; cleared on terminal state and used to requeue on Pod failure | `worker_pod` in `hyleon_task` |
| WorkerPodTemplate | The PodTemplateSpec file rendered into a Worker Pod; not a Kubernetes PodTemplate object | `WorkerPodTemplate` |
| PodClient | The Coordinator's Kubernetes Pods API client for listing, creating and deleting Worker Pods | `PodClient`, `KubernetesPodClient` |
| TaskStore | The shared PostgreSQL store for `hyleon_task` used by Coordinator and Worker; the table is part of the metadata store schema and follows `hyleon_metadata_version`, with runtime SQL under `src/metadata/sql/task_store` | `TaskStore` |
| TaskHandler | The Worker extension point that executes one `task_type` from a `TaskRecord` | `TaskHandler` |
| serverless switch | The `[serverless] enabled` configuration switch, false by default; when false the Coordinator executes all DDL, DML, and DQL locally, and when true direct maintenance SQL issued through psql is planned and executed on Worker Pods | `ServerlessConfig`, `serverless.enabled` |
| Maintenance plan | The in-memory execution plan for one maintenance statement; planning validates and splits work into task statements and never executes them | `MaintenancePlan`, `MaintenanceController::Plan` |
| Maintenance execute | Enqueues a maintenance plan's tasks in `hyleon_task`, asks the Coordinator to launch Worker Pods through the Kubernetes API, and waits for the tasks to finish | `MaintenanceController::Execute` |
| Maintenance parser extension | The DuckDB parser extension registered by the Coordinator when serverless is enabled; it claims maintenance SQL and turns it into an extension statement whose table function executes the distributed plan | `RegisterMaintenanceParserExtension`, `MaintenanceParserOverride` |

### ASCII case folding

Folding an identifier, keyword or option value to compare it regardless of letter case is one
operation, and `src/pgwire/include/pgwire/ascii_case.hpp` is its only definition: `FoldAscii` maps
uppercase letters to lowercase, `UnfoldAscii` maps lowercase to uppercase, and `EqualFold`,
`StartsWithFold` and `ContainsFold` compare two strings under that folding. All five fold the ASCII
letter ranges only and return every other byte unchanged, so a result does not follow the host
locale. A module that needs any of them includes that header; it does not write its own loop, and it
does not call `std::tolower`, `std::toupper` or `duckdb::StringUtil::CIEquals` for the same job.

| Term | Meaning | Our code |
|---|---|---|
| ASCII case folding | Comparing text regardless of ASCII letter case | `FoldAscii`, `UnfoldAscii`, `EqualFold`, `StartsWithFold`, `ContainsFold` |

## Words with more than one meaning

| Word | Meanings here | Write it as |
|---|---|---|
| catalog | `pg_catalog`; a SQL catalog/database (DuckDB `Catalog`, `hyleon_catalog`, the `[[catalog]]` section); never the metadata store | `pg_catalog` / SQL catalog or database |
| namespace | a Lance Namespace service; `pg_namespace`, which is a schema | `Lance namespace` / schema |
| version | a row's compare-and-swap counter; a dataset version; the registry layout | row version / dataset version / registry layout version |
| registry | metadata tables; an OCI registry; a package registry | always qualified |
| probe | the join probe side; a readiness probe | join probe side / readiness probe |
| replace | rebuilding an index; `CREATE OR REPLACE`; the `__lance_scan` to `__lance_exec` rewrite | rebuild / replace / exec substitution |
| suite | one CTest test; one schedule group | CTest test / schedule group |
| staging | a CI stage, environment or package namespace; the packaging directory | deployment environment / staging directory (never DDL) |
| release, package, artifact | the build type, the published Release, or publishing; the package namespace or a tarball; a job artifact or a release artifact | always qualified |
| maintenance | the OPTIMIZE, VACUUM and OPTIMIZE INDEX statements; transaction GC via `hyleon_transaction_gc()`; a background job an engine may run | maintenance statement / explicit maintenance job / there is no background maintenance |
| statistics | the per-dataset-version summary row ANALYZE writes; column statistics are not collected or stored; `pg_stats` is an empty compatibility view | statistics summary / `pg_stats` |
| restore | the RESTORE statement; recovering a deployment from a backup | RESTORE / backup restore |
| purge | the PURGE statement; deleting files in general | PURGE / file deletion |

## Banned wording

| Not this | Use |
|---|---|
| ready status | transaction status |
| frame (for a protocol message) | message |
| kernel name | operator name |
| point lookup | take |
| deferred materialization | late materialization |
| est, act (everywhere, including the plan tree) | rows, actual_rows |
| superbuild | hyleon-build |
| external extensions | out-of-tree extensions |
| DuckDB SDK archive | library package |
| corpus | regress suite |
| seed, baked cache, warm cache | image cache |
| readback | deployment record |
| lake | the metadata store |
| VACUUM FULL | OPTIMIZE |
| REINDEX INDEX, REINDEX | OPTIMIZE INDEX |
| CREATE TABLE ... FROM TOMBSTONE | RESTORE TABLE |
| PURGE LOCATION | PURGE DATABASE / PURGE SCHEMA |
| DROP TABLE ... PURGE | PURGE TABLE |
| hyleon_databases(), hyleon_table_locations(), hyleon_dropped_tables(), hyleon_table_statistics() | `pg_catalog` and the SHOW shortcuts |
| deleted (as the state a client sees) | dropped |
| registration type, alias type | OID alias type |
| session variable, session setting | run-time configuration parameter |
| compatibility shim, deprecated alias | — |
