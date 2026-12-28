-- Internal statement carriers and direct-read helpers must not be visible in the function catalog.
SELECT function_name
FROM duckdb_functions()
WHERE function_name IN (
  '__hyleon_database_list',
  '__hyleon_restore_functions',
  '__hyleon_create_database',
  '__hyleon_drop_database',
  '__hyleon_restore_database',
  '__hyleon_purge_database',
  '__hyleon_register_table',
  '__hyleon_restore_table',
  '__hyleon_purge_table',
  '__hyleon_restore_schema',
  '__hyleon_purge_schema',
  '__hyleon_set_table_schema',
  '__hyleon_set_table_location',
  '__hyleon_swap_tables',
  '__hyleon_add_partition_metadata',
  '__hyleon_enable_mem_wal',
  '__hyleon_set_statistics_retention',
  '__hyleon_analyze_table',
  '__hyleon_index_list',
  '__hyleon_create_function',
  '__hyleon_drop_function',
  '__hyleon_drop_index',
  '__lance_compact_files',
  '__lance_cleanup_old_versions',
  '__lance_create_index_plan',
  '__lance_apply_index_change',
  '__lance_table_scan',
  '__lance_namespace_scan',
  '__lance_exec'
)
ORDER BY function_name;

-- No internal __hyleon table function remains in the catalog.
SELECT function_name
FROM duckdb_functions()
WHERE function_name LIKE '__hyleon_%'
  AND function_type = 'table'
ORDER BY function_name;

-- A removed table function cannot be invoked by SQL name.
\set VERBOSITY sqlstate
SELECT * FROM __hyleon_index_list();
\set VERBOSITY default
