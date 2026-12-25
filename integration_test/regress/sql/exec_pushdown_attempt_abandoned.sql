-- An exec pushdown attempt the engine rejects is abandoned and reported, not silently dropped

COPY (
  SELECT TIMESTAMP '2020-01-01 00:00:00' AS ts, 1.0::DOUBLE AS v
  UNION ALL SELECT TIMESTAMP '2020-01-01 12:00:00' AS ts, 2.0::DOUBLE AS v
  UNION ALL SELECT TIMESTAMP '2020-01-02 00:00:00' AS ts, 3.0::DOUBLE AS v
) TO '/tmp/hyleon-pg-regress/scratch/exec_pushdown_attempt_abandoned/exec_pushdown_abandoned/data.lance' (FORMAT lance, mode 'overwrite');

SET logging_level = 'warning';

SET enable_logging = true;

-- The encoder accepts this plan and the engine rejects the exec IR built for it. The optimizer
-- abandons the attempt and the query keeps an answer: the DuckDB operators answer it, or a second
-- attempt with a different shape does.
SELECT CAST(ts AS DATE) AS d, sum(v) AS s
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_attempt_abandoned/exec_pushdown_abandoned/data.lance'
GROUP BY d
ORDER BY d;

-- The abandoned attempt is in the log. An engine that rejects what the encoder produced is a defect
-- of this optimizer, and it is reported instead of disappearing behind a slower plan.
SELECT count(*) > 0 FROM duckdb_logs WHERE message LIKE 'Lance exec pushdown:%';

SET enable_logging = false;
