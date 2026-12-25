-- Concurrent append on the same fragment uses optimistic concurrency: one session commits the
-- fragment, the other observes a 40001 conflict. Both sessions read the same coverage before either
-- build commits, so the test uses a vector index large enough to overlap the two builds.

CREATE DATABASE inc_conflict_db LOCATION '/tmp/hyleon-pg-regress/scratch/index_incremental_conflict/inc_conflict_db';

COPY (
  SELECT i::BIGINT AS id,
         [ (i % 7)::FLOAT, (i % 11)::FLOAT, (i % 13)::FLOAT, (i % 17)::FLOAT,
           (i % 19)::FLOAT, (i % 23)::FLOAT, (i % 29)::FLOAT, (i % 31)::FLOAT,
           (i % 37)::FLOAT, (i % 41)::FLOAT, (i % 43)::FLOAT, (i % 47)::FLOAT,
           (i % 53)::FLOAT, (i % 59)::FLOAT, (i % 61)::FLOAT, (i % 67)::FLOAT ]::FLOAT[16] AS embedding
  FROM range(1, 30001) t(i)
) TO '/tmp/hyleon-pg-regress/scratch/index_incremental_conflict/inc_conflict_db/events.lance'
  (FORMAT lance, mode 'overwrite');

COPY (
  SELECT i::BIGINT AS id,
         [ (i % 7)::FLOAT, (i % 11)::FLOAT, (i % 13)::FLOAT, (i % 17)::FLOAT,
           (i % 19)::FLOAT, (i % 23)::FLOAT, (i % 29)::FLOAT, (i % 31)::FLOAT,
           (i % 37)::FLOAT, (i % 41)::FLOAT, (i % 43)::FLOAT, (i % 47)::FLOAT,
           (i % 53)::FLOAT, (i % 59)::FLOAT, (i % 61)::FLOAT, (i % 67)::FLOAT ]::FLOAT[16] AS embedding
  FROM range(30001, 60001) t(i)
) TO '/tmp/hyleon-pg-regress/scratch/index_incremental_conflict/inc_conflict_db/events.lance'
  (FORMAT lance, mode 'append');

CREATE TABLE inc_conflict_db.public.events
  LOCATION '/tmp/hyleon-pg-regress/scratch/index_incremental_conflict/inc_conflict_db/events.lance';

\o /tmp/hyleon-pg-regress/scratch/index_incremental_conflict/create_partial.txt
\pset format unaligned
\pset tuples_only on
CREATE INDEX conflict_idx ON inc_conflict_db.public.events USING IVF_FLAT (embedding)
  WITH (mode = 'append', num_partitions = 1, metric_type = 'l2')
  FROM (SELECT 0::BIGINT AS fragment_id);
\pset tuples_only off
\pset format aligned
\o

SELECT split_part(rtrim(content), '|', 1) AS mode,
       json_extract_string(split_part(rtrim(content), '|', 3), '$.created') AS created
FROM read_text('/tmp/hyleon-pg-regress/scratch/index_incremental_conflict/create_partial.txt');

\! mkdir -p /tmp/hyleon-pg-regress/scratch/index_incremental_conflict/conflict
\! printf '%s\n' '\set VERBOSITY sqlstate' "CREATE INDEX conflict_idx WITH (mode = 'append') FROM (SELECT 1::BIGINT AS fragment_id);" > /tmp/hyleon-pg-regress/scratch/index_incremental_conflict/conflict/append.sql
\! bash -c "cd /tmp/hyleon-pg-regress/scratch/index_incremental_conflict/conflict; psql -X -q -d hyleon -f append.sql > a.out 2>&1 & p1=\$!; psql -X -q -d hyleon -f append.sql > b.out 2>&1 & p2=\$!; wait \$p1 || true; wait \$p2 || true; if grep -q 40001 a.out && grep -q MetricsJSON b.out && ! grep -q 40001 b.out; then echo conflict=one_success_one_40001; elif grep -q 40001 b.out && grep -q MetricsJSON a.out && ! grep -q 40001 a.out; then echo conflict=one_success_one_40001; else echo conflict=unexpected; cat a.out b.out; fi"

SELECT len(covered_fragments) = 2 AS both_fragments_covered,
       len(uncovered_fragments) = 0 AS no_fragment_uncovered,
       rows_indexed = 60000 AS all_rows_indexed
FROM pg_catalog.hyleon_index
WHERE catalog_name = 'inc_conflict_db' AND schema_name = 'public'
  AND table_name = 'events' AND index_name = 'conflict_idx';

USE hyleon;

DROP DATABASE inc_conflict_db;

PURGE DATABASE inc_conflict_db;
