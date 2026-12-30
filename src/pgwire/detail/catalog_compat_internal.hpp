#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/function/scalar_function.hpp"

namespace hyleon::pgwire::detail {

struct PgTypeAttributes {
  uint32_t oid;
  int16_t length;
  bool by_value;
  char alignment;
  char storage;
};

constexpr std::array<PgTypeAttributes, 45> kPgTypeAttributes = {{
    {16, 1, true, 'c', 'p'},     {17, -1, false, 'i', 'x'},   {19, 64, false, 'c', 'p'},
    {20, 8, true, 'd', 'p'},     {21, 2, true, 's', 'p'},     {23, 4, true, 'i', 'p'},
    {25, -1, false, 'i', 'x'},   {26, 4, true, 'i', 'p'},     {114, -1, false, 'i', 'x'},
    {199, -1, false, 'i', 'x'},  {700, 4, true, 'i', 'p'},    {701, 8, true, 'd', 'p'},
    {1000, -1, false, 'i', 'x'}, {1001, -1, false, 'i', 'x'}, {1003, -1, false, 'i', 'x'},
    {1005, -1, false, 'i', 'x'}, {1007, -1, false, 'i', 'x'}, {1009, -1, false, 'i', 'x'},
    {1014, -1, false, 'i', 'x'}, {1015, -1, false, 'i', 'x'}, {1016, -1, false, 'd', 'x'},
    {1021, -1, false, 'i', 'x'}, {1022, -1, false, 'd', 'x'}, {1028, -1, false, 'i', 'x'},
    {1042, -1, false, 'i', 'x'}, {1043, -1, false, 'i', 'x'}, {1082, 4, true, 'i', 'p'},
    {1083, 8, true, 'd', 'p'},   {1114, 8, true, 'd', 'p'},   {1115, -1, false, 'd', 'x'},
    {1182, -1, false, 'i', 'x'}, {1183, -1, false, 'd', 'x'}, {1184, 8, true, 'd', 'p'},
    {1185, -1, false, 'd', 'x'}, {1186, 16, false, 'd', 'p'}, {1187, -1, false, 'd', 'x'},
    {1231, -1, false, 'i', 'x'}, {1266, 12, false, 'd', 'p'}, {1270, -1, false, 'd', 'x'},
    {1560, -1, false, 'i', 'x'}, {1700, -1, false, 'i', 'm'}, {2950, 16, false, 'c', 'p'},
    {2951, -1, false, 'i', 'x'}, {3802, -1, false, 'i', 'x'}, {3807, -1, false, 'i', 'x'},
}};

template <typename Value>
inline std::string PgTypeAttributeExpression(std::string_view subject, Value value,
                                             const char* fallback) {
  std::string expression = "CASE " + std::string(subject);
  for (const auto& attributes : kPgTypeAttributes) {
    expression += " WHEN " + std::to_string(attributes.oid) + " THEN " + value(attributes);
  }
  expression += " ELSE " + std::string(fallback) + " END";
  return expression;
}

inline std::string PgTypeAttributeCharExpression(std::string_view subject,
                                                 char PgTypeAttributes::*member,
                                                 const char* fallback) {
  return PgTypeAttributeExpression(
      subject,
      [member](const PgTypeAttributes& attributes) {
        return duckdb::SQLString(std::string(1, attributes.*member));
      },
      fallback);
}

struct ScalarMacroEntry {
  const char* name;
  const char* definition;
};

constexpr std::array<ScalarMacroEntry, 24> kScalarMacros = {{
    {"pg_get_function_result",
     "(function_oid) AS (SELECT coalesce(format_pg_type(trim(string_split(prorettype, '(')[1]), "
     "prorettype), '') FROM pg_catalog.pg_proc WHERE pg_catalog.pg_proc.oid = function_oid "
     "LIMIT 1)"},
    {"pg_get_function_arguments",
     "(function_oid) AS (SELECT coalesce(array_to_string(list_transform(proargtypes, lambda "
     "argument_type, argument_index: CASE WHEN coalesce(proargnames[argument_index], '') = '' THEN "
     "argument_type ELSE proargnames[argument_index] || ' ' || argument_type END), ', '), '') "
     "FROM pg_catalog.pg_proc WHERE pg_catalog.pg_proc.oid = function_oid LIMIT 1)"},
    {"pg_get_functiondef",
     "(function_oid) AS (SELECT coalesce(macro_definition, '') FROM duckdb_functions() AS f "
     "WHERE f.function_oid = function_oid LIMIT 1)"},
    {"pg_get_viewdef",
     "(view_oid, pretty := true) AS (SELECT regexp_replace(sql, '^CREATE (OR REPLACE )?VIEW "
     ".*? AS ', '') FROM duckdb_views() AS v WHERE v.view_oid = view_oid LIMIT 1)"},
    {"pg_get_expr", "(pg_node_tree, relation_oid, pretty := false) AS pg_node_tree"},
    {"pg_get_statisticsobjdef_columns", "(oid) AS ''"},
    {"pg_tablespace_location", "(oid) AS ''"},
    {"pg_char_to_encoding", "(encoding_name) AS 6"},
    {"getdatabaseencoding", "() AS 'UTF8'"},
    {"format", "(format_string, first, second) AS printf(format_string, first, second)"},
    {"current_setting",
     "(setting_name) AS (SELECT value FROM duckdb_settings() WHERE name = setting_name LIMIT 1)"},
    {"set_config",
     "(setting_name, new_value, is_local := false) AS CASE WHEN lower(setting_name) = 'jit' "
     "THEN new_value ELSE error('unrecognized configuration parameter \"' || setting_name || "
     "'\"') END"},
    {"pg_size_pretty", "(bytes) AS format_bytes(CAST(bytes AS BIGINT))"},
    {"pg_describe_object", "(classid, objid, objsubid) AS ''"},
    {"pg_relation_is_publishable", "(oid) AS false"},
    {"pg_statistics_obj_is_visible", "(oid) AS true"},
    {"array_length", "(arr, dim) AS " SYSTEM_CATALOG "." DEFAULT_SCHEMA ".array_length(arr, dim)"},
    {"array_upper", "(arr, dim) AS " SYSTEM_CATALOG "." DEFAULT_SCHEMA ".array_length(arr, dim)"},
    {"array_remove", "(arr, element) AS list_filter(arr, lambda x: x <> element)"},
    {"pg_partition_ancestors", "(relation) AS CAST(relation AS BIGINT)"},
    {"pg_encoding_to_char", "(encoding) AS 'UTF8'"},
    {"array_to_string",
     "(arr, sep) AS " SYSTEM_CATALOG "." DEFAULT_SCHEMA ".array_to_string(arr, sep)"},
    {"to_char",
     "(value, fmt) AS CASE WHEN value IS NULL OR fmt IS NULL THEN NULL::VARCHAR "
     "WHEN fmt = 'YYYY-MM-DD' THEN strftime(value, '%Y-%m-%d') "
     "ELSE error('PostgreSQL to_char format is not supported: ' || fmt) END"},
    {"__hyleon_integral_numeric",
     "(input) AS CASE WHEN input IS NULL THEN NULL::DECIMAL(38,0) "
     "WHEN regexp_full_match(CAST(input AS VARCHAR), '[+-]?[0-9]{1,38}') "
     "THEN CAST(input AS DECIMAL(38,0)) "
     "ELSE error('PG numeric difference requires bounded integral text') END"},
}};

struct OidAliasTypeEntry {
  const char* name;
  duckdb::LogicalTypeId type;
};

constexpr std::array<OidAliasTypeEntry, 8> kOidAliasTypes = {{
    {"text", duckdb::LogicalTypeId::VARCHAR},
    {"int2", duckdb::LogicalTypeId::SMALLINT},
    {"oid", duckdb::LogicalTypeId::BIGINT},
    {"regclass", duckdb::LogicalTypeId::BIGINT},
    {"regtype", duckdb::LogicalTypeId::BIGINT},
    {"regproc", duckdb::LogicalTypeId::BIGINT},
    {"regprocedure", duckdb::LogicalTypeId::BIGINT},
    {"regnamespace", duckdb::LogicalTypeId::BIGINT},
}};

struct TableMacroEntry {
  const char* name;
  const char* definition;
};

constexpr std::array<TableMacroEntry, 3> kTableMacros = {{
    {"generate_series",
     "(start, stop) AS TABLE SELECT i AS s FROM main.generate_series(start, stop) AS t(i)"},
    {"pg_partition_tree",
     "(oid) AS TABLE SELECT NULL::BIGINT AS relid, NULL::BIGINT AS parentrelid, "
     "NULL::BOOLEAN AS isleaf, NULL::INTEGER AS level WHERE false"},
    {"unnest", "(arr) AS TABLE SELECT main.unnest(arr)"},
}};

const char* const kPgSequenceSelect =
    "SELECT sequence_oid AS seqrelid, 20::BIGINT AS seqtypid, CAST(start_value AS BIGINT) "
    "AS seqstart, CAST(increment_by AS BIGINT) AS seqincrement, CAST(max_value AS BIGINT) "
    "AS seqmax, CAST(min_value AS BIGINT) AS seqmin, 1::BIGINT AS seqcache, cycle AS seqcycle "
    "FROM duckdb_sequences() WHERE database_name = current_database()";

const char* const kPgSequencesSelect =
    "SELECT schema_name AS schemaname, sequence_name AS sequencename, current_user AS "
    "sequenceowner, 'bigint'::VARCHAR AS data_type, CAST(start_value AS BIGINT) AS "
    "start_value, CAST(min_value AS BIGINT) AS min_value, CAST(max_value AS BIGINT) AS "
    "max_value, CAST(increment_by AS BIGINT) AS increment_by, cycle, 1::BIGINT AS cache_size, "
    "CAST(last_value AS BIGINT) AS last_value FROM duckdb_sequences() WHERE database_name = "
    "current_database()";

const char* const kPgViewsSelect =
    "SELECT schema_name AS schemaname, view_name AS viewname, current_user AS viewowner, "
    "regexp_replace(sql, '^CREATE (OR REPLACE )?VIEW .*? AS ', '') AS definition FROM "
    "duckdb_views() WHERE database_name = current_database() AND (NOT internal OR "
    "database_name = 'system')";

const char* const kPgTablespaceSelect =
    "SELECT 0::BIGINT AS oid, 'pg_default'::VARCHAR AS spcname, 1::BIGINT AS spcowner, "
    "NULL::VARCHAR[] AS spcacl, NULL::VARCHAR[] AS spcoptions";

struct EngineViewEntry {
  const char* name;
  const char* select;
};

constexpr std::array<EngineViewEntry, 3> kEngineViews = {{
    {"pg_am",
     "SELECT 1::BIGINT oid, 'lance' amname, NULL::BIGINT amhandler, 't' amtype "
     "UNION ALL SELECT 2::BIGINT, 'art', NULL::BIGINT, 'i'"},

    {"pg_extension",
     "SELECT row_number() OVER (ORDER BY extension_name)::BIGINT AS oid, extension_name AS "
     "extname, 1::BIGINT AS extowner, 0::BIGINT AS extnamespace, false AS extrelocatable, "
     "extension_version AS extversion, NULL::BIGINT[] AS extconfig, "
     "NULL::VARCHAR[] AS extcondition FROM duckdb_extensions() WHERE loaded"},

    {"pg_tables",
     "SELECT tables.schema_name AS schemaname, tables.table_name AS tablename, current_user "
     "AS tableowner, NULL::VARCHAR AS tablespace, (tables.index_count > 0 OR "
     "__hyleon_table_has_index(tables.database_name, tables.schema_name, tables.table_name)) "
     "AS hasindexes, false AS hasrules, false AS hastriggers, false AS rowsecurity FROM "
     "duckdb_tables() AS tables WHERE tables.database_name = current_database() AND NOT "
     "tables.internal"},
}};

struct EmptyViewEntry {
  const char* name;
  const char* select;
};

constexpr std::array<EmptyViewEntry, 10> kEmptyViews = {{
    {"pg_policy",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS polname, NULL::BIGINT AS polrelid, "
     "NULL::VARCHAR AS polcmd, NULL::BOOLEAN AS polpermissive, NULL::BIGINT[] AS polroles, "
     "NULL::VARCHAR AS polqual, NULL::VARCHAR AS polwithcheck WHERE false"},

    {"pg_statistic_ext",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS stxrelid, NULL::VARCHAR AS stxname, "
     "NULL::BIGINT AS stxnamespace, NULL::BIGINT AS stxowner, "
     "NULL::INTEGER AS stxstattarget, NULL::SMALLINT[] AS stxkeys, "
     "NULL::VARCHAR[] AS stxkind, NULL::VARCHAR AS stxexprs WHERE false"},

    {"pg_inherits",
     "SELECT NULL::BIGINT AS inhrelid, NULL::BIGINT AS inhparent, "
     "NULL::INTEGER AS inhseqno, NULL::BOOLEAN AS inhdetachpending WHERE false"},

    {"pg_publication",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS pubname, NULL::BIGINT AS pubowner, "
     "NULL::BOOLEAN AS puballtables, NULL::BOOLEAN AS pubinsert, "
     "NULL::BOOLEAN AS pubupdate, NULL::BOOLEAN AS pubdelete, "
     "NULL::BOOLEAN AS pubtruncate, NULL::BOOLEAN AS pubviaroot WHERE false"},

    {"pg_publication_rel",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS prpubid, NULL::BIGINT AS prrelid, "
     "NULL::VARCHAR AS prqual, NULL::SMALLINT[] AS prattrs WHERE false"},

    {"pg_publication_namespace",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS pnpubid, "
     "NULL::BIGINT AS pnnspid WHERE false"},

    {"pg_collation",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS collname, "
     "NULL::BIGINT AS collnamespace, NULL::BIGINT AS collowner, "
     "NULL::VARCHAR AS collprovider, NULL::BOOLEAN AS collisdeterministic, "
     "NULL::INTEGER AS collencoding, NULL::VARCHAR AS collcollate, "
     "NULL::VARCHAR AS collctype, NULL::VARCHAR AS colliculocale, "
     "NULL::VARCHAR AS collicurules, NULL::VARCHAR AS collversion WHERE false"},

    {"pg_opclass",
     "SELECT NULL::BIGINT AS oid, NULL::BIGINT AS opcmethod, NULL::VARCHAR AS opcname, "
     "NULL::BIGINT AS opcnamespace, NULL::BIGINT AS opcowner, NULL::BIGINT AS opcfamily, "
     "NULL::BIGINT AS opcintype, NULL::BOOLEAN AS opcdefault, NULL::BIGINT AS opckeytype "
     "WHERE false"},

    {"pg_matviews",
     "SELECT NULL::VARCHAR AS schemaname, NULL::VARCHAR AS matviewname, NULL::VARCHAR AS "
     "matviewowner, NULL::VARCHAR AS tablespace, NULL::BOOLEAN AS hasindexes, "
     "NULL::BOOLEAN AS ispopulated, NULL::VARCHAR AS definition WHERE false"},

    {"pg_rewrite",
     "SELECT NULL::BIGINT AS oid, NULL::VARCHAR AS rulename, NULL::BIGINT AS ev_class, "
     "NULL::VARCHAR AS ev_type, NULL::VARCHAR AS ev_enabled, NULL::BOOLEAN AS is_instead, "
     "NULL::VARCHAR AS ev_qual, NULL::VARCHAR AS ev_action WHERE false"},
}};

void CreateBareNumeric(duckdb::CatalogTransaction transaction, duckdb::SchemaCatalogEntry& schema);
void CreatePgCatalogType(duckdb::CatalogTransaction transaction, duckdb::SchemaCatalogEntry& schema,
                         const std::string& name, duckdb::LogicalType type);
void CreatePgCatalogParsedMacro(duckdb::CatalogTransaction transaction,
                                duckdb::SchemaCatalogEntry& schema, const std::string& name,
                                const std::string& definition);
std::string PgFormatTypeDefinition();
std::string PgQuoteIdentDefinition();
std::string InformationSchemaColumnsSelect();
std::string ArrayTypeIdInList();
std::string PgTypeOidExpression();
std::string PgTypeLengthExpression();
std::string PgTypeModifierExpression();
std::string PgTypeByValueExpression(std::string_view subject, const char* fallback);
std::string PgTypeStorageExpression(std::string_view subject, const char* fallback);
std::string PgTypeAlignmentExpression(std::string_view subject, const char* fallback);
duckdb::ScalarFunction RegclassScalarFunction();
duckdb::ScalarFunction JsonBuildObjectScalarFunction();
std::string PgClassSelect();
std::string PgConstraintSelect();
std::string PgAttrdefSelect();
std::string PgDescriptionSelect();
std::string PgEnumSelect();
std::string ColDescriptionMacro();
std::string ObjDescriptionMacro();
std::string PgAttributeSelect();
std::string PgTypeSelect();

}
