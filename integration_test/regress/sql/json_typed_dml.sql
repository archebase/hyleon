-- A JSON column keeps one layout from INSERT through UPDATE and MERGE: the UPDATE writes back the
-- values it scanned, and a MERGE that rewrites matched rows and inserts new ones leaves the
-- dataset readable. Documents of different lengths and a NULL go through every step.

ATTACH '/tmp/hyleon-pg-regress/scratch/json_typed_dml/tmp' AS ns_json_typed_dml (TYPE LANCE);
SET search_path = ns_json_typed_dml.public;

CREATE TABLE json_doc (id BIGINT, f JSON);

INSERT INTO json_doc VALUES
  (1, '{"a": 1}'),
  (2, '{"a": 2, "pad": "0123456789abcdef"}'),
  (3, NULL);

SELECT id, f ->> 'a' AS a FROM json_doc ORDER BY id;

-- The rewrite replaces a short document with a longer one, a long one with a short one, and a
-- NULL with a document.
UPDATE json_doc SET f = '{"a": 10, "pad": "ab"}' WHERE id = 1;
UPDATE json_doc SET f = '{"a": 20, "pad": "short"}' WHERE id >= 2;

SELECT id, f ->> 'a' AS a, f ->> 'pad' AS pad FROM json_doc ORDER BY id;

-- A MERGE that updates one matched row and inserts one unmatched row, run twice, is idempotent.
MERGE INTO json_doc AS t
USING (
  SELECT 2::BIGINT AS id, '{"a": 200, "pad": "0123456789abcdef"}'::JSON AS f
  UNION ALL
  SELECT 4::BIGINT AS id, '{"a": 4}'::JSON AS f
) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET f = src.f
WHEN NOT MATCHED THEN INSERT (id, f) VALUES (src.id, src.f);

SELECT id, f ->> 'a' AS a, f ->> 'pad' AS pad FROM json_doc ORDER BY id;

MERGE INTO json_doc AS t
USING (
  SELECT 2::BIGINT AS id, '{"a": 200, "pad": "0123456789abcdef"}'::JSON AS f
  UNION ALL
  SELECT 4::BIGINT AS id, '{"a": 4}'::JSON AS f
) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET f = src.f
WHEN NOT MATCHED THEN INSERT (id, f) VALUES (src.id, src.f);

SELECT count(*) FROM json_doc;

DROP TABLE json_doc;

DETACH ns_json_typed_dml;
