-- MERGE INTO RETURNING (including merge_action) on Lance tables

PRAGMA threads=4;

ATTACH '/tmp/hyleon-pg-regress/scratch/dml_merge_returning/tmp' AS merge_ret_ns_dml_merge_returning (TYPE LANCE);

CREATE OR REPLACE TABLE merge_ret_ns_dml_merge_returning.public.lance_merge_returning AS
SELECT 1::BIGINT AS id, 'a'::VARCHAR AS s
UNION ALL
SELECT 2::BIGINT AS id, 'b'::VARCHAR AS s;

MERGE INTO merge_ret_ns_dml_merge_returning.public.lance_merge_returning AS t
USING (SELECT 2::BIGINT AS id, 'bb'::VARCHAR AS s) AS src
ON t.id = src.id
WHEN MATCHED THEN UPDATE SET s = src.s
RETURNING merge_action, id, s;

MERGE INTO merge_ret_ns_dml_merge_returning.public.lance_merge_returning AS t
USING (SELECT 3::BIGINT AS id, 'c'::VARCHAR AS s) AS src
ON t.id = src.id
WHEN NOT MATCHED THEN INSERT (id, s) VALUES (src.id, src.s)
RETURNING merge_action, id, s;

MERGE INTO merge_ret_ns_dml_merge_returning.public.lance_merge_returning AS t
USING (SELECT 1::BIGINT AS id) AS src
ON t.id = src.id
WHEN MATCHED THEN DELETE
RETURNING merge_action, id, s;

MERGE INTO merge_ret_ns_dml_merge_returning.public.lance_merge_returning AS t
USING (SELECT 10::BIGINT AS id, 'x'::VARCHAR AS s) AS src
ON t.id = src.id
WHEN NOT MATCHED THEN INSERT (id, s) VALUES (src.id, src.s)
RETURNING id, s, merge_action;

SELECT id, s FROM merge_ret_ns_dml_merge_returning.public.lance_merge_returning ORDER BY id;

DETACH merge_ret_ns_dml_merge_returning;
