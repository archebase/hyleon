-- The SQLSTATE a client decides by: a driver turns the code into an exception class, so the code is
-- the contract and the message text is this server's own. The statements whose code still differs
-- from PostgreSQL are in known_differences.sql.
\set VERBOSITY sqlstate
SELECT * FROM no_such_table;
SELECT no_such_column FROM (SELECT 1 AS present) AS t;
SELECT * FROM WHERE;
DROP TABLE err_missing;
SELECT 'not-a-number'::BIGINT;
SELECT '9223372036854775808'::BIGINT;
SELECT CAST(123456 AS DECIMAL(3,0));
SELECT '9999-12-31'::DATE + INTERVAL '1000000 years';
\set VERBOSITY default
