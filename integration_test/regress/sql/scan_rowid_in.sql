-- Point lookup via `WHERE _rowid IN (...)` rewrite

-- Basic ordering: output matches the IN-list order
SELECT name FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE _rowid IN (2, 0, 4);

-- Duplicate row ids: output preserves duplicates
SELECT name FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE _rowid IN (1, 1, 3);

-- Non-existent row ids: missing ids are ignored
SELECT name FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE _rowid IN (0, 999, 4);
