-- duckdb_functions() exposes public Hyleon APIs and hides private __ helpers.
SELECT count(*) AS private_functions
FROM duckdb_functions()
WHERE starts_with(function_name, '__hyleon') OR starts_with(function_name, '__lance');

SELECT count(DISTINCT function_name) AS public_functions
FROM duckdb_functions()
WHERE function_name IN ('ai_eval', 'mcap_messages', 'mcap_topics', 'video_probe',
                        'lance_fts', 'hyleon_functions', 'hyleon_transaction_gc');

SELECT count(*) AS hidden_catalogs
FROM duckdb_databases()
WHERE starts_with(database_name, '__hyleon_internal');
