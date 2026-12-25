CREATE OR REPLACE FUNCTION udf_add(x INTEGER) RETURNS INTEGER AS 'hyleon_test_udf', 'udf_add' LANGUAGE C;
SELECT udf_add(1);
