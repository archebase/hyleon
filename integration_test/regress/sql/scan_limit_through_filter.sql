-- LIMIT pushdown through LOGICAL_FILTER nodes (e.g. LIKE patterns)

-- --- LIKE creates a LOGICAL_FILTER that Lance can handle ---
-- Non-prefix LIKE patterns (e.g. '%li%') are kept as LOGICAL_FILTER by DuckDB
-- because LancePushdownExpression rejects them. Our optimizer should traverse
-- through the FILTER, verify Lance can handle the expression, and push LIMIT.

-- LIKE + LIMIT: limit should be pushed down
EXPLAIN (FORMAT JSON) SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name LIKE '%li%' LIMIT 1;

-- Correctness: LIKE '%li%' matches Alice and Charlie, LIMIT 1 returns 1 row
SELECT count(*) FROM (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name LIKE '%li%' LIMIT 1);

-- LIKE + LIMIT + OFFSET correctness
SELECT count(*) FROM (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name LIKE '%li%' LIMIT 1 OFFSET 1);

-- Verify all matching rows without LIMIT
SELECT count(*) FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name LIKE '%li%';

-- ILIKE + LIMIT: case-insensitive LIKE should also push down
EXPLAIN (FORMAT JSON) SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name ILIKE '%LI%' LIMIT 2;

SELECT count(*) FROM (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name ILIKE '%LI%' LIMIT 2);

-- --- Simple WHERE + LIMIT (no LOGICAL_FILTER, absorbed into TableFilterSet) ---
-- These test the existing LIMIT pushdown path still works

EXPLAIN (FORMAT JSON) SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE age > 30 LIMIT 2;

SELECT count(*) FROM (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE age > 30 LIMIT 2);

-- WHERE + LIMIT with all rows filtered
SELECT count(*) FROM (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE age > 100 LIMIT 5);

-- --- Non-pushable FILTER: LIMIT must NOT be pushed ---
-- When a LOGICAL_FILTER contains expressions Lance cannot convert to filter IR
-- (e.g. LIKE with a non-constant pattern), the optimizer must keep the LIMIT
-- node in the plan so DuckDB applies it after its own filtering.

-- Non-constant LIKE pattern: Lance cannot build filter IR for col LIKE col
EXPLAIN (FORMAT JSON) SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name LIKE name LIMIT 2;

-- Correctness: every name matches itself, all 5 rows pass, LIMIT 2 returns 2
SELECT count(*) FROM (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name LIKE name LIMIT 2);

-- Non-constant ILIKE pattern: same bail-out
EXPLAIN (FORMAT JSON) SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name ILIKE name LIMIT 3;

SELECT count(*) FROM (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE name ILIKE name LIMIT 3);

-- Mix: non-pushable FILTER + simple WHERE. Simple filter goes to TableFilterSet
-- but the non-pushable LIKE stays as LOGICAL_FILTER, blocking LIMIT pushdown.
EXPLAIN (FORMAT JSON) SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE age > 30 AND name LIKE name LIMIT 2;

-- age > 30 matches Charlie(35), David(40), Eve(45). All pass name LIKE name. LIMIT 2 → 2.
SELECT count(*) FROM (SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance' WHERE age > 30 AND name LIKE name LIMIT 2);
