-- A predicate the scan cannot push down is applied by the engine once a batch has arrived, and the
-- scan reuses the chunk it filled. A batch that a filter emptied used to leave that chunk holding a
-- selection, so the next batch failed on its cardinality: an internal error, and a database that had
-- to be restarted. Everything after the arithmetic below only answers if the scan survived it.

CREATE TABLE post_filter_entries (n BIGINT, ts TIMESTAMPTZ);
INSERT INTO post_filter_entries
  SELECT i, TIMESTAMPTZ '2024-01-01 00:00:00+00' + (i || ' minutes')::INTERVAL
  FROM range(0, 5000) t(i);

-- The control: a bare column comparison is pushed into the scan.
SELECT count(*) FROM post_filter_entries
 WHERE ts BETWEEN TIMESTAMPTZ '2024-01-01 00:00:00+00' AND TIMESTAMPTZ '2024-01-02 00:00:00+00';

-- Arithmetic the scan cannot push down, in the predicate and in a projection.
SELECT count(*) FROM post_filter_entries
 WHERE (ts + INTERVAL '0 seconds') BETWEEN TIMESTAMPTZ '2024-01-01 00:00:00+00' AND TIMESTAMPTZ '2024-01-02 00:00:00+00';
SELECT count(*) FROM (SELECT ts + INTERVAL '0 seconds' AS shifted FROM post_filter_entries) x
 WHERE shifted BETWEEN TIMESTAMPTZ '2024-01-01 00:00:00+00' AND TIMESTAMPTZ '2024-01-02 00:00:00+00';

-- AT TIME ZONE produces a timestamp without one, which the scan cannot push either.
SELECT count(*) FROM post_filter_entries
 WHERE (ts AT TIME ZONE 'UTC') BETWEEN TIMESTAMP '2023-12-31 00:00:00' AND TIMESTAMP '2024-01-02 00:00:00';

-- The engine is still serving, and the rows are all there.
SELECT 1;
SELECT count(*) FROM post_filter_entries;

-- A deferred column is materialized after the batch arrives, so a filter over it owns a chunk the
-- scan hands back as well.
CREATE TABLE post_filter_items (n BIGINT, payload JSON, pairs BIGINT[]);
INSERT INTO post_filter_items
  SELECT i, CAST('{"v":' || i || '}' AS JSON), ARRAY[i, i + 1] FROM range(0, 3000) t(i);
SELECT count(*) FROM post_filter_items WHERE CAST(payload ->> 'v' AS BIGINT) > 1000;
SELECT count(*) FROM post_filter_items WHERE len(pairs) = 2 AND n < 50;

DROP TABLE post_filter_items;
DROP TABLE post_filter_entries;
