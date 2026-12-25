# Generic RANGE-partitioned tables

## Scope

Hyleon owns generic partition-table semantics only. No business table, device, importer, or domain-specific partition key is part of this feature.

## SQL

```sql
CREATE TABLE catalog.schema.events (
  event_id BIGINT,
  payload BLOB
) USING LANCE PARTITIONED BY (event_id);

ALTER TABLE catalog.schema.events
ADD PARTITION p_0_100 VALUES FROM (0) TO (100);
```

The initial Hyleon API uses DuckDB's existing `PARTITIONED BY (column)` syntax to declare a generic RANGE partition specification. A later compatibility alias may accept `PARTITION BY RANGE (column)`. `CREATE TABLE` records a logical table and a partition specification; it does not auto-create partitions. `ADD PARTITION` validates a non-empty, non-overlapping half-open range and creates a hidden leaf Lance dataset.

Initial scope: one scalar integer partition column, RANGE only, explicit partition creation. HASH/LIST/multi-column/automatic creation/repartitioning are deferred.

## Metadata and storage

The catalog stores a table-level partition specification and partition rows containing bounds, hidden leaf location, dataset version, statistics, and ACTIVE/DROPPED/PURGING status. Logical table names remain the only user-visible names. Leaf datasets live below a managed internal partition directory.

A single partition append/commit is ACID. Cross-partition transactions are deferred. The metadata pointer is updated only after the leaf commit succeeds; recovery reconciles orphan leaves and stale versions.

## Pruning

The binder extracts literal equality/range predicates on the partition column and selects intersecting ACTIVE partitions. The scan plan contains only selected leaf scans. Prepared statements use execution-time pruning when the value is unavailable at bind time. If no safe predicate exists, EXPLAIN reports `Partition Prune: full-scan`.

EXPLAIN must report selected partitions, pruned count, and pruning mode (plan-time, execution-time, or full-scan).

## Rollout

1. Parser/binder validation for `PARTITIONED BY (column)` and `ADD PARTITION`; add `PARTITION BY RANGE` only as a later syntax alias if needed.
2. Metadata CRUD and hidden leaf creation.
3. Multi-leaf scan and EXPLAIN pruning.
4. Controlled partition writes and reconciliation.
5. DROP/PURGE/TRUNCATE and schema-evolution rules.

Business importers choose their partition key, boundaries, write order, concurrency, and read-isolation policy outside Hyleon.

