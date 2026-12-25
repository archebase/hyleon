-- P0 exec pushdown (global aggregates + filter) via __lance_exec

COPY (
  SELECT
    1::BIGINT AS id,
    DATE '2020-01-01' AS d,
    TIMESTAMP '2020-01-01 00:00:00' AS ts,
    CAST('9.99' AS DECIMAL(9,2)) AS dec
  UNION ALL
  SELECT
    2::BIGINT AS id,
    DATE '2020-01-03' AS d,
    TIMESTAMP '2020-01-03 00:00:00' AS ts,
    CAST('10.00' AS DECIMAL(9,2)) AS dec
  UNION ALL
  SELECT
    3::BIGINT AS id,
    DATE '2020-01-05' AS d,
    TIMESTAMP '2020-01-05 00:00:00' AS ts,
    CAST('10.01' AS DECIMAL(9,2)) AS dec
  UNION ALL
  SELECT
    4::BIGINT AS id,
    DATE '2020-01-07' AS d,
    NULL::TIMESTAMP AS ts,
    NULL::DECIMAL(9,2) AS dec
) TO '/tmp/hyleon-pg-regress/scratch/exec_pushdown_p0/tmp/exec_pushdown_p0.lance' (FORMAT lance, mode 'overwrite');

SELECT 1;

-- DuckDB decomposes AVG(x) into SUM(x)/COUNT(x) before the optimizer runs. The exec IR cannot
-- express the resulting post-aggregate division, so AVG queries intentionally fall back to the
-- DuckDB aggregate over the Lance scan.
EXPLAIN (FORMAT JSON) SELECT avg(id) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_p0/tmp/exec_pushdown_p0.lance';

EXPLAIN (FORMAT JSON) SELECT sum(dec) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_p0/tmp/exec_pushdown_p0.lance' WHERE id > 1;

SELECT avg(id) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_p0/tmp/exec_pushdown_p0.lance';

SELECT min(d) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_p0/tmp/exec_pushdown_p0.lance';

SELECT sum(dec) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_p0/tmp/exec_pushdown_p0.lance';

SELECT sum(dec) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_p0/tmp/exec_pushdown_p0.lance' WHERE id > 1;

SELECT count(dec) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_p0/tmp/exec_pushdown_p0.lance';
