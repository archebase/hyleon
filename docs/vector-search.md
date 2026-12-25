# Vector columns and vector search

This page is for clients that need to create vector tables and run KNN (k-nearest neighbours) search
on Hyleon. After reading it, you can define a searchable vector table, build an index and identify the
supported search path.

## Vector columns must be fixed-length

Declare a vector column as a fixed-length array in `CREATE TABLE`, using either `FLOAT[N]` or
`DOUBLE[N]`:

```sql
CREATE TABLE feature_vectors (
    id BIGINT,
    embedding FLOAT[512]
);
```

Fixed-length declarations are written to Lance as Arrow `FixedSizeList` values, and read back as
fixed-length arrays. The element type follows the declaration: `FLOAT` maps to Float32 and `DOUBLE`
to Float64. Both element types support vector indexes and KNN search.

## Variable-length DOUBLE[] is not a vector

`DOUBLE[]` is a variable-length list and is stored as a plain List in Lance; search fails during
binding. The error text is:

```text
vector column 'embedding' is a variable-length list of Float64; KNN search requires a
fixed-size vector column (Arrow FixedSizeList): declare it as FLOAT[N] or DOUBLE[N],
for example CREATE TABLE t (embedding FLOAT[512]); a variable-length list column is
stored as a plain list and cannot be searched
```

Variable-length list columns can still be read and written normally; they just cannot be searched as
vector columns. When you create a table with `COPY ... (FORMAT lance)`, `normalize_vectors true` is
the default and infers the dimension from the first batch, producing a fixed-length column on disk. Set
`normalize_vectors false` to keep variable-length lists.

## Searching with lance_vector_search

```sql
SELECT id, _distance
FROM lance_vector_search('feature_vectors', 'embedding', [0.1, 0.2, 0.3], k => 5)
ORDER BY _distance, id;
```

The first argument is a table name or dataset path; table names resolve through the current
`search_path`. The function returns `k` rows plus a `_distance` column holding the squared L2
distance. Result order is not guaranteed; add `ORDER BY _distance` to get the nearest rows.

Do not implement search with `ORDER BY list_distance(...) LIMIT k`. That query performs a full table
scan and sort, and `EXPLAIN` shows only a table scan node, not an approximate nearest neighbour (ANN)
node. The pgvector names `l2_distance`, `inner_product`, `cosine_similarity` and `<->` do not exist.

## Building an index

Use the `IVF_PQ` index type, which partitions space with an inverted file (IVF) and compresses vectors
with product quantization (PQ):

```sql
CREATE INDEX feature_vectors_embedding_idx ON feature_vectors
  USING IVF_PQ (embedding)
  WITH (num_partitions=256, num_sub_vectors=16);
```

The column name follows `USING`. `WITH` supports `num_partitions`, `num_sub_vectors`, `num_bits`,
`metric_type`, `max_iterations` and `version`. Their defaults are 256 partitions, 16 subvectors, 8 bits,
`l2`, 50 iterations and `v3`. Parameters other than the allowed set are rejected with the following
error, where `{index_type}` is the index type and `{}` is the sorted list of unknown parameters:

```text
unsupported {index_type} vector index param(s): {}
```

A misspelled parameter on `IVF_PQ` reports this error. `version` accepts only `v3` and `legacy`; other
values report `version: Invalid index file version: ...`.

Training `IVF_PQ` requires at least 256 rows; otherwise it reports `Not enough rows to train PQ`. Use
`IVF_FLAT` for smaller tables; a three-row table with one partition builds successfully.

Vector indexes are approximate and lose recall. Measured on 100,000 rows of 64 dimensions with 64
partitions, recall@10 was: `IVF_PQ` at `nprobes=8` was 0.40, at `nprobes=32` was 0.50, and at
`nprobes=32` with `refine_factor=8` was 0.90; `IVF_FLAT` at `nprobes=8` was 0.70 and at `nprobes=32`
was 1.00. Use `IVF_FLAT` or add `refine_factor` when recall matters, and lower `nprobes` when latency
matters.

Search defaults to `use_index => true`; you can set `nprobes` explicitly:

```sql
SELECT id, _distance
FROM lance_vector_search('feature_vectors', 'embedding', [0.1, 0.2, 0.3],
                         k => 5, use_index => true, nprobes => 16)
ORDER BY _distance, id;
```

If the table has no index, `use_index => true` falls back to a full table scan without an error. In
the `EXPLAIN` physical plan, `Lance Use Index` and `Lance Plan (Bind)` are two side-by-side fields:
the first is the `use_index` switch and the second is the Lance-side binding plan. To tell whether an
index was used, inspect node names in `Lance Plan (Bind)`: `ANNSubIndex` appears when `use_index` is
true, and `KNNVectorDistance` appears when it is false.

To inspect the indexes on a table, use `SHOW INDEXES FROM <table>` or read `pg_index` and `pg_indexes`.
An index created by table name is a first-class catalog object and appears in system catalogs as soon
as it is created, including its index type and `rows_indexed`. Query index coverage, uncovered
fragments and the current-version snapshot through `pg_catalog.hyleon_index` (`dataset_version`,
`covered_fragments`, `uncovered_fragments`) and `pg_catalog.hyleon_table`. `rows_indexed` and
`size_bytes` come from the metadata snapshot synchronized with the current version; with partial
coverage, `rows_indexed` counts active rows only in covered fragments. After new writes, append
uncovered fragments with `CREATE INDEX <index> WITH (mode = 'append')`; merge, retrain and consolidate
vector segments with `mode = 'merge'`, `mode = 'retrain'` and `mode = 'consolidate'` respectively.

## Converting an existing double[] column to fixed length

```sql
ALTER TABLE feature_vectors
  ALTER COLUMN feature_vector TYPE DOUBLE[512];
```

This rewrites the dataset and requires all existing values to have the same length; differing lengths
fail. Create the index after the change and search as described above.

## Verification entry points

- Regression [`vector_columns.sql`](../integration_test/regress/sql/vector_columns.sql): fixed-length
  table creation, KNN ordering, `IVF_PQ` indexing and the variable-length list error text.
- Unit test [`index_assertions_test.cpp`](../src/physical_ai/explain/test/index_assertions_test.cpp):
  fixed-length declarations and the `EXPLAIN` difference between ANN and full scan.
- Rust test `get_knn_schema_rejects_a_variable_length_vector_column`: error text for the dataset path.
- Benchmark [`bench_retrieval.py`](../src/physical_ai/lance/test/scripts/bench_retrieval.py): recall and
  latency for 100,000 rows under different index configurations.
