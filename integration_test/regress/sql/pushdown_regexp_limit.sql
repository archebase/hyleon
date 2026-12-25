-- A regexp filter that Lance cannot encode must not be pushed down under a LIMIT

COPY (SELECT s FROM (VALUES ('abc'), ('a.c'), ('xyz')) t(s))
TO '/tmp/hyleon-pg-regress/scratch/pushdown_regexp_limit/tmp/pushdown_regexp_limit.lance' (FORMAT lance, mode 'overwrite');

CREATE TABLE ctl_pushdown_regexp_limit AS
  SELECT * FROM '/tmp/hyleon-pg-regress/scratch/pushdown_regexp_limit/tmp/pushdown_regexp_limit.lance';

-- 'p' is a DuckDB regexp option Lance does not implement, so the filter has to stay with DuckDB,
-- LIMIT included.
SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_regexp_limit/tmp/pushdown_regexp_limit.lance'
WHERE regexp_matches(s, 'a.c', 'p') ORDER BY s;

SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_regexp_limit/tmp/pushdown_regexp_limit.lance'
WHERE regexp_matches(s, 'a.c', 'p') ORDER BY s LIMIT 5;

SELECT s FROM ctl_pushdown_regexp_limit
WHERE regexp_matches(s, 'a.c', 'p') ORDER BY s LIMIT 5;

SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_regexp_limit/tmp/pushdown_regexp_limit.lance'
WHERE regexp_matches(s, 'a.c', 'p') ORDER BY s LIMIT 1;

-- Supported options keep taking the pushdown path, LIMIT included.
SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_regexp_limit/tmp/pushdown_regexp_limit.lance'
WHERE regexp_matches(s, 'A.C', 'i') ORDER BY s LIMIT 5;

SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_regexp_limit/tmp/pushdown_regexp_limit.lance'
WHERE regexp_matches(s, 'a.c') ORDER BY s LIMIT 5;
