-- A client's function library declared as SQL functions: the declaration, what a client can call,
-- what the registry reports, and the errors a declaration can run into. The restart that has to load
-- the functions again is scripts/run_integration.sh udf_library's subject, not this file's.
CREATE FUNCTION udf_add(x INTEGER) RETURNS INTEGER AS 'hyleon_test_udf', 'udf_add' LANGUAGE C;
SELECT udf_add(41);
CREATE FUNCTION udf_range(n BIGINT) RETURNS TABLE(range BIGINT) AS 'hyleon_test_udf', 'udf_range' LANGUAGE C;
SELECT count(*), min(range), max(range) FROM udf_range(5);
SELECT name, state, library, length(created_at) > 0 AS has_created_at
FROM hyleon_functions() ORDER BY name;
-- A two-argument declaration covers its overload, whichever way the separator is spelled: the
-- engine renders the type list as VARCHAR, INTEGER, and a declaration written without the space
-- names the same overload.
CREATE FUNCTION udf_pair(uri VARCHAR,n INTEGER) RETURNS INTEGER AS 'hyleon_test_udf', 'udf_pair' LANGUAGE C;
SELECT udf_pair('/cam_0', 41), udf_pair('/other', 41);
-- The first argument takes part in the result, and a NULL in either argument makes the row NULL.
SELECT udf_pair('/cam_0', 41) = udf_pair('/other', 41) AS same_result;
SELECT udf_pair(NULL, 41) IS NULL AS null_uri, udf_pair('/cam_0', NULL) IS NULL AS null_value;
-- A declaration the server cannot honour says what is wrong with it.
CREATE FUNCTION udf_missing(x INTEGER) RETURNS INTEGER AS 'not_a_library' LANGUAGE C;
CREATE FUNCTION udf_outside(x INTEGER) RETURNS INTEGER AS '/etc/hyleon_outside.duckdb_extension' LANGUAGE C;
CREATE FUNCTION udf_double(x BIGINT) RETURNS BIGINT AS 'hyleon_test_udf', 'udf_double' LANGUAGE C;
CREATE FUNCTION udf_wrong_language(x INTEGER) RETURNS INTEGER AS 'hyleon_test_udf' LANGUAGE sql;
CREATE FUNCTION udf_add(x INTEGER) RETURNS INTEGER AS 'hyleon_test_udf', 'udf_add' LANGUAGE C;
-- The macro form of CREATE FUNCTION is the engine's, and DROP FUNCTION reaches either kind.
CREATE FUNCTION udf_macro(x) AS x + 1;
SELECT udf_macro(1);
DROP FUNCTION udf_macro;
SELECT udf_macro(1);
-- A dropped function is gone now and stays dropped: the registry keeps the row, the call does not.
DROP FUNCTION udf_range;
SELECT count(*) FROM udf_range(3);
DROP FUNCTION udf_range;
DROP FUNCTION IF EXISTS udf_range;
-- Declaring it again brings it back.
CREATE OR REPLACE FUNCTION udf_range(n BIGINT) RETURNS TABLE(range BIGINT) AS 'hyleon_test_udf', 'udf_range' LANGUAGE C;
SELECT count(*) FROM udf_range(3);
DROP FUNCTION udf_add;
DROP FUNCTION udf_range;
SELECT name, state FROM hyleon_functions() ORDER BY name;
