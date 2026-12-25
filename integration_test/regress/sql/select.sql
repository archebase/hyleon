-- The queries a PostgreSQL user writes first, on the shape this database is for: joins, grouping, a
-- subquery, a window function and an ordered limit. The rows come from VALUES lists instead of
-- INSERTs so the file asserts query results only.
WITH sel_a(id, name) AS (VALUES (1, 'one'), (2, 'two'), (3, NULL)),
     sel_b(id, score) AS (VALUES (1, 10), (1, 20), (2, 30))
SELECT a.id, a.name, sum(b.score) AS total
FROM sel_a a JOIN sel_b b ON a.id = b.id
GROUP BY a.id, a.name
HAVING sum(b.score) > 10
ORDER BY total DESC, a.id;

WITH sel_a(id, name) AS (VALUES (1, 'one'), (2, 'two'), (3, NULL)),
     sel_b(id, score) AS (VALUES (1, 10), (1, 20), (2, 30))
SELECT a.id, a.name, b.score
FROM sel_a a LEFT JOIN sel_b b ON a.id = b.id
ORDER BY a.id, b.score NULLS LAST;

WITH sel_b(id, score) AS (VALUES (1, 10), (1, 20), (2, 30)),
     totals AS (SELECT id, sum(score) AS total FROM sel_b GROUP BY id)
SELECT id, total FROM totals WHERE total >= 20 ORDER BY id;

WITH sel_b(id, score) AS (VALUES (1, 10), (1, 20), (2, 30))
SELECT id, score,
       row_number() OVER (PARTITION BY id ORDER BY score DESC) AS rank_in_id
FROM sel_b
ORDER BY id, score DESC;

WITH sel_a(id, name) AS (VALUES (1, 'one'), (2, 'two'), (3, NULL))
SELECT name FROM sel_a ORDER BY name NULLS LAST LIMIT 2;

WITH sel_a(id, name) AS (VALUES (1, 'one'), (2, 'two'), (3, NULL))
SELECT count(*) AS rows_total, count(name) AS rows_with_name FROM sel_a;
