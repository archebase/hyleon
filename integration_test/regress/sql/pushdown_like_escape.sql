-- A LIKE filter must reach Lance only with the escape character Lance implements, which is the
-- backslash. Every other escape stays with DuckDB and must still return the right rows.

COPY (SELECT s FROM (VALUES ('a%'), ('abc'), ('a!b'), ('a#c'), ('a$d')) t(s))
TO '/tmp/hyleon-pg-regress/scratch/pushdown_like_escape/tmp/pushdown_like_escape.lance' (FORMAT lance, mode 'overwrite');

CREATE TABLE ctl_pushdown_like_escape AS
  SELECT * FROM '/tmp/hyleon-pg-regress/scratch/pushdown_like_escape/tmp/pushdown_like_escape.lance';

-- '#' is a legal PostgreSQL escape that Lance refuses, so the scan must not take it.
SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_like_escape/tmp/pushdown_like_escape.lance'
WHERE s LIKE 'a#%' ESCAPE '#' ORDER BY s;

SELECT s FROM ctl_pushdown_like_escape
WHERE s LIKE 'a#%' ESCAPE '#' ORDER BY s;

-- ILIKE carries the same rule.
SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_like_escape/tmp/pushdown_like_escape.lance'
WHERE s ILIKE 'a#%' ESCAPE '#' ORDER BY s;

-- An escape the gate refuses must not change what the query returns under LIMIT either.
SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_like_escape/tmp/pushdown_like_escape.lance'
WHERE s LIKE 'a#%' ESCAPE '#' ORDER BY s LIMIT 1;

-- The backslash is the escape Lance implements, so it keeps taking the pushdown path.
SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_like_escape/tmp/pushdown_like_escape.lance'
WHERE s LIKE 'a\%' ESCAPE '\' ORDER BY s;

SELECT s FROM '/tmp/hyleon-pg-regress/scratch/pushdown_like_escape/tmp/pushdown_like_escape.lance'
WHERE s LIKE 'a\%' ESCAPE '\' ORDER BY s LIMIT 1;

-- The same rule on a plain table scan, which does not go through Lance at all.
SELECT s FROM ctl_pushdown_like_escape
WHERE s LIKE 'a\%' ESCAPE '\' ORDER BY s;
