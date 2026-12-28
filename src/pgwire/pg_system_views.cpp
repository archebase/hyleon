#include "pgwire/pg_system_views.hpp"

#include <array>
#include <string>
#include <string_view>

#include "catalog_internal.hpp"

namespace hyleon::pgwire {

namespace {

struct SystemViewDefinition {
  const char* schema;
  const char* name;
  const char* select;
};

constexpr const char* kPgProcSelect =
    "SELECT f.function_oid AS oid, function_name AS proname, s.oid AS pronamespace, "
    "1::BIGINT AS proowner, CASE WHEN macro_definition IS NULL THEN 12 ELSE 14 END AS "
    "prolang, 0 AS procost, 0 AS prorows, varargs AS provariadic, "
    "0 AS prosupport, CASE WHEN function_type = 'aggregate' THEN 'a' ELSE 'f' END AS prokind, "
    "false AS prosecdef, false AS proleakproof, false AS proisstrict, "
    "(function_type = 'table') AS proretset, CASE WHEN stability = 'CONSISTENT' THEN 'i' "
    "WHEN stability = 'CONSISTENT_WITHIN_QUERY' THEN 's' WHEN stability = 'VOLATILE' THEN 'v' "
    "ELSE NULL END AS provolatile, 'u' AS proparallel, length(parameters) AS pronargs, "
    "0 AS pronargdefaults, return_type AS prorettype, parameter_types AS proargtypes, "
    "NULL AS proallargtypes, NULL AS proargmodes, parameters AS proargnames, "
    "NULL AS proargdefaults, NULL AS protrftypes, coalesce(function_name, '') AS prosrc, "
    "NULL AS probin, "
    "macro_definition AS prosqlbody, NULL AS proconfig, NULL AS proacl "
    "FROM (duckdb_functions() AS f LEFT JOIN duckdb_schemas() AS s "
    "USING (database_name, schema_name))";

constexpr const char* kInformationSchemaTablesSelect =
    "SELECT database_name AS table_catalog, schema_name AS table_schema, table_name, "
    "CASE WHEN \"temporary\" THEN 'LOCAL TEMPORARY' ELSE 'BASE TABLE' END AS table_type, "
    "CAST(NULL AS VARCHAR) AS self_referencing_column_name, "
    "CAST(NULL AS VARCHAR) AS reference_generation, "
    "CAST(NULL AS VARCHAR) AS user_defined_type_catalog, "
    "CAST(NULL AS VARCHAR) AS user_defined_type_schema, "
    "CAST(NULL AS VARCHAR) AS user_defined_type_name, 'YES' AS is_insertable_into, "
    "'NO' AS is_typed, CASE WHEN \"temporary\" THEN 'PRESERVE' ELSE NULL END AS "
    "commit_action, \"comment\" AS table_comment FROM duckdb_tables() WHERE database_name = "
    "current_database() AND NOT internal "
    "UNION ALL SELECT database_name, schema_name, view_name, 'VIEW' AS table_type, "
    "NULL AS self_referencing_column_name, NULL AS reference_generation, "
    "NULL AS user_defined_type_catalog, NULL AS user_defined_type_schema, "
    "NULL AS user_defined_type_name, 'NO' AS is_insertable_into, 'NO' AS is_typed, "
    "NULL AS commit_action, \"comment\" AS table_comment FROM duckdb_views() WHERE "
    "database_name = current_database() AND NOT internal";

constexpr std::array<SystemViewDefinition, 8> kCustomViews = {{
    {"pg_catalog", "pg_proc", kPgProcSelect},
    {"information_schema", "tables", kInformationSchemaTablesSelect},
    {"pg_catalog", "pg_available_extensions",
     "SELECT extension_name AS name, extension_version AS default_version, "
     "CASE WHEN loaded THEN extension_version ELSE NULL END AS installed_version, "
     "description AS comment FROM duckdb_extensions()"},
    {"pg_catalog", "pg_user",
     "SELECT rolname AS usename, oid AS usesysid, rolcreatedb AS usecreatedb, "
     "rolsuper AS usesuper, rolreplication AS userepl, rolbypassrls AS usebypassrls, "
     "'********'::VARCHAR AS passwd, CAST(rolvaliduntil AS TIMESTAMPTZ) AS valuntil, "
     "rolconfig AS useconfig FROM pg_catalog.pg_roles"},
    {"pg_catalog", "pg_timezone_names",
     "SELECT name, abbrev, utc_offset, is_dst FROM pg_timezone_names()"},
    {"information_schema", "information_schema_catalog_name",
     "SELECT current_database() AS catalog_name"},
    {"information_schema", "sequences",
     "SELECT current_database() AS sequence_catalog, schema_name AS sequence_schema, "
     "sequence_name, 'bigint'::VARCHAR AS data_type, 64::INTEGER AS numeric_precision, "
     "2::INTEGER AS numeric_precision_radix, 0::INTEGER AS numeric_scale, "
     "CAST(start_value AS VARCHAR) AS start_value, "
     "CAST(min_value AS VARCHAR) AS minimum_value, "
     "CAST(max_value AS VARCHAR) AS maximum_value, "
     "CAST(increment_by AS VARCHAR) AS increment, "
     "CASE WHEN cycle THEN 'YES' ELSE 'NO' END AS cycle_option "
     "FROM duckdb_sequences() WHERE database_name = current_database()"},
    {"information_schema", "enabled_roles", "SELECT current_user AS role_name"},
}};

}

void InstallPgSystemViews(duckdb::CatalogTransaction transaction,
                          duckdb::SchemaCatalogEntry& pg_schema,
                          duckdb::SchemaCatalogEntry& information_schema) {
  for (const auto& view : kCustomViews) {
    duckdb::SchemaCatalogEntry& target =
        std::string_view(view.schema) == "information_schema" ? information_schema : pg_schema;
    CreateInternalView(transaction, target, view.name, view.select);
  }
}

}
