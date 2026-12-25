-- Exec pushdown must not ignore TABLESAMPLE

COPY (SELECT i AS v FROM range(0, 200000) t(i))
TO '/tmp/hyleon-pg-regress/scratch/exec_pushdown_tablesample/tmp/exec_pushdown_tablesample.lance' (FORMAT lance, mode 'overwrite');

-- A sampled aggregate returns roughly a tenth of the table, not all of it.
SELECT count(*) BETWEEN 8000 AND 40000
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_tablesample/tmp/exec_pushdown_tablesample.lance' TABLESAMPLE SYSTEM (10 PERCENT);

SELECT count(*) BETWEEN 800 AND 4000
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_tablesample/tmp/exec_pushdown_tablesample.lance' TABLESAMPLE SYSTEM (1 PERCENT);

-- The same shape with a filter is pushed down by the scan itself; it pins the expected magnitude.
SELECT count(*) BETWEEN 1000 AND 6000
FROM '/tmp/hyleon-pg-regress/scratch/exec_pushdown_tablesample/tmp/exec_pushdown_tablesample.lance'
TABLESAMPLE SYSTEM (10 PERCENT) WHERE v % 7 = 3;
