-- Aggregate arguments go through the same pushdown and cast gate as group expressions

COPY (
  SELECT 1.5::DOUBLE AS d, '1.5'::VARCHAR AS s
  UNION ALL SELECT 2.5, '2.5'
  UNION ALL SELECT -1.5, '-1.5'
) TO '/tmp/hyleon-pg-regress/scratch/exec_pushdown_agg_argument/tmp/exec_pushdown_agg_argument.lance' (FORMAT lance, mode 'overwrite');

CREATE TABLE ctl_exec_pushdown_agg_argument AS
  SELECT * FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_agg_argument/tmp/exec_pushdown_agg_argument.lance';

-- DuckDB rounds DOUBLE -> BIGINT half to even, and parses '-1.5' the same way.
SELECT min(CAST(d AS BIGINT)) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_agg_argument/tmp/exec_pushdown_agg_argument.lance';

SELECT min(CAST(d AS BIGINT)) FROM ctl_exec_pushdown_agg_argument;

SELECT CAST(sum(CAST(d AS BIGINT)) AS BIGINT) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_agg_argument/tmp/exec_pushdown_agg_argument.lance';

SELECT CAST(sum(CAST(d AS BIGINT)) AS BIGINT) FROM ctl_exec_pushdown_agg_argument;

-- A VARCHAR -> BIGINT cast must not fail inside Lance: DuckDB accepts these values.
SELECT min(CAST(s AS BIGINT)) FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_agg_argument/tmp/exec_pushdown_agg_argument.lance';

SELECT min(CAST(s AS BIGINT)) FROM ctl_exec_pushdown_agg_argument;
