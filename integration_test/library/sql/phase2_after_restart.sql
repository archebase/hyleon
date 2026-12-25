SELECT udf_add(42);
SELECT count(*) FROM udf_range(3);
DROP FUNCTION udf_range;
SELECT count(*) FROM udf_range(3);
SELECT name, state FROM hyleon_functions() ORDER BY name;
DROP FUNCTION udf_range;
DROP FUNCTION IF EXISTS udf_range;
