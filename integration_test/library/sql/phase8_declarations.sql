SELECT udf_double(3);
DROP FUNCTION IF EXISTS udf_double;
CREATE OR REPLACE FUNCTION udf_double(x INTEGER) RETURNS INTEGER AS 'hyleon_test_udf', 'udf_double' LANGUAGE C;
SELECT udf_double(3);
DROP FUNCTION udf_add;
CREATE FUNCTION udf_add(x INTEGER) RETURNS INTEGER AS 'hyleon_test_udf', 'udf_add' LANGUAGE C;
CREATE OR REPLACE FUNCTION udf_add(x INTEGER) RETURNS INTEGER AS 'hyleon_test_udf', 'udf_add' LANGUAGE C;
SELECT udf_add(1);
CREATE OR REPLACE FUNCTION udf_add(x BIGINT) RETURNS BIGINT AS 'hyleon_test_udf', 'udf_add' LANGUAGE C;
