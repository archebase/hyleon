#include "hyleon/pgwire/catalog_display.hpp"

#include <cctype>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include "../detail/catalog_display_internal.hpp"
#include "hyleon/pgwire/catalog_internal.hpp"

namespace hyleon::pgwire {

using namespace detail;

namespace detail {

std::string PgDatabaseSelect() {
  const std::string registry = "pg_catalog." + std::string(kRelationRegistryView);
  return "SELECT object_id::BIGINT AS oid, object_name AS datname, owner_id AS datdba, "
         "6 AS encoding, 'c' AS datlocprovider, false AS datistemplate, true AS datallowconn, "
         "-1::BIGINT AS datconnlimit, 0::BIGINT AS datfrozenxid, 0::BIGINT AS datminmxid, "
         "0::OID AS dattablespace, 'C' AS datcollate, 'C' AS datctype, "
         "NULL::VARCHAR AS daticulocale, NULL::VARCHAR AS daticurules, "
         "NULL::VARCHAR AS datcollversion, acl AS datacl, location, storage, "
         "ownership, endpoint, state FROM " +
         registry +
         " AS relations WHERE object_type = 'database' AND relations.state = 'live' "
         "UNION ALL SELECT engine.database_oid AS oid, engine.database_name AS datname, "
         "1::OID AS datdba, 6 AS encoding, 'c' AS datlocprovider, false AS datistemplate, "
         "true AS datallowconn, -1::BIGINT AS datconnlimit, 0::BIGINT AS datfrozenxid, "
         "0::BIGINT AS datminmxid, 0::OID AS dattablespace, 'C' AS datcollate, "
         "'C' AS datctype, NULL::VARCHAR AS daticulocale, NULL::VARCHAR AS daticurules, "
         "NULL::VARCHAR AS datcollversion, NULL::VARCHAR[] AS datacl, "
         "NULL::VARCHAR AS location, NULL::VARCHAR AS storage, NULL::VARCHAR AS ownership, "
         "NULL::VARCHAR AS endpoint, CAST('live' AS VARCHAR) AS state "
         "FROM duckdb_databases() AS engine WHERE engine.database_name <> 'temp' AND NOT EXISTS "
         "(SELECT 1 FROM " +
         registry +
         " AS registered WHERE registered.object_type = 'database' AND "
         "registered.object_name = engine.database_name)";
}

void ResolveDatabaseArgument(duckdb::ResolveScalarFunctionTypesInput& input) {
  input.GetBoundFunction().GetArguments()[0] = duckdb::LogicalType::VARCHAR;
}

duckdb::ScalarFunction MakeDatabaseSizeFunction() {
  return MakeArgumentScalarFunction(
      "__hyleon_database_size_bytes", {duckdb::LogicalType::ANY}, duckdb::LogicalType::BIGINT,
      ResolveDatabaseArgument,
      [](duckdb::ClientContext& context, CatalogDisplaySource& source,
         const duckdb::Value& argument, [[maybe_unused]] const std::string& default_database) {
        return NullWhenNegative(
            QueryState(context).DatabaseBytes(context, source, argument.GetValue<std::string>()));
      });
}

void CreateDisplayFunctions(duckdb::CatalogTransaction transaction,
                            duckdb::SchemaCatalogEntry& schema) {
  CreateDisplayScalar(
      transaction, schema, "__hyleon_relation_size_bytes",
      MakeRelationMetricFunction("__hyleon_relation_size_bytes", RelationMetric::LiveBytes));
  CreateDisplayScalar(
      transaction, schema, "__hyleon_relation_total_bytes",
      MakeRelationMetricFunction("__hyleon_relation_total_bytes", RelationMetric::TotalBytes));
  CreateDisplayScalar(transaction, schema, "__hyleon_relation_reclaimable_bytes",
                      MakeRelationMetricFunction("__hyleon_relation_reclaimable_bytes",
                                                 RelationMetric::ReclaimableBytes));
  CreateDisplayScalar(
      transaction, schema, "__hyleon_relation_index_bytes",
      MakeRelationMetricFunction("__hyleon_relation_index_bytes", RelationMetric::IndexBytes));
  CreateDisplayScalar(transaction, schema, "__hyleon_relation_rows",
                      MakeRelationRowsFunction("__hyleon_relation_rows", false));
  CreateDisplayScalar(transaction, schema, "__hyleon_relation_fragments",
                      MakeRelationRowsFunction("__hyleon_relation_fragments", true));
  CreateDisplayScalar(transaction, schema, "__hyleon_relation_version",
                      MakeRelationVersionFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_relation_fragments_json",
                      MakeRelationFragmentsJsonFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_database_size_bytes",
                      MakeDatabaseSizeFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_create_table", MakeCreateTableFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_dropped_columns_count",
                      MakeLoadedRowCountFunction("__hyleon_dropped_columns_count",
                                                 &CatalogDisplayQueryState::DroppedColumns));
  CreateDisplayScalar(transaction, schema, "__hyleon_dropped_column_text",
                      MakeDroppedColumnTextFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_dropped_column_bigint",
                      MakeDroppedColumnBigintFunction());
  CreateDisplayScalar(
      transaction, schema, "__hyleon_registry_count",
      MakeLoadedRowCountFunction("__hyleon_registry_count", &CatalogDisplayQueryState::Relations));
  CreateDisplayScalar(transaction, schema, "__hyleon_registry_text", MakeRegistryTextFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_registry_bigint",
                      MakeRegistryBigintFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_table_oid", MakeTableOidFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_table_has_index", MakeTableHasIndexFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_relation_has_index",
                      MakeRelationHasIndexFunction());
  CreateDisplayScalar(
      transaction, schema, "__hyleon_registry_acl",
      MakeAclAccessorFunction("__hyleon_registry_acl", &CatalogDisplayQueryState::Relations));
  CreateDisplayScalar(
      transaction, schema, "__hyleon_roles_count",
      MakeLoadedRowCountFunction("__hyleon_roles_count", &CatalogDisplayQueryState::Roles));
  CreateDisplayScalar(transaction, schema, "__hyleon_role_text", MakeRoleTextFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_role_bigint", MakeRoleBigintFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_role_members_count",
                      MakeLoadedRowCountFunction("__hyleon_role_members_count",
                                                 &CatalogDisplayQueryState::RoleMembers));
  CreateDisplayScalar(transaction, schema, "__hyleon_role_member_bigint",
                      MakeRoleMemberBigintFunction());
  CreateDisplayScalar(
      transaction, schema, "__hyleon_has_table_privilege",
      MakePrivilegeFunction("__hyleon_has_table_privilege", PrivilegeObjectKind::Table));
  CreateDisplayScalar(
      transaction, schema, "__hyleon_has_schema_privilege",
      MakePrivilegeFunction("__hyleon_has_schema_privilege", PrivilegeObjectKind::Schema));
  CreateDisplayScalar(
      transaction, schema, "__hyleon_has_database_privilege",
      MakePrivilegeFunction("__hyleon_has_database_privilege", PrivilegeObjectKind::Database));
  CreateDisplayTableFunction(transaction, schema, "__hyleon_roles", MakeRoleListTableFunction());
  CreateDisplayTableFunction(transaction, schema, "__hyleon_role_members",
                             MakeRoleMemberListTableFunction());
  CreateDisplayScalar(
      transaction, schema, "__hyleon_stats_count",
      MakeLoadedRowCountFunction("__hyleon_stats_count", &CatalogDisplayQueryState::Statistics));
  CreateDisplayScalar(transaction, schema, "__hyleon_stats_text", MakeStatisticsTextFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_stats_double", MakeStatisticsDoubleFunction());
}

void CreateDisplayMacros(duckdb::CatalogTransaction transaction,
                         duckdb::SchemaCatalogEntry& schema) {
  CreatePgCatalogMacro(transaction, schema, "pg_relation_size",
                       "(relation) AS __hyleon_relation_size_bytes(relation, current_database())");
  CreatePgCatalogMacro(transaction, schema, "pg_table_size",
                       "(relation) AS __hyleon_relation_size_bytes(relation, current_database())");
  CreatePgCatalogMacro(transaction, schema, "pg_total_relation_size",
                       "(relation) AS __hyleon_relation_total_bytes(relation, current_database())");
  CreatePgCatalogMacro(
      transaction, schema, "pg_reclaimable_bytes",
      "(relation) AS __hyleon_relation_reclaimable_bytes(relation, current_database())");
  CreatePgCatalogMacro(transaction, schema, "pg_indexes_size",
                       "(relation) AS __hyleon_relation_index_bytes(relation, current_database())");
  CreatePgCatalogMacro(transaction, schema, "pg_database_size",
                       "(database) AS __hyleon_database_size_bytes(database)");
  CreatePgCatalogMacro(
      transaction, schema, "pg_get_indexdef",
      "(index_oid, column_no := 0, pretty := true) AS (SELECT coalesce((SELECT definition FROM "
      "pg_catalog.__hyleon_index_registry WHERE indexrelid = index_oid LIMIT 1), ''))");
  CreatePgCatalogMacro(transaction, schema, "pg_table_is_visible",
                       "(table_oid) AS (EXISTS (SELECT 1 FROM pg_catalog.pg_class AS visible_class "
                       "JOIN pg_catalog.pg_namespace AS visible_namespace "
                       "ON visible_namespace.oid = visible_class.relnamespace "
                       "WHERE visible_class.oid = table_oid "
                       "AND list_contains(current_schemas(false), visible_namespace.nspname) "
                       "AND NOT EXISTS (SELECT 1 FROM pg_catalog.pg_class AS earlier_class "
                       "JOIN pg_catalog.pg_namespace AS earlier_namespace "
                       "ON earlier_namespace.oid = earlier_class.relnamespace "
                       "WHERE earlier_class.relname = visible_class.relname "
                       "AND list_contains(current_schemas(false), earlier_namespace.nspname) "
                       "AND list_position(current_schemas(false), earlier_namespace.nspname) "
                       "< list_position(current_schemas(false), visible_namespace.nspname))))");
  CreatePgCatalogMacro(transaction, schema, "has_table_privilege",
                       "(arg1, arg2, arg3 := NULL) AS CASE WHEN arg3 IS NULL THEN "
                       "pg_catalog.__hyleon_has_table_privilege(current_user(), arg1, arg2) ELSE "
                       "pg_catalog.__hyleon_has_table_privilege(arg1, arg2, arg3) END");
  CreatePgCatalogMacro(transaction, schema, "has_schema_privilege",
                       "(arg1, arg2, arg3 := NULL) AS CASE WHEN arg3 IS NULL THEN "
                       "pg_catalog.__hyleon_has_schema_privilege(current_user(), arg1, arg2) ELSE "
                       "pg_catalog.__hyleon_has_schema_privilege(arg1, arg2, arg3) END");
  CreatePgCatalogMacro(
      transaction, schema, "has_database_privilege",
      "(arg1, arg2, arg3 := NULL) AS CASE WHEN arg3 IS NULL THEN "
      "pg_catalog.__hyleon_has_database_privilege(current_user(), arg1, arg2) ELSE "
      "pg_catalog.__hyleon_has_database_privilege(arg1, arg2, arg3) END");
}

}

void SetCatalogDisplaySource(std::shared_ptr<CatalogDisplaySource> source) {
  const std::lock_guard<std::mutex> guard(SourceMutex());
  SourceSlot() = std::move(source);
}

std::shared_ptr<CatalogDisplaySource> GetCatalogDisplaySource() {
  const std::lock_guard<std::mutex> guard(SourceMutex());
  return SourceSlot();
}

bool InstallCatalogDisplay(duckdb::Connection& connection, std::string& error) {
  return InstallPgCatalogEntries(
      connection, [] { return std::string_view("pg_catalog display"); },
      "the display entries could not be created", error,
      [&](duckdb::CatalogTransaction transaction, duckdb::Catalog&,
          duckdb::SchemaCatalogEntry& schema) {
        CreateDisplayFunctions(transaction, schema);
        CreateDisplayMacros(transaction, schema);

        const std::string index_select = IndexSourceSelect(connection);
        CreateInternalView(transaction, schema, kRelationRegistryView, RelationRegistrySelect());
        CreateInternalView(transaction, schema, kIndexRegistryView,
                           IndexRegistrySelect(index_select));
        CreateInternalView(transaction, schema, "__hyleon_dropped_columns", DroppedColumnsSelect());

        CreateInternalView(transaction, schema, "pg_relations", PgRelationsSelect());
        CreateInternalView(transaction, schema, "pg_database", PgDatabaseSelect());
        CreateInternalView(transaction, schema, "pg_namespace", PgNamespaceSelect());
        return true;
      });
}

}
