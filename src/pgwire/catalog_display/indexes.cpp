#include "hyleon/common/detail/internal_names.hpp"
#include "hyleon/pgwire/catalog_display.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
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

bool Probe(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  return result != nullptr && !result->HasError();
}

const char* const kEmptyIndexSelect =
    "SELECT NULL::VARCHAR AS catalog_name, NULL::VARCHAR AS schema_name, "
    "NULL::VARCHAR AS table_name, NULL::BIGINT AS table_id, NULL::BIGINT AS index_id, "
    "NULL::VARCHAR AS index_name, NULL::VARCHAR AS index_type, NULL::VARCHAR AS columns, "
    "NULL::VARCHAR AS params, NULL::BIGINT AS rows_indexed, NULL::BIGINT AS size_bytes, "
    "NULL::VARCHAR AS details, NULL::VARCHAR AS definition WHERE false";

const char* const kIndexListSelect =
    "SELECT CAST(__hyleon_index_text(index, 'catalog_name') AS VARCHAR) AS catalog_name, "
    "CAST(__hyleon_index_text(index, 'schema_name') AS VARCHAR) AS schema_name, "
    "CAST(__hyleon_index_text(index, 'table_name') AS VARCHAR) AS table_name, "
    "CAST(__hyleon_index_bigint(index, 'table_id') AS BIGINT) AS table_id, "
    "CAST(__hyleon_index_bigint(index, 'index_id') AS BIGINT) AS index_id, "
    "CAST(__hyleon_index_text(index, 'index_name') AS VARCHAR) AS index_name, "
    "CAST(__hyleon_index_text(index, 'index_type') AS VARCHAR) AS index_type, "
    "CAST(__hyleon_index_text(index, 'columns') AS VARCHAR) AS columns, "
    "CAST(__hyleon_index_text(index, 'params') AS VARCHAR) AS params, "
    "CAST(__hyleon_index_bigint(index, 'rows_indexed') AS BIGINT) AS rows_indexed, "
    "CAST(__hyleon_index_bigint(index, 'size_bytes') AS BIGINT) AS size_bytes, "
    "CAST(__hyleon_index_text(index, 'details') AS VARCHAR) AS details, "
    "CAST(__hyleon_index_text(index, 'definition') AS VARCHAR) AS definition "
    "FROM range(0, __hyleon_index_count()) AS indexes(index)";

const char* const kHyleonIndexViewSelect =
    "SELECT CAST(__hyleon_index_text(index, 'catalog_name') AS VARCHAR) AS catalog_name, "
    "CAST(__hyleon_index_text(index, 'schema_name') AS VARCHAR) AS schema_name, "
    "CAST(__hyleon_index_text(index, 'table_name') AS VARCHAR) AS table_name, "
    "CAST(__hyleon_index_bigint(index, 'table_id') AS BIGINT) AS table_id, "
    "CAST(__hyleon_index_bigint(index, 'index_id') AS BIGINT) AS index_id, "
    "CAST(__hyleon_index_text(index, 'index_name') AS VARCHAR) AS index_name, "
    "CAST(__hyleon_index_text(index, 'index_type') AS VARCHAR) AS index_type, "
    "CAST(__hyleon_index_text(index, 'columns') AS VARCHAR) AS columns, "
    "CAST(__hyleon_index_text(index, 'params') AS VARCHAR) AS params, "
    "CAST(__hyleon_index_bigint(index, 'rows_indexed') AS BIGINT) AS rows_indexed, "
    "CAST(__hyleon_index_bigint(index, 'size_bytes') AS BIGINT) AS size_bytes, "
    "CAST(__hyleon_index_text(index, 'details') AS VARCHAR) AS details, "
    "CAST(__hyleon_index_text(index, 'definition') AS VARCHAR) AS definition, "
    "CAST(__hyleon_index_bigint(index, 'dataset_version') AS BIGINT) AS dataset_version, "
    "CAST(__hyleon_index_text(index, 'metadata') AS VARCHAR) AS metadata, "
    "__hyleon_index_fragments(index, 'covered_fragments') AS covered_fragments, "
    "__hyleon_index_fragments(index, 'uncovered_fragments') AS uncovered_fragments "
    "FROM range(0, __hyleon_index_count()) AS indexes(index)";

const char* const kHyleonTableViewSelect =
    "SELECT CAST(__hyleon_table_text(index, 'catalog_name') AS VARCHAR) AS catalog_name, "
    "CAST(__hyleon_table_text(index, 'schema_name') AS VARCHAR) AS schema_name, "
    "CAST(__hyleon_table_text(index, 'table_name') AS VARCHAR) AS table_name, "
    "CAST(__hyleon_table_bigint(index, 'table_id') AS BIGINT) AS table_id, "
    "CAST(__hyleon_table_text(index, 'location') AS VARCHAR) AS location, "
    "CAST(__hyleon_table_bigint(index, 'dataset_version') AS BIGINT) AS dataset_version, "
    "__hyleon_table_fragments(index) AS fragments "
    "FROM range(0, __hyleon_table_count()) AS indexes(index)";

