#include "hyleon/pgwire/catalog_display.hpp"

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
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

std::string RelationRegistrySelect() {
  return "SELECT __hyleon_registry_text(index, 'object_type') AS object_type, "
         "__hyleon_registry_text(index, 'catalog') AS catalog_name, "
         "__hyleon_registry_text(index, 'schema') AS schema_name, "
         "__hyleon_registry_text(index, 'table') AS object_name, "
         "__hyleon_registry_bigint(index, 'object_id') AS object_id, "
         "__hyleon_registry_bigint(index, 'owner_id') AS owner_id, "
         "__hyleon_registry_acl(index, 'acl') AS acl, "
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
                                   ::hyleon::pgwire::CatalogDisplaySource& source,
                                   const duckdb::Value& argument,
                                   const std::string& default_database) {
  auto& query_state = QueryState(context);
  if (argument.type().id() == duckdb::LogicalTypeId::VARCHAR) {
    return query_state.Measure(context, source, argument.GetValue<std::string>(), default_database);
  }
  return query_state.Measure(context, source, argument.GetValue<int64_t>());
}

int64_t RelationBytes(CatalogDisplayQueryState& query_state, duckdb::ClientContext& context,
                      ::hyleon::pgwire::CatalogDisplaySource& source, const duckdb::Value& argument,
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
  if (field == "object_id") {
    return duckdb::Value::BIGINT(relation.object_id);
  }
  if (field == "owner_id") {
    return duckdb::Value::BIGINT(relation.owner_id);
  }
  return std::nullopt;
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

}

}
