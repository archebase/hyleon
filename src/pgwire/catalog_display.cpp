#include "pgwire/catalog_display.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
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
#include "duckdb/main/database.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include "catalog_internal.hpp"
#include "pgwire/fragment_cache_metrics.hpp"

namespace hyleon::pgwire {

namespace {

constexpr const char* kRelationRegistryView = "__hyleon_relation_registry";
constexpr const char* kIndexRegistryView = "__hyleon_index_registry";

enum class RelationMetric : unsigned char { LiveBytes, TotalBytes, ReclaimableBytes, IndexBytes };

std::mutex& SourceMutex() {
  static std::mutex mutex;
  return mutex;
}

std::shared_ptr<CatalogDisplaySource>& SourceSlot() {
  static std::shared_ptr<CatalogDisplaySource> source;
  return source;
}

template <class VALUE>
class LoadedOnceCache {
public:
  template <class COMPUTE>
  const VALUE& LoadedOnce(COMPUTE compute) {
    const std::lock_guard<std::mutex> guard(lock_);
    if (!loaded_) {
      value_ = compute();
      loaded_ = true;
    }
    return value_;
  }

  void Clear() {
    const std::lock_guard<std::mutex> guard(lock_);
    value_.clear();
    loaded_ = false;
  }

private:
  std::mutex lock_;
  VALUE value_;
  bool loaded_ = false;
};

template <class KEY, class VALUE>
class QueryCache {
public:
  template <class COMPUTE>
  VALUE Get(const KEY& key, COMPUTE compute) {
    const std::lock_guard<std::mutex> guard(lock_);
    const auto found = entries_.find(key);
    if (found != entries_.end()) {
      return found->second;
    }
    return entries_.emplace(key, compute()).first->second;
  }

  void Clear() {
    const std::lock_guard<std::mutex> guard(lock_);
    entries_.clear();
  }

private:
  std::mutex lock_;
  std::unordered_map<KEY, VALUE> entries_;
};

template <class VALUE>
class RelationCache {
public:
  template <class COMPUTE>
  VALUE ByOid(int64_t relation_oid, COMPUTE compute) {
    return by_oid_.Get(relation_oid, compute);
  }

  template <class COMPUTE>
  VALUE ByName(const std::string& relation_name, const std::string& default_database,
               COMPUTE compute) {
    return by_name_.Get(RelationKey(relation_name, default_database), compute);
  }

  void Clear() {
    by_oid_.Clear();
    by_name_.Clear();
  }

private:
  static std::string RelationKey(const std::string& relation_name,
                                 const std::string& default_database) {
    return default_database + "." + relation_name;
  }

  QueryCache<int64_t, VALUE> by_oid_;
  QueryCache<std::string, VALUE> by_name_;
};

class CatalogDisplayQueryState final : public duckdb::ClientContextState {
public:
  void QueryBegin([[maybe_unused]] duckdb::ClientContext& context) override {
    measurements.Clear();
    total_bytes.Clear();
    database_bytes.Clear();
    fragments_json.Clear();
    statistics.Clear();
    relations.Clear();
    dropped_columns.Clear();
    table_oids.Clear();
    indexed_table_ids.Clear();
  }

  DatasetMeasurement Measure(duckdb::ClientContext& context, CatalogDisplaySource& source,
                             int64_t relation_oid) {
    return measurements.ByOid(relation_oid,
                              [&] { return source.MeasureRelation(context, relation_oid); });
  }

  DatasetMeasurement Measure(duckdb::ClientContext& context, CatalogDisplaySource& source,
                             const std::string& relation_name,
                             const std::string& default_database) {
    return measurements.ByName(relation_name, default_database, [&] {
      return source.MeasureRelation(context, relation_name, default_database);
    });
  }

  int64_t TotalBytes(duckdb::ClientContext& context, CatalogDisplaySource& source,
                     int64_t relation_oid) {
    return total_bytes.ByOid(relation_oid,
                             [&] { return source.MeasureTotalBytes(context, relation_oid); });
  }

  int64_t TotalBytes(duckdb::ClientContext& context, CatalogDisplaySource& source,
                     const std::string& relation_name, const std::string& default_database) {
    return total_bytes.ByName(relation_name, default_database, [&] {
      return source.MeasureTotalBytes(context, relation_name, default_database);
    });
  }

  int64_t DatabaseBytes(duckdb::ClientContext& context, CatalogDisplaySource& source,
                        const std::string& database_name) {
    return database_bytes.Get(database_name,
                              [&] { return source.MeasureDatabaseBytes(context, database_name); });
  }

  std::string FragmentsJson(duckdb::ClientContext& context, CatalogDisplaySource& source,
                            int64_t relation_oid) {
    return fragments_json.ByOid(relation_oid,
                                [&] { return source.FragmentsJson(context, relation_oid); });
  }