std::string IndexSourceSelect(duckdb::Connection& connection) {
  if (Probe(
          connection,
          "SELECT " + ::hyleon::common::detail::HelperFunctionSql("__hyleon_index_count") + "()")) {
    return kIndexListSelect;
  }
  return kEmptyIndexSelect;
}

std::string PgIndexSelect() {
  return "SELECT indexrelid, table_oid AS indrelid, 1::SMALLINT AS indnatts, "
         "1::SMALLINT AS indnkeyatts, false AS indisunique, false AS indnullsnotdistinct, "
         "false AS indisprimary, false AS indisexclusion, true AS indimmediate, "
         "false AS indisclustered, true AS indisvalid, false AS indcheckxmin, "
         "true AS indisready, true AS indislive, false AS indisreplident, "
         "CAST(list_value(CAST((SELECT columns.column_index FROM duckdb_columns() AS columns "
         "WHERE columns.database_name = current_database() "
         "AND columns.schema_name = indexes.schema_name "
         "AND columns.table_name = indexes.table_name "
         "AND columns.column_name = indexes.columns LIMIT 1) AS SMALLINT)) AS SMALLINT[]) AS "
         "indkey, "
         "NULL::BIGINT[] AS indcollation, NULL::BIGINT[] AS indclass, "
         "CAST(NULL AS SMALLINT[]) AS indoption, NULL::VARCHAR AS indexprs, NULL::VARCHAR AS "
         "indpred, "
         "index_type, columns, rows_indexed, size_bytes, details "
         "FROM pg_catalog." +
         std::string(kIndexRegistryView) +
         " AS indexes WHERE indexes.catalog_name = current_database()";
}

std::string PgIndexesSelect() {
  return "SELECT schema_name AS schemaname, table_name AS tablename, index_name AS indexname, "
         "NULL::VARCHAR AS tablespace, definition AS indexdef FROM pg_catalog." +
         std::string(kIndexRegistryView) +
         " AS indexes WHERE indexes.catalog_name = current_database()";
}

duckdb::ScalarFunction MakeTableHasIndexFunction() {
  return duckdb::ScalarFunction(
      duckdb::Identifier("__hyleon_table_has_index"),
      {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
      duckdb::LogicalType::BOOLEAN,
      [](duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        auto& context = state.GetContext();
        const auto source = GetCatalogDisplaySource();
        ForEachRow(args, [&](duckdb::idx_t row) {
          const auto catalog = args.GetValue(0, row);
          const auto schema = args.GetValue(1, row);
          const auto table = args.GetValue(2, row);
          bool found = false;
          if (source && !catalog.IsNull() && !schema.IsNull() && !table.IsNull()) {
            const auto value =
                TableOidValue(context, catalog.GetValue<std::string>(),
                              schema.GetValue<std::string>(), table.GetValue<std::string>());
            if (value.has_value()) {
              const int64_t oid = value->GetValue<int64_t>();
              const auto& ids = QueryState(context).IndexedTableIds(context, *source);
              found = std::binary_search(ids.begin(), ids.end(), oid);
            }
          }
          result.SetValue(row, duckdb::Value::BOOLEAN(found));
        });
      });
}

duckdb::ScalarFunction MakeRelationHasIndexFunction() {
  return duckdb::ScalarFunction(
      duckdb::Identifier("__hyleon_relation_has_index"), {duckdb::LogicalType::BIGINT},
      duckdb::LogicalType::BOOLEAN,
      [](duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        auto& context = state.GetContext();
        const auto source = GetCatalogDisplaySource();
        ForEachRow(args, [&](duckdb::idx_t row) {
          const auto relation_oid = args.GetValue(0, row);
          bool found = false;
          if (source && !relation_oid.IsNull()) {
            const auto& ids = QueryState(context).IndexedTableIds(context, *source);
            found = std::binary_search(ids.begin(), ids.end(), relation_oid.GetValue<int64_t>());
          }
          result.SetValue(row, duckdb::Value::BOOLEAN(found));
        });
      });
}

}

bool InstallCatalogDisplayIndexViews(duckdb::Connection& connection, std::string& error) {
  return InstallPgCatalogEntries(
      connection, [] { return std::string_view("pg_catalog index display"); },
      "the index display entries could not be created", error,
      [&](duckdb::CatalogTransaction transaction, duckdb::Catalog&,
          duckdb::SchemaCatalogEntry& schema) {
        CreateInternalView(transaction, schema, "pg_index", PgIndexSelect());
        CreateInternalView(transaction, schema, "pg_indexes", PgIndexesSelect());
        CreateInternalView(transaction, schema, "hyleon_index", kHyleonIndexViewSelect);
        CreateInternalView(transaction, schema, "hyleon_table", kHyleonTableViewSelect);
        return true;
      });
}

}
