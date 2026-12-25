-- Blob v2 descriptor columns use Lance scanner schema

SELECT column_name, column_type
FROM (DESCRIBE SELECT * FROM '/tmp/hyleon-pg-regress/lance/test/data/blob_v2_descriptions.lance')
ORDER BY column_name;

SELECT id, payload.size
FROM '/tmp/hyleon-pg-regress/lance/test/data/blob_v2_descriptions.lance'
ORDER BY id;

SELECT count(*)
FROM '/tmp/hyleon-pg-regress/lance/test/data/blob_v2_descriptions.lance'
WHERE payload.size > 0;
