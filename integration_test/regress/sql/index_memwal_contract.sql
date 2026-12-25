-- Persistent Lance indexes cover manifest fragments only, not MemWAL rows. Reads still return
-- MemWAL rows through the overlay, and partial indexes fall back to scanning uncovered fragments
-- before and after a MemWAL flush that does not maintain the index.

CREATE DATABASE inc_memwal_db LOCATION '/tmp/hyleon-pg-regress/scratch/index_memwal_contract/inc_memwal_db';

COPY (
  SELECT i::BIGINT AS id,
         [ i::FLOAT, 0, 0, 0 ]::FLOAT[4] AS vec,
         ('puppy ' || i)::VARCHAR AS text
  FROM range(1, 101) t(i)
) TO '/tmp/hyleon-pg-regress/scratch/index_memwal_contract/inc_memwal_db/docs.lance'
  (FORMAT lance, mode 'overwrite');

COPY (
  SELECT i::BIGINT AS id,
         [ i::FLOAT, 0, 0, 0 ]::FLOAT[4] AS vec,
         ('puppy ' || i)::VARCHAR AS text
  FROM range(101, 201) t(i)
) TO '/tmp/hyleon-pg-regress/scratch/index_memwal_contract/inc_memwal_db/docs.lance'
  (FORMAT lance, mode 'append');

CREATE TABLE inc_memwal_db.public.docs
  LOCATION '/tmp/hyleon-pg-regress/scratch/index_memwal_contract/inc_memwal_db/docs.lance';

\o /dev/null
CREATE INDEX docs_btree_partial ON inc_memwal_db.public.docs USING BTREE (id)
  WITH (mode = 'append') FROM (SELECT 0::BIGINT);
CREATE INDEX docs_vec_partial ON inc_memwal_db.public.docs USING IVF_FLAT (vec)
  WITH (mode = 'append', num_partitions = 1, metric_type = 'l2') FROM (SELECT 0::BIGINT);
CREATE INDEX docs_fts_partial ON inc_memwal_db.public.docs USING INVERTED (text)
  WITH (mode = 'append') FROM (SELECT 0::BIGINT);
\o

-- Fragment 1 is uncovered: scalar equality, vector k=1 and FTS all still return its rows.
SELECT id FROM inc_memwal_db.public.docs WHERE id = 150;
SELECT id FROM inc_memwal_db.public.docs WHERE id >= 150 ORDER BY id LIMIT 2;
SELECT id FROM lance_vector_search('inc_memwal_db.public.docs', 'vec', [150, 0, 0, 0]::FLOAT[4], k = 1, use_index = true);
SELECT count(*) AS fts_count, min(id) AS fts_min, max(id) AS fts_max
FROM lance_fts('inc_memwal_db.public.docs', 'text', 'puppy', k = 300);

-- Existing indexes stay manifest-only; subsequent MemWAL rows are read through the overlay.
CREATE TABLE inc_memwal_db.public.memdoc (id BIGINT, vec FLOAT[4], text VARCHAR);
INSERT INTO inc_memwal_db.public.memdoc
  SELECT i::BIGINT, [ i::FLOAT, 0, 0, 0 ]::FLOAT[4], ('puppy ' || i)::VARCHAR
  FROM range(1, 101) t(i);

\o /dev/null
CREATE INDEX memdoc_btree_idx ON inc_memwal_db.public.memdoc USING BTREE (id);
CREATE INDEX memdoc_vec_idx ON inc_memwal_db.public.memdoc USING IVF_FLAT (vec)
  WITH (num_partitions = 1, metric_type = 'l2');
CREATE INDEX memdoc_fts_idx ON inc_memwal_db.public.memdoc USING INVERTED (text);
\o

INSERT INTO inc_memwal_db.public.memdoc VALUES (500, [500, 0, 0, 0]::FLOAT[4], 'puppy new');

SELECT count(*) AS memdoc_rows FROM inc_memwal_db.public.memdoc;
SELECT len(fragments) AS memdoc_fragments FROM pg_catalog.hyleon_table
WHERE catalog_name = 'inc_memwal_db' AND table_name = 'memdoc';
SELECT index_name, len(covered_fragments) AS covered_count, len(uncovered_fragments) AS uncovered_count,
       rows_indexed
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_memwal_db' AND table_name = 'memdoc'
ORDER BY index_name;
SELECT id FROM inc_memwal_db.public.memdoc WHERE id = 500;
SELECT id FROM lance_vector_search('inc_memwal_db.public.memdoc', 'vec', [500, 0, 0, 0]::FLOAT[4], k = 1, use_index = true);
SELECT count(*) AS memdoc_fts_rows FROM lance_fts('inc_memwal_db.public.memdoc', 'text', 'puppy', k = 300);
SELECT count(*) AS memdoc_hybrid_rows FROM (
  SELECT id FROM lance_hybrid_search('inc_memwal_db.public.memdoc', 'vec', [500, 0, 0, 0]::FLOAT[4], 'text', 'puppy', k = 200, use_index = true)
) h;

-- Flush MemWAL without maintaining indexes: the new fragment is uncovered and still queried.
\o /dev/null
OPTIMIZE TABLE inc_memwal_db.public.memdoc WITH (index_maintenance = false);
\o
SELECT index_name, len(covered_fragments) AS covered_count, len(uncovered_fragments) AS uncovered_count,
       rows_indexed
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_memwal_db' AND table_name = 'memdoc'
ORDER BY index_name;
SELECT id FROM inc_memwal_db.public.memdoc WHERE id = 500;
SELECT id FROM lance_vector_search('inc_memwal_db.public.memdoc', 'vec', [500, 0, 0, 0]::FLOAT[4], k = 1, use_index = true);
SELECT count(*) AS memdoc_fts_after_flush FROM lance_fts('inc_memwal_db.public.memdoc', 'text', 'puppy', k = 300);

USE hyleon;

DROP DATABASE inc_memwal_db;

PURGE DATABASE inc_memwal_db;
