-- Exec pushdown preserves CAST semantics in GROUP BY

COPY (
  SELECT
    TIMESTAMP '2020-01-01 00:00:00' AS ts,
    1.0::DOUBLE AS v
  UNION ALL
  SELECT
    TIMESTAMP '2020-01-01 12:00:00' AS ts,
    2.0::DOUBLE AS v
  UNION ALL
  SELECT
    TIMESTAMP '2020-01-02 00:00:00' AS ts,
    3.0::DOUBLE AS v
) TO '/tmp/hyleon-pg-regress/scratch/exec_pushdown_cast_group_by/tmp/exec_pushdown_cast_group_by.lance' (FORMAT lance, mode 'overwrite');

EXPLAIN (FORMAT JSON)
SELECT CAST(ts AS DATE) AS d, sum(v) AS s
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_cast_group_by/tmp/exec_pushdown_cast_group_by.lance'
GROUP BY d
ORDER BY d;

SELECT CAST(ts AS DATE) AS d, sum(v) AS s
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_cast_group_by/tmp/exec_pushdown_cast_group_by.lance'
GROUP BY d
ORDER BY d;
