-- A vector column has to be declared fixed-size. FLOAT[N] and DOUBLE[N] travel to Lance as
-- FixedSizeList and can be searched with KNN; a variable-length DOUBLE[] is stored as a plain list
-- and the search refuses it at bind time with the declaration it needs.
--
-- Indexes are catalog objects of registry-backed tables, so the vector index below is built on a
-- table of a managed database rather than on an ATTACH directory namespace.

CREATE DATABASE vec_db LOCATION '/tmp/hyleon-pg-regress/scratch/vector_columns/vec_db';

USE vec_db;

-- The declared dimension survives the round trip, so a reader sees a fixed-size array.
CREATE TABLE fixed_vectors (id BIGINT, embedding FLOAT[8]);

INSERT INTO fixed_vectors
SELECT i, [i::FLOAT, 0, 0, 0, 0, 0, 0, 0] FROM range(0, 512) t(i);

SELECT typeof(embedding) FROM fixed_vectors LIMIT 1;

SELECT count(*) FROM fixed_vectors;

-- k nearest neighbours come back sorted by _distance: the query [10, 0, ...] keeps 10 first,
-- and 9 and 11 tie at one unit away, so id breaks the tie.
SELECT id, _distance
FROM lance_vector_search('fixed_vectors', 'embedding', [10,0,0,0,0,0,0,0], k => 3)
ORDER BY _distance, id;

-- DOUBLE[N] is the same layout over Float64 elements.
CREATE TABLE double_vectors (id BIGINT, embedding DOUBLE[4]);

INSERT INTO double_vectors VALUES (1, [1,0,0,0]), (2, [0,1,0,0]), (3, [0.9,0.1,0,0]);

SELECT typeof(embedding) FROM double_vectors LIMIT 1;

SELECT id
FROM lance_vector_search('double_vectors', 'embedding', [1,0,0,0]::DOUBLE[4], k => 2)
ORDER BY _distance, id;

-- An IVF_PQ index is built on the fixed-size column, and the index path still answers with k rows.
-- version is one of the six parameters IVF_PQ accepts; a name outside that set is refused.
CREATE INDEX fixed_vectors_idx ON fixed_vectors
  USING IVF_PQ (embedding) WITH (num_partitions=4, num_sub_vectors=2, version='v3') \g /dev/null

SHOW INDEXES FROM fixed_vectors;

SELECT count(*), count(_distance)
FROM lance_vector_search('fixed_vectors', 'embedding', [10,0,0,0,0,0,0,0], k => 5, use_index => true);

\set VERBOSITY sqlstate
CREATE INDEX fixed_vectors_bad_idx ON fixed_vectors
  USING IVF_PQ (embedding) WITH (num_partitions=4, num_sub_vectors=2, metric_flavor='l2');
\set VERBOSITY default

-- Lance Use Index and Lance Plan (Bind) are separate fields of the same physical plan, and only the
-- node inside Lance Plan (Bind) says whether the search took the index. The ANN partition node carries
-- the index uuid, and a freshly built index gets a new one on every run, so the uuid is stripped before
-- the assertion instead of transcribing a plan snapshot that would differ on each run.
\set index_uuids 'uuid=[0-9a-f-]{36}'

EXPLAIN (FORMAT JSON)
SELECT id FROM lance_vector_search('fixed_vectors', 'embedding', [10,0,0,0,0,0,0,0],
                                   k => 5, use_index => true) \gset

SELECT json_extract_string(CAST(:'explain_value' AS JSON) -> 0 ->> 'extra_info',
                           '$."Lance Use Index"') AS use_index,
       regexp_replace(json_extract_string(CAST(:'explain_value' AS JSON) -> 0 ->> 'extra_info',
                                          '$."Lance Plan (Bind)"'),
                      :'index_uuids', '', 'g') LIKE '%ANNSubIndex: name=fixed_vectors_idx,%'
         AS bind_has_ann_sub_index,
       regexp_replace(json_extract_string(CAST(:'explain_value' AS JSON) -> 0 ->> 'extra_info',
                                          '$."Lance Plan (Bind)"'),
                      :'index_uuids', '', 'g') LIKE '%KNNVectorDistance%'
         AS bind_has_knn_vector_distance;

EXPLAIN (FORMAT JSON)
SELECT id FROM lance_vector_search('fixed_vectors', 'embedding', [10,0,0,0,0,0,0,0],
                                   k => 5, use_index => false) \gset

SELECT json_extract_string(CAST(:'explain_value' AS JSON) -> 0 ->> 'extra_info',
                           '$."Lance Use Index"') AS use_index,
       regexp_replace(json_extract_string(CAST(:'explain_value' AS JSON) -> 0 ->> 'extra_info',
                                          '$."Lance Plan (Bind)"'),
                      :'index_uuids', '', 'g') LIKE '%ANNSubIndex: name=fixed_vectors_idx,%'
         AS bind_has_ann_sub_index,
       regexp_replace(json_extract_string(CAST(:'explain_value' AS JSON) -> 0 ->> 'extra_info',
                                          '$."Lance Plan (Bind)"'),
                      :'index_uuids', '', 'g') LIKE '%KNNVectorDistance%'
         AS bind_has_knn_vector_distance;

-- A variable-length list is not a vector: the search names the column and the FLOAT[N] declaration
-- that replaces it, instead of surfacing a Lance type error.
CREATE TABLE list_vectors (id BIGINT, embedding DOUBLE[]);

INSERT INTO list_vectors VALUES (1, [0.1, 0.2]), (2, [0.3, 0.4]);

SELECT * FROM lance_vector_search('list_vectors', 'embedding', [0.1, 0.2], k => 1);

-- DROP INDEX names the index; the dataset keeps its files until VACUUM reclaims them.
DROP INDEX fixed_vectors_idx;

SELECT count(*) FROM pg_catalog.pg_indexes
WHERE schemaname = 'public' AND tablename = 'fixed_vectors';

USE hyleon;

DROP DATABASE vec_db;

PURGE DATABASE vec_db;
