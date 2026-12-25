-- Path-based scans keep working while a Lance directory namespace is the current catalog

ATTACH '/tmp/hyleon-pg-regress/lance/test/data' AS ns_namespace_path_fallback (TYPE LANCE);

USE ns_namespace_path_fallback;

-- A path is not a directory namespace table name. The binder must fall back to
-- DuckDB's path scan instead of failing on the namespace name check.
SELECT count(*) FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance';

SELECT count(*) FROM '/tmp/hyleon-pg-regress/lance/test/data/tpch_sf0_01/customer.lance';

SELECT count(*) FROM '/tmp/hyleon-pg-regress/lance/test/data/test_data.lance';

-- Other path readers are unaffected while a Lance catalog is the current catalog.
COPY (SELECT 1::BIGINT AS a) TO '/tmp/hyleon-pg-regress/scratch/namespace_path_fallback/path_fallback.csv' (FORMAT csv);

SELECT count(*) FROM '/tmp/hyleon-pg-regress/scratch/namespace_path_fallback/path_fallback.csv';

-- Namespace tables still resolve by name.
SELECT count(*) FROM test_data;

SELECT count(*) FROM ns_namespace_path_fallback.test_data;

-- DDL still rejects names that would escape the namespace root.
CREATE TABLE "escaping/path" (a BIGINT);
