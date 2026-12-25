-- Ensure OPERATOR_ROWS_SCANNED reflects Lance point lookups

PRAGMA enable_profiling = 'json';

PRAGMA profiling_output = '/tmp/hyleon-pg-regress/scratch/profiling_rows_scanned/profiling_output.json';

SET tracked_metrics = ['operator.rows_scanned'];

SELECT name FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE _rowid IN (0, 1, 2, 4);

PRAGMA disable_profiling;

SELECT
	CAST(regexp_extract(
		content,
		'"rows_scanned"[[:space:]]*:[[:space:]]*([0-9]+)',
		1
	) AS BIGINT)
FROM read_text('/tmp/hyleon-pg-regress/scratch/profiling_rows_scanned/profiling_output.json');
