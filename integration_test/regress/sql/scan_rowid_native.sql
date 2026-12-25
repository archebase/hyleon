-- Point lookup and projection via DuckDB `rowid`

-- Basic ordering: output matches the IN-list order
SELECT name FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE rowid IN (2, 0, 4);

-- Duplicate row ids: output preserves duplicates
SELECT name FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE rowid IN (1, 1, 3);

-- Project `rowid` (cast to BIGINT for stable test typing)
SELECT name, CAST(rowid AS BIGINT) FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE rowid IN (2, 0, 4);

-- `rowid` matches `_rowid`
SELECT COUNT(*) FROM (
  SELECT CAST(rowid AS BIGINT) AS r, _rowid AS u FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance'
) WHERE r != u;