  std::string FragmentsJson(duckdb::ClientContext& context, CatalogDisplaySource& source,
                            const std::string& relation_name, const std::string& default_database) {
    return fragments_json.ByName(relation_name, default_database, [&] {
      return source.FragmentsJson(context, relation_name, default_database);
    });
  }

  const std::vector<RelationDisplay>& Relations(duckdb::ClientContext& context,
                                                CatalogDisplaySource& source) {
    return relations.LoadedOnce([&] { return source.ListRelations(context); });
  }

  const std::vector<TableOidDisplay>& TableOids(duckdb::ClientContext& context,
                                                CatalogDisplaySource& source) {
    return table_oids.LoadedOnce([&] { return source.ListTableOids(context); });
  }

  const std::vector<int64_t>& IndexedTableIds(duckdb::ClientContext& context,
                                              CatalogDisplaySource& source) {
    return indexed_table_ids.LoadedOnce([&] { return source.ListIndexedTableIds(context); });
  }

  const std::vector<TableColumnDisplay>& DroppedColumns(duckdb::ClientContext& context,
                                                        CatalogDisplaySource& source) {
    return dropped_columns.LoadedOnce([&] { return source.ListDroppedTableColumns(context); });
  }

  const std::vector<ColumnStatisticDisplay>& Statistics(duckdb::ClientContext& context,
                                                        CatalogDisplaySource& source) {
    return statistics.LoadedOnce([&] { return source.ListColumnStatistics(context); });
  }

private:
  RelationCache<DatasetMeasurement> measurements;
  RelationCache<int64_t> total_bytes;
  QueryCache<std::string, int64_t> database_bytes;
  RelationCache<std::string> fragments_json;
  LoadedOnceCache<std::vector<ColumnStatisticDisplay>> statistics;
  LoadedOnceCache<std::vector<RelationDisplay>> relations;
  LoadedOnceCache<std::vector<TableColumnDisplay>> dropped_columns;
  LoadedOnceCache<std::vector<TableOidDisplay>> table_oids;
  LoadedOnceCache<std::vector<int64_t>> indexed_table_ids;
};

CatalogDisplayQueryState& QueryState(duckdb::ClientContext& context) {
  return *context.registered_state->GetOrCreate<CatalogDisplayQueryState>(
      "hyleon_catalog_display_state");
}

template <class ENTRY>
using DisplayListAccess = const std::vector<ENTRY>& (
    CatalogDisplayQueryState::*)(duckdb::ClientContext&, CatalogDisplaySource&);

template <class ENTRY>
int64_t LoadedRowCount(duckdb::ClientContext& context, DisplayListAccess<ENTRY> access) {
  const auto source = GetCatalogDisplaySource();
  if (!source) {
    return 0;
  }
  return static_cast<int64_t>((QueryState(context).*access)(context, *source).size());
}

template <class ENTRY>
const ENTRY* FindLoadedRow(duckdb::ClientContext& context, int64_t index,
                           DisplayListAccess<ENTRY> access) {
  const auto source = GetCatalogDisplaySource();
  if (!source) {
    return nullptr;
  }
  const auto& entries = (QueryState(context).*access)(context, *source);
  if (index < 0 || static_cast<size_t>(index) >= entries.size()) {
    return nullptr;
  }
  return &entries[static_cast<size_t>(index)];
}

template <class ENTRY>
duckdb::ScalarFunction MakeLoadedRowCountFunction(const char* name,
                                                  DisplayListAccess<ENTRY> access) {
  return {
      duckdb::Identifier(name),
      {},
      duckdb::LogicalType::BIGINT,
      [access](duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        (void)args;
        result.SetValue(0, duckdb::Value::BIGINT(LoadedRowCount(state.GetContext(), access)));
      }};
}

void CreateDisplayScalar(duckdb::CatalogTransaction transaction, duckdb::SchemaCatalogEntry& schema,
                         const std::string& name, duckdb::ScalarFunction function) {
  duckdb::CreateScalarFunctionInfo info(std::move(function));
  PrepareInternalEntry(info, schema, name);
  schema.CreateFunction(transaction, info);
}

void CreateDisplayTableFunction(duckdb::CatalogTransaction transaction,
                                duckdb::SchemaCatalogEntry& schema, const std::string& name,
                                duckdb::TableFunction function) {
  duckdb::CreateTableFunctionInfo info(std::move(function));
  PrepareInternalEntry(info, schema, name);
  schema.CreateTableFunction(transaction, info);
}

bool Probe(duckdb::Connection& connection, const char* sql) {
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
    "SELECT CAST(catalog_name AS VARCHAR) AS catalog_name, "
    "CAST(schema_name AS VARCHAR) AS schema_name, CAST(table_name AS VARCHAR) AS table_name, "
    "CAST(table_id AS BIGINT) AS table_id, CAST(index_id AS BIGINT) AS index_id, "
    "CAST(index_name AS VARCHAR) AS index_name, CAST(index_type AS VARCHAR) AS index_type, "
    "CAST(columns AS VARCHAR) AS columns, CAST(params AS VARCHAR) AS params, "
    "CAST(rows_indexed AS BIGINT) AS rows_indexed, CAST(size_bytes AS BIGINT) AS size_bytes, "
    "CAST(details AS VARCHAR) AS details, CAST(definition AS VARCHAR) AS definition "
    "FROM __hyleon_index_list()";

const char* const kHyleonIndexViewSelect =
    "SELECT CAST(catalog_name AS VARCHAR) AS catalog_name, "
    "CAST(schema_name AS VARCHAR) AS schema_name, CAST(table_name AS VARCHAR) AS table_name, "
    "CAST(table_id AS BIGINT) AS table_id, CAST(index_id AS BIGINT) AS index_id, "
    "CAST(index_name AS VARCHAR) AS index_name, CAST(index_type AS VARCHAR) AS index_type, "
    "CAST(columns AS VARCHAR) AS columns, CAST(params AS VARCHAR) AS params, "
    "CAST(rows_indexed AS BIGINT) AS rows_indexed, CAST(size_bytes AS BIGINT) AS size_bytes, "
    "CAST(details AS VARCHAR) AS details, CAST(definition AS VARCHAR) AS definition, "
    "CAST(dataset_version AS BIGINT) AS dataset_version, "
    "CAST(metadata AS VARCHAR) AS metadata, "
    "covered_fragments, uncovered_fragments "
    "FROM __hyleon_index_list()";

const char* const kHyleonTableViewSelect =
    "SELECT CAST(catalog_name AS VARCHAR) AS catalog_name, "
    "CAST(schema_name AS VARCHAR) AS schema_name, CAST(table_name AS VARCHAR) AS table_name, "
    "CAST(table_id AS BIGINT) AS table_id, CAST(location AS VARCHAR) AS location, "
    "CAST(dataset_version AS BIGINT) AS dataset_version, "
    "fragments "
    "FROM __hyleon_index_list('tables')";

std::string IndexSourceSelect(duckdb::Connection& connection) {
  if (Probe(connection, "SELECT count(*) FROM __hyleon_index_list()")) {
    return kIndexListSelect;
  }
  return kEmptyIndexSelect;
}

std::string RelationRegistrySelect() {
  return "SELECT __hyleon_registry_text(index, 'object_type') AS object_type, "
         "__hyleon_registry_text(index, 'catalog') AS catalog_name, "
         "__hyleon_registry_text(index, 'schema') AS schema_name, "
         "__hyleon_registry_text(index, 'table') AS object_name, "
         "__hyleon_registry_bigint(index, 'object_id') AS object_id, "
         "__hyleon_registry_text(index, 'state') AS state, "
         "__hyleon_registry_text(index, 'location') AS location, "
         "__hyleon_registry_text(index, 'dataset_version') AS dataset_version, "
         "__hyleon_registry_text(index, 'purge_started_at') AS purge_started_at, "
         "__hyleon_registry_text(index, 'storage') AS storage, "
         "__hyleon_registry_text(index, 'ownership') AS ownership, "
         "__hyleon_registry_text(index, 'endpoint') AS endpoint "
         "FROM range(0, __hyleon_registry_count()) AS relations(index)";
}

std::string IndexRegistrySelect(const std::string& index_select) {
  const std::string table_oid = RegistryOidExpression("table_id");
  return "SELECT catalog_name, schema_name, table_name, table_id, index_id, index_name, "
         "index_type, columns, params, rows_indexed, size_bytes, details, definition, " +
         std::to_string(kHyleonIndexOidBase) + " + index_id AS indexrelid, " + table_oid +
         " AS table_oid FROM (" + index_select + ") AS indexes";
}

std::string DroppedColumnsSelect() {
  return "SELECT __hyleon_dropped_column_text(index, 'catalog') AS catalog_name, "
         "__hyleon_dropped_column_text(index, 'schema') AS schema_name, "
         "__hyleon_dropped_column_text(index, 'table') AS table_name, "
         "__hyleon_dropped_column_bigint(index, 'table_id') AS table_id, "
         "__hyleon_dropped_column_text(index, 'column') AS column_name, "
         "__hyleon_dropped_column_bigint(index, 'column_index') AS column_index, "
         "__hyleon_dropped_column_bigint(index, 'data_type_id') AS data_type_id, "
         "__hyleon_dropped_column_text(index, 'data_type') AS data_type, "
         "__hyleon_dropped_column_bigint(index, 'numeric_precision') AS numeric_precision, "
         "__hyleon_dropped_column_bigint(index, 'numeric_scale') AS numeric_scale, "
         "__hyleon_dropped_column_bigint(index, 'not_null') <> 0 AS not_null, "
         "__hyleon_dropped_column_bigint(index, 'has_default') <> 0 AS has_default "
         "FROM range(0, __hyleon_dropped_columns_count()) AS dropped(index)";
}

std::string PgRelationsSelect() {
  return "SELECT object_type, catalog_name, schema_name, object_name, object_id, state, location, "
         "dataset_version FROM pg_catalog." +
         std::string(kRelationRegistryView) + " AS relations";
}

std::string PgDatabaseSelect() {
  const std::string registry = "pg_catalog." + std::string(kRelationRegistryView);
  return "SELECT object_id::BIGINT AS oid, object_name AS datname, 1::OID AS datdba, "
         "6 AS encoding, 'c' AS datlocprovider, false AS datistemplate, true AS datallowconn, "
         "-1::BIGINT AS datconnlimit, 0::BIGINT AS datfrozenxid, 0::BIGINT AS datminmxid, "
         "0::OID AS dattablespace, 'C' AS datcollate, 'C' AS datctype, "
         "NULL::VARCHAR AS daticulocale, NULL::VARCHAR AS daticurules, "
         "NULL::VARCHAR AS datcollversion, NULL::VARCHAR[] AS datacl, location, storage, "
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
         "FROM duckdb_databases() AS engine WHERE engine.database_name <> 'temp' AND NOT "
         "engine.internal AND NOT EXISTS "
         "(SELECT 1 FROM " +
         registry +
         " AS registered WHERE registered.object_type = 'database' AND "
         "registered.object_name = engine.database_name)";
}

std::string PgNamespaceSelect() {
  const std::string engine_schemas =
      "(SELECT database_name, schema_name, oid AS schema_oid FROM duckdb_schemas() "
      "WHERE database_name = current_database())";
  const std::string registry_schemas =
      "(SELECT catalog_name, object_name, location, state, object_id FROM pg_catalog." +
      std::string(kRelationRegistryView) +
      " WHERE object_type = 'schema' AND catalog_name = current_database())";
  return "SELECT schemas.schema_oid AS oid, schemas.schema_name AS nspname, 1::OID AS nspowner, "
         "NULL::VARCHAR[] AS nspacl, relations.location AS location, "
         "COALESCE(relations.state, 'live') AS state, "
         "schemas.database_name AS catalog_name FROM " +
         engine_schemas + " AS schemas LEFT JOIN " + registry_schemas +
         " AS relations ON relations.catalog_name = schemas.database_name AND "
         "relations.object_name = schemas.schema_name "
         "UNION ALL SELECT " +
         RegistryOidExpression("relations.object_id") +
         " AS oid, relations.object_name AS nspname, 1::OID AS nspowner, "
         "NULL::VARCHAR[] AS nspacl, relations.location AS location, relations.state AS state, "
         "relations.catalog_name AS catalog_name FROM " +
         registry_schemas +
         " AS relations WHERE relations.state = 'live' AND NOT EXISTS (SELECT 1 FROM " +
         engine_schemas +
         " AS engine WHERE engine.database_name = relations.catalog_name AND "
         "engine.schema_name = relations.object_name)";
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
         "NULL::VARCHAR AS indoption, NULL::VARCHAR AS indexprs, NULL::VARCHAR AS indpred, "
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

void ResolveRelationArgument(duckdb::ResolveScalarFunctionTypesInput& input) {
  const auto& source_type = input.GetArgumentType(0);
  input.GetBoundFunction().GetArguments()[0] = source_type.id() == duckdb::LogicalTypeId::VARCHAR
                                                   ? duckdb::LogicalType::VARCHAR
                                                   : duckdb::LogicalType::BIGINT;
  if (input.GetBoundFunction().GetArguments().size() > 1) {
    input.GetBoundFunction().GetArguments()[1] = duckdb::LogicalType::VARCHAR;
  }
}

std::string ReadDefaultDatabase(duckdb::DataChunk& args, duckdb::idx_t row) {
  auto value = args.GetValue(1, row);
  return value.IsNull() ? std::string() : value.GetValue<std::string>();
}

DatasetMeasurement MeasureRelation(duckdb::ClientContext& context,
                                   hyleon::pgwire::CatalogDisplaySource& source,
                                   const duckdb::Value& argument,
                                   const std::string& default_database) {
  auto& query_state = QueryState(context);
  if (argument.type().id() == duckdb::LogicalTypeId::VARCHAR) {
    return query_state.Measure(context, source, argument.GetValue<std::string>(), default_database);
  }
  return query_state.Measure(context, source, argument.GetValue<int64_t>());
}

int64_t RelationBytes(CatalogDisplayQueryState& query_state, duckdb::ClientContext& context,
                      hyleon::pgwire::CatalogDisplaySource& source, const duckdb::Value& argument,
                      const std::string& default_database, RelationMetric metric) {
  int64_t value = -1;
  int64_t total = -1;
  if (argument.type().id() == duckdb::LogicalTypeId::VARCHAR) {
    const auto name = argument.GetValue<std::string>();
    if (metric == RelationMetric::ReclaimableBytes) {
      value = source.MeasureReclaimableBytes(context, name, default_database);
    } else {
      value = query_state.Measure(context, source, name, default_database).bytes;
      if (metric != RelationMetric::LiveBytes) {
        total = query_state.TotalBytes(context, source, name, default_database);
      }
    }
  } else {
    const auto oid = argument.GetValue<int64_t>();
    if (metric == RelationMetric::ReclaimableBytes) {
      value = source.MeasureReclaimableBytes(context, oid);
    } else {
      value = query_state.Measure(context, source, oid).bytes;
      if (metric != RelationMetric::LiveBytes) {
        total = query_state.TotalBytes(context, source, oid);
      }
    }
  }
  if (metric == RelationMetric::TotalBytes) {
    return total;
  }
  if (metric == RelationMetric::IndexBytes) {
    return (total >= 0 && value >= 0 && total > value) ? total - value : 0;
  }
  return value;
}

void SetNull(duckdb::Vector& result, duckdb::idx_t row, const duckdb::LogicalType& type) {
  result.SetValue(row, duckdb::Value(type));
}

template <class WRITE>
void ForEachRow(duckdb::DataChunk& args, WRITE write) {
  for (duckdb::idx_t row = 0; row < args.size(); row++) {
    write(row);
  }
}

void SetText(duckdb::Vector& result, duckdb::idx_t row, const std::string& value) {
  if (value.empty()) {
    SetNull(result, row, duckdb::LogicalType::VARCHAR);
  } else {
    result.SetValue(row, duckdb::Value(value));
  }
}

template <class ENTRY, class LOOKUP>
duckdb::ScalarFunction MakeFieldAccessorFunction(const char* name, DisplayListAccess<ENTRY> access,
                                                 const duckdb::LogicalType& type, LOOKUP lookup) {
  return duckdb::ScalarFunction(
      duckdb::Identifier(name), {duckdb::LogicalType::BIGINT, duckdb::LogicalType::VARCHAR}, type,
      [access, type, lookup](duckdb::DataChunk& args, duckdb::ExpressionState& state,
                             duckdb::Vector& result) {
        auto& context = state.GetContext();
        ForEachRow(args, [&](duckdb::idx_t row) {
          const auto index = args.GetValue(0, row);
          const auto field = args.GetValue(1, row);
          const ENTRY* const entry =
              (index.IsNull() || field.IsNull())
                  ? nullptr
                  : FindLoadedRow(context, index.GetValue<int64_t>(), access);
          std::optional<duckdb::Value> value;
          if (entry != nullptr) {
            value = lookup(*entry, field.GetValue<std::string>());
          }
          result.SetValue(row, value.value_or(duckdb::Value(type)));
        });
      });
}

std::optional<duckdb::Value> NullWhenNegative(int64_t value) {
  return value < 0 ? std::nullopt : std::optional<duckdb::Value>(duckdb::Value::BIGINT(value));
}

std::optional<duckdb::Value> NullWhenEmpty(const std::string& value) {
  return value.empty() ? std::nullopt : std::optional<duckdb::Value>(duckdb::Value(value));
}

std::optional<duckdb::Value> TableOidValue(duckdb::ClientContext& context,
                                           const std::string& catalog, const std::string& schema,
                                           const std::string& table) {
  const auto source = GetCatalogDisplaySource();
  if (!source) {
    return std::nullopt;
  }
  const auto& tables = QueryState(context).TableOids(context, *source);
  const TableOidDisplay* match = nullptr;
  for (const auto& candidate : tables) {
    if (candidate.catalog_name != catalog || candidate.schema_name != schema ||
        candidate.table_name != table) {
      continue;
    }
    match = &candidate;
    break;
  }
  if (match == nullptr) {
    return std::nullopt;
  }
  const int64_t object_id = match->table_id;
  const int64_t oid = object_id < static_cast<int64_t>(kHyleonIndexOidBase)
                          ? object_id
                          : (object_id % 2147483647) + 1;
  return duckdb::Value::BIGINT(oid);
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

duckdb::ScalarFunction MakeTableOidFunction() {
  return duckdb::ScalarFunction(
      duckdb::Identifier("__hyleon_table_oid"),
      {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
      duckdb::LogicalType::BIGINT,
      [](duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        auto& context = state.GetContext();
        ForEachRow(args, [&](duckdb::idx_t row) {
          const auto catalog = args.GetValue(0, row);
          const auto schema = args.GetValue(1, row);
          const auto table = args.GetValue(2, row);
          if (catalog.IsNull() || schema.IsNull() || table.IsNull()) {
            SetNull(result, row, duckdb::LogicalType::BIGINT);
            return;
          }
          const auto value =
              TableOidValue(context, catalog.GetValue<std::string>(),
                            schema.GetValue<std::string>(), table.GetValue<std::string>());
          if (value.has_value()) {
            result.SetValue(row, *value);
          } else {
            SetNull(result, row, duckdb::LogicalType::BIGINT);
          }
        });
      });
}

template <class COMPUTE>
duckdb::ScalarFunction MakeArgumentScalarFunction(const char* name,
                                                  std::vector<duckdb::LogicalType> arguments,
                                                  const duckdb::LogicalType& return_type,
                                                  duckdb::resolve_scalar_types_t resolve_types,
                                                  COMPUTE compute) {
  duckdb::ScalarFunction function(
      duckdb::Identifier(name), std::move(arguments), return_type,
      [compute = std::move(compute), return_type](
          duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        auto& context = state.GetContext();
        const auto source = GetCatalogDisplaySource();
        ForEachRow(args, [&](duckdb::idx_t row) {
          const auto argument = args.GetValue(0, row);
          if (argument.IsNull() || !source) {
            SetNull(result, row, return_type);
            return;
          }
          const auto default_database =
              args.ColumnCount() > 1 ? ReadDefaultDatabase(args, row) : std::string();
          const auto value = compute(context, *source, argument, default_database);
          if (value.has_value()) {
            result.SetValue(row, *value);
          } else {
            SetNull(result, row, return_type);
          }
        });
      });
  function.SetResolveTypesCallback(resolve_types);
  return function;
}

duckdb::ScalarFunction MakeRelationMetricFunction(const char* name, RelationMetric metric) {
  return MakeArgumentScalarFunction(
      name, {duckdb::LogicalType::ANY, duckdb::LogicalType::VARCHAR}, duckdb::LogicalType::BIGINT,
      ResolveRelationArgument,
      [metric](duckdb::ClientContext& context, CatalogDisplaySource& source,
               const duckdb::Value& argument, const std::string& default_database) {
        return NullWhenNegative(RelationBytes(QueryState(context), context, source, argument,
                                              default_database, metric));
      });
}

duckdb::ScalarFunction MakeRelationRowsFunction(const char* name, bool fragments) {
  return MakeArgumentScalarFunction(
      name, {duckdb::LogicalType::ANY, duckdb::LogicalType::VARCHAR}, duckdb::LogicalType::BIGINT,
      ResolveRelationArgument,
      [fragments](duckdb::ClientContext& context, CatalogDisplaySource& source,
                  const duckdb::Value& argument, const std::string& default_database) {
        const auto measurement = MeasureRelation(context, source, argument, default_database);
        const int64_t value = fragments ? measurement.fragments : measurement.row_count;
        return NullWhenNegative(measurement.available ? value : -1);
      });
}

duckdb::ScalarFunction MakeRelationVersionFunction() {
  return MakeArgumentScalarFunction(
      "__hyleon_relation_version", {duckdb::LogicalType::ANY, duckdb::LogicalType::VARCHAR},
      duckdb::LogicalType::VARCHAR, ResolveRelationArgument,
      [](duckdb::ClientContext& context, CatalogDisplaySource& source,
         const duckdb::Value& argument, const std::string& default_database) {
        const auto measurement = MeasureRelation(context, source, argument, default_database);
        return NullWhenEmpty(measurement.available ? measurement.dataset_version : std::string());
      });
}

duckdb::ScalarFunction MakeRelationFragmentsJsonFunction() {
  return MakeArgumentScalarFunction(
      "__hyleon_relation_fragments_json", {duckdb::LogicalType::ANY, duckdb::LogicalType::VARCHAR},
      duckdb::LogicalType::VARCHAR, ResolveRelationArgument,
      [](duckdb::ClientContext& context, CatalogDisplaySource& source,
         const duckdb::Value& argument, const std::string& default_database) {
        auto& query_state = QueryState(context);
        const auto json =
            argument.type().id() == duckdb::LogicalTypeId::VARCHAR
                ? query_state.FragmentsJson(context, source, argument.GetValue<std::string>(),
                                            default_database)
                : query_state.FragmentsJson(context, source, argument.GetValue<int64_t>());
        return NullWhenEmpty(json);
      });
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

struct FragmentCacheMetricsBindData final : public duckdb::TableFunctionData {
  std::vector<FragmentCacheMetricRow> rows;
};

struct FragmentCacheMetricsGlobalState final : public duckdb::GlobalTableFunctionState {
  duckdb::idx_t offset = 0;
};

duckdb::unique_ptr<duckdb::FunctionData> BindFragmentCacheMetrics(
    [[maybe_unused]] duckdb::ClientContext& context,
    [[maybe_unused]] duckdb::TableFunctionBindInput& input,
    duckdb::vector<duckdb::LogicalType>& return_types, duckdb::vector<duckdb::Identifier>& names) {
  return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::DOUBLE, duckdb::LogicalType::VARCHAR};
  names = {duckdb::Identifier("metric"), duckdb::Identifier("kind"), duckdb::Identifier("value"),
           duckdb::Identifier("details")};
  auto data = duckdb::make_uniq<FragmentCacheMetricsBindData>();
  data->rows = FragmentCacheMetricsSnapshot();
  return data;
}

duckdb::unique_ptr<duckdb::GlobalTableFunctionState> InitFragmentCacheMetrics(
    [[maybe_unused]] duckdb::ClientContext& context,
    [[maybe_unused]] duckdb::TableFunctionInitInput& input) {
  return duckdb::make_uniq<FragmentCacheMetricsGlobalState>();
}

void ScanFragmentCacheMetrics([[maybe_unused]] duckdb::ClientContext& context,
                              duckdb::TableFunctionInput& data, duckdb::DataChunk& output) {
  auto& state = data.global_state->Cast<FragmentCacheMetricsGlobalState>();
  const auto& bind_data = data.bind_data->Cast<FragmentCacheMetricsBindData>();
  duckdb::idx_t count = 0;
  while (state.offset < bind_data.rows.size() && count < STANDARD_VECTOR_SIZE) {
    const auto& row = bind_data.rows[state.offset++];
    output.data[0].SetValue(count, duckdb::Value(row.metric));
    output.data[1].SetValue(count, duckdb::Value(row.kind));
    output.data[2].SetValue(count, duckdb::Value::DOUBLE(row.value));
    output.data[3].SetValue(count, duckdb::Value(row.details));
    count++;
  }
  output.SetChildCardinality(count);
}

duckdb::TableFunction MakeFragmentCacheMetricsTableFunction() {
  auto function = duckdb::TableFunction(
      duckdb::Identifier("hyleon_fragment_cache_metrics"), duckdb::vector<duckdb::LogicalType>{},
      ScanFragmentCacheMetrics, BindFragmentCacheMetrics, InitFragmentCacheMetrics);
  function.projection_pushdown = false;
  return function;
}

duckdb::ScalarFunction MakeCreateTableFunction() {
  duckdb::ScalarFunction function(
      duckdb::Identifier("__hyleon_create_table"),
      {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR, duckdb::LogicalType::VARCHAR},
      duckdb::LogicalType::VARCHAR,
      [](duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        auto& context = state.GetContext();
        auto source = GetCatalogDisplaySource();
        ForEachRow(args, [&](duckdb::idx_t row) {
          auto catalog = args.GetValue(0, row);
          auto schema = args.GetValue(1, row);
          auto table = args.GetValue(2, row);
          if (catalog.IsNull() || schema.IsNull() || table.IsNull() || !source) {
            SetNull(result, row, duckdb::LogicalType::VARCHAR);
            return;
          }
          const auto ddl =
              source->CreateTableSql(context, catalog.GetValue<std::string>(),
                                     schema.GetValue<std::string>(), table.GetValue<std::string>());
          SetText(result, row, ddl);
        });
      });
  return function;
}

std::optional<duckdb::Value> StatisticsTextValue(const ColumnStatisticDisplay& statistic,
                                                 const std::string& field) {
  if (field == "catalog") {
    return duckdb::Value(statistic.catalog_name);
  }
  if (field == "schema") {
    return duckdb::Value(statistic.schema_name);
  }
  if (field == "table") {
    return duckdb::Value(statistic.table_name);
  }
  if (field == "column") {
    return duckdb::Value(statistic.column_name);
  }
  if (field == "min" && statistic.has_minimum) {
    return duckdb::Value(statistic.minimum);
  }
  if (field == "max" && statistic.has_maximum) {
    return duckdb::Value(statistic.maximum);
  }
  return std::nullopt;
}

std::optional<duckdb::Value> StatisticsDoubleValue(const ColumnStatisticDisplay& statistic,
                                                   const std::string& field) {
  if (field == "null_frac" && statistic.has_null_fraction) {
    return duckdb::Value::DOUBLE(statistic.null_fraction);
  }
  if (field == "n_distinct" && statistic.has_distinct_count) {
    return duckdb::Value::DOUBLE(statistic.distinct_count);
  }
  return std::nullopt;
}

std::optional<std::string> RelationTextField(const RelationDisplay& relation,
                                             const std::string& field) {
  if (field == "object_type") {
    return relation.object_type;
  }
  if (field == "catalog") {
    return relation.catalog_name;
  }
  if (field == "schema") {
    return relation.schema_name;
  }
  if (field == "table") {
    return relation.object_name;
  }
  if (field == "state") {
    return relation.deleted ? "dropped" : "live";
  }
  if (field == "dataset_version") {
    return relation.dataset_version;
  }
  if (field == "purge_started_at") {
    return relation.purge_started_at;
  }
  if (field == "storage") {
    return relation.storage;
  }
  if (field == "ownership") {
    return relation.ownership;
  }
  if (field == "endpoint") {
    return relation.endpoint;
  }
  if (field == "location") {
    return relation.location;
  }
  return std::nullopt;
}

std::optional<duckdb::Value> RegistryTextValue(const RelationDisplay& relation,
                                               const std::string& field) {
  const auto value = RelationTextField(relation, field);
  if (!value.has_value()) {
    return std::nullopt;
  }
  const bool empty_allowed =
      field == "object_type" || field == "catalog" || field == "table" || field == "state";
  if (value->empty() && !empty_allowed) {
    return std::nullopt;
  }
  return duckdb::Value(*value);
}

std::optional<duckdb::Value> RelationBigintValue(const RelationDisplay& relation,
                                                 const std::string& field) {
  return field == "object_id"
             ? std::optional<duckdb::Value>(duckdb::Value::BIGINT(relation.object_id))
             : std::nullopt;
}

std::optional<duckdb::Value> DroppedColumnTextValue(const TableColumnDisplay& column,
                                                    const std::string& field) {
  if (field == "catalog") {
    return duckdb::Value(column.catalog_name);
  }
  if (field == "schema") {
    return duckdb::Value(column.schema_name);
  }
  if (field == "table") {
    return duckdb::Value(column.table_name);
  }
  if (field == "column") {
    return duckdb::Value(column.column_name);
  }
  if (field == "data_type") {
    return duckdb::Value(column.data_type);
  }
  return std::nullopt;
}

std::optional<duckdb::Value> DroppedColumnBigintValue(const TableColumnDisplay& column,
                                                      const std::string& field) {
  if (field == "table_id") {
    return duckdb::Value::BIGINT(column.table_id);
  }
  if (field == "column_index") {
    return duckdb::Value::BIGINT(column.column_index);
  }
  if (field == "data_type_id") {
    return duckdb::Value::BIGINT(column.data_type_id);
  }
  if (field == "not_null") {
    return duckdb::Value::BIGINT(column.not_null ? 1 : 0);
  }
  if (field == "numeric_precision") {
    return duckdb::Value::BIGINT(column.numeric_precision);
  }
  if (field == "numeric_scale") {
    return duckdb::Value::BIGINT(column.numeric_scale);
  }
  if (field == "has_default") {
    return duckdb::Value::BIGINT(column.has_default ? 1 : 0);
  }
  return std::nullopt;
}

duckdb::ScalarFunction MakeStatisticsTextFunction() {
  return MakeFieldAccessorFunction("__hyleon_stats_text", &CatalogDisplayQueryState::Statistics,
                                   duckdb::LogicalType::VARCHAR, StatisticsTextValue);
}

duckdb::ScalarFunction MakeStatisticsDoubleFunction() {
  return MakeFieldAccessorFunction("__hyleon_stats_double", &CatalogDisplayQueryState::Statistics,
                                   duckdb::LogicalType::DOUBLE, StatisticsDoubleValue);
}

duckdb::ScalarFunction MakeRegistryTextFunction() {
  return MakeFieldAccessorFunction("__hyleon_registry_text", &CatalogDisplayQueryState::Relations,
                                   duckdb::LogicalType::VARCHAR, RegistryTextValue);
}

duckdb::ScalarFunction MakeRegistryBigintFunction() {
  return MakeFieldAccessorFunction("__hyleon_registry_bigint", &CatalogDisplayQueryState::Relations,
                                   duckdb::LogicalType::BIGINT, RelationBigintValue);
}

duckdb::ScalarFunction MakeDroppedColumnTextFunction() {
  return MakeFieldAccessorFunction("__hyleon_dropped_column_text",
                                   &CatalogDisplayQueryState::DroppedColumns,
                                   duckdb::LogicalType::VARCHAR, DroppedColumnTextValue);
}

duckdb::ScalarFunction MakeDroppedColumnBigintFunction() {
  return MakeFieldAccessorFunction("__hyleon_dropped_column_bigint",
                                   &CatalogDisplayQueryState::DroppedColumns,
                                   duckdb::LogicalType::BIGINT, DroppedColumnBigintValue);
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
      transaction, schema, "__hyleon_stats_count",
      MakeLoadedRowCountFunction("__hyleon_stats_count", &CatalogDisplayQueryState::Statistics));
  CreateDisplayScalar(transaction, schema, "__hyleon_stats_text", MakeStatisticsTextFunction());
  CreateDisplayScalar(transaction, schema, "__hyleon_stats_double", MakeStatisticsDoubleFunction());
  CreateDisplayTableFunction(transaction, schema, "hyleon_fragment_cache_metrics",
                             MakeFragmentCacheMetricsTableFunction());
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
