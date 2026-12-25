-- The plan a client reads back. The tree renderer is the default, and TIMING OFF is what makes the
-- transcription comparable: the duration and the bytes read change between two runs.
EXPLAIN SELECT 1;
EXPLAIN (FORMAT tree) SELECT * FROM range(3);
EXPLAIN (ANALYZE, TIMING OFF) SELECT count(*) FROM range(100);
EXPLAIN (ANALYZE, TIMING OFF, FORMAT tree) SELECT count(*) FROM range(100);
