#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/index/index_type.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"

#include "duckdb/hyleon/extension/parser_extension_plan.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/index/index_list.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "hyleon/common/detail/internal_catalog.hpp"
#include "hyleon/common/json/json_reader.hpp"
#include "hyleon/common/text/sql_quote.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::index {}
using namespace duckdb::hyleon::storage::lance::index;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::json;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::index {

namespace {
string IndexDefinitionText(const string& schema, const string& table,
                           const ::hyleon::metadata::IndexInfo& index) {
  string definition = "CREATE INDEX " + ::hyleon::common::text::QuoteDoubleQuoted(index.name) +
                      " ON " + ::hyleon::common::text::QuoteDoubleQuoted(schema) + "." +
                      ::hyleon::common::text::QuoteDoubleQuoted(table) + " USING " +
                      index.index_type + " (" +
                      ::hyleon::common::json::DecodeIndexColumnsJson(index.columns_json) + ")";
  const auto params = ::hyleon::common::text::TrimSpaceCopy(index.params_json);
  if (!params.empty() && params != "{}") {
    definition += " WITH (params = " + ::hyleon::common::text::QuoteDoubled(params, '\'') + ")";
  }
  return definition;
}

bool ReadJSONFragmentId(duckdb_yyjson::yyjson_val* value, int64_t& fragment_id) {
  if (value == nullptr || !duckdb_yyjson::yyjson_is_int(value)) {
    return false;
  }
  const std::optional<int64_t> parsed = ::hyleon::common::json::TryReadJSONInt64(value);
  if (!parsed.has_value()) {
    fragment_id = 0;
    return true;
  }
  fragment_id = *parsed;
  return true;
}

vector<Value> ParseFragmentIds(const string& json) {
  vector<Value> result;
  const auto text = ::hyleon::common::text::TrimSpaceCopy(json);
  if (text.empty()) {
    return result;
  }
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = ::hyleon::common::json::JSONDocument::Parse(text, 0, error);
  auto* root = document.Root();
  ::hyleon::common::json::ForEachJSONArrayItem(root, [&](duckdb_yyjson::yyjson_val* item) {
    auto* value = ::hyleon::common::json::JSONField(item, "fragment_id");
    if (value == nullptr) {
      value = item;
    }
    int64_t fragment_id = 0;
    if (ReadJSONFragmentId(value, fragment_id)) {
      result.push_back(Value::BIGINT(fragment_id));
    }
  });
  return result;
}

vector<vector<Value>> BuildLanceIndexRows(ClientContext& context, bool table_mode) {
  if (!MetadataStoreConfigured(context)) {
    throw CatalogException("the catalog registry requires the metadata store to be configured");
  }
  auto& store = GetMetadataStore(context);
  vector<vector<Value>> rows;
  if (table_mode) {
    for (const auto& catalog : store.ListCatalogs()) {
      for (const auto& schema : store.ListSchemas(catalog.id)) {
        for (const auto& table : store.ListTables(schema.id)) {
          rows.push_back(
              {Value(catalog.name), Value(schema.name), Value(table.name), Value::BIGINT(table.id),
               Value(LanceResolveRegistryLocation(catalog.location, table.location)),
               Value::BIGINT(table.dataset_version),
               Value::LIST(LogicalType::BIGINT, ParseFragmentIds(table.fragments_json))});
        }
      }
    }
    return rows;
  }
  const auto snapshot_tsn = LanceEnsureRegistrySnapshot(context, store);
  const auto indexes =
      snapshot_tsn > 0 ? store.ListAllIndexesAtSnapshot(snapshot_tsn) : store.ListIndexes();
  for (const auto& index : indexes) {
    ::hyleon::metadata::ResolvedTableEntry resolved;
    if (!::hyleon::metadata::ResolveTableById(store, index.table_id, resolved)) {
      continue;
    }
    const auto& table = resolved.table;
    const auto& schema = resolved.schema;
    const auto& catalog = resolved.catalog;
    const auto details = index.details_json.empty() ? string("{}") : index.details_json;
    rows.push_back(
        {Value(catalog.name), Value(schema.name), Value(table.name), Value::BIGINT(table.id),
         Value::BIGINT(index.id), Value(index.name), Value(index.index_type),
         Value(::hyleon::common::json::DecodeIndexColumnsJson(index.columns_json)),
         Value(index.params_json), Value::BIGINT(index.rows_indexed),
         Value::BIGINT(index.size_bytes), Value(details), Value::BOOLEAN(index.deleted),
         Value(IndexDefinitionText(schema.name, table.name, index)),
         Value::BIGINT(index.dataset_version), Value(index.metadata_json),
         Value::LIST(LogicalType::BIGINT, ParseFragmentIds(index.covered_fragments_json)),
         Value::LIST(LogicalType::BIGINT, ParseFragmentIds(index.uncovered_fragments_json))});
  }
  return rows;
}

class LanceIndexListQueryState final : public ClientContextState {
public:
  void QueryBegin(ClientContext& context) override {
    (void)context;
    table_rows.reset();
    index_rows.reset();
  }

  const vector<vector<Value>>& TableRows(ClientContext& context) {
    if (!table_rows) {
      table_rows = BuildLanceIndexRows(context, true);
    }
    return *table_rows;
  }

  const vector<vector<Value>>& IndexRows(ClientContext& context) {
    if (!index_rows) {
      index_rows = BuildLanceIndexRows(context, false);
    }
    return *index_rows;
  }

private:
  optional<vector<vector<Value>>> table_rows;
  optional<vector<vector<Value>>> index_rows;
};

LanceIndexListQueryState& IndexListState(ClientContext& context) {
  return *context.registered_state->GetOrCreate<LanceIndexListQueryState>(
      "hyleon_index_list_state");
}

optional<idx_t> LanceIndexTextColumn(const string& field, bool table_mode) {
  if (table_mode) {
    if (field == "catalog_name") {
      return 0;
    }
    if (field == "schema_name") {
      return 1;
    }
    if (field == "table_name") {
      return 2;
    }
    if (field == "location") {
      return 4;
    }
    return nullopt;
  }
  if (field == "catalog_name") {
    return 0;
  }
  if (field == "schema_name") {
    return 1;
  }
  if (field == "table_name") {
    return 2;
  }
  if (field == "index_name") {
    return 5;
  }
  if (field == "index_type") {
    return 6;
  }
  if (field == "columns") {
    return 7;
  }
  if (field == "params") {
    return 8;
  }
  if (field == "details") {
    return 11;
  }
  if (field == "definition") {
    return 13;
  }
  if (field == "metadata") {
    return 15;
  }
  return nullopt;
}

optional<idx_t> LanceIndexBigintColumn(const string& field, bool table_mode) {
  if (table_mode) {
    if (field == "table_id") {
      return 3;
    }
    if (field == "dataset_version") {
      return 5;
    }
    return nullopt;
  }
  if (field == "table_id") {
    return 3;
  }
  if (field == "index_id") {
    return 4;
  }
  if (field == "rows_indexed") {
    return 9;
  }
  if (field == "size_bytes") {
    return 10;
  }
  if (field == "deleted") {
    return 12;
  }
  if (field == "dataset_version") {
    return 14;
  }
  return nullopt;
}

optional<idx_t> LanceIndexFragmentsColumn(const string& field) {
  if (field == "covered_fragments") {
    return 16;
  }
  if (field == "uncovered_fragments") {
    return 17;
  }
  return nullopt;
}

ScalarFunction MakeLanceIndexCountFunction(const char* name, bool table_mode) {
  ScalarFunction function(Identifier(name), {}, LogicalType::BIGINT,
                          [table_mode](DataChunk& args, ExpressionState& state, Vector& result) {
                            (void)args;
                            auto& context = state.GetContext();
                            const auto& rows = table_mode
                                                   ? IndexListState(context).TableRows(context)
                                                   : IndexListState(context).IndexRows(context);
                            result.SetValue(0, Value::BIGINT(static_cast<int64_t>(rows.size())));
                          });
  function.SetStability(FunctionStability::VOLATILE);
  function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
  function.SetFallible();
  return function;
}

ScalarFunction MakeLanceIndexTextFunction(const char* name, bool table_mode) {
  ScalarFunction function(
      Identifier(name), {LogicalType::BIGINT, LogicalType::VARCHAR}, LogicalType::VARCHAR,
      [table_mode](DataChunk& args, ExpressionState& state, Vector& result) {
        auto& context = state.GetContext();
        const auto& rows = table_mode ? IndexListState(context).TableRows(context)
                                      : IndexListState(context).IndexRows(context);
        for (idx_t row = 0; row < args.size(); row++) {
          const auto index = args.GetValue(0, row);
          const auto field = args.GetValue(1, row);
          if (index.IsNull() || field.IsNull()) {
            result.SetValue(row, Value(LogicalType::VARCHAR));
            continue;
          }
          const auto idx = index.GetValue<int64_t>();
          const auto column = LanceIndexTextColumn(field.GetValue<string>(), table_mode);
          if (idx < 0 || static_cast<size_t>(idx) >= rows.size() || !column.has_value() ||
              *column >= rows[static_cast<size_t>(idx)].size()) {
            result.SetValue(row, Value(LogicalType::VARCHAR));
            continue;
          }
          result.SetValue(row, rows[static_cast<size_t>(idx)][*column]);
        }
      });
  function.SetStability(FunctionStability::VOLATILE);
  function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
  function.SetFallible();
  return function;
}

ScalarFunction MakeLanceIndexBigintFunction(const char* name, bool table_mode) {
  ScalarFunction function(
      Identifier(name), {LogicalType::BIGINT, LogicalType::VARCHAR}, LogicalType::BIGINT,
      [table_mode](DataChunk& args, ExpressionState& state, Vector& result) {
        auto& context = state.GetContext();
        const auto& rows = table_mode ? IndexListState(context).TableRows(context)
                                      : IndexListState(context).IndexRows(context);
        for (idx_t row = 0; row < args.size(); row++) {
          const auto index = args.GetValue(0, row);
          const auto field = args.GetValue(1, row);
          if (index.IsNull() || field.IsNull()) {
            result.SetValue(row, Value(LogicalType::BIGINT));
            continue;
          }
          const auto idx = index.GetValue<int64_t>();
          const auto field_name = field.GetValue<string>();
          const auto column = LanceIndexBigintColumn(field_name, table_mode);
          if (idx < 0 || static_cast<size_t>(idx) >= rows.size() || !column.has_value()) {
            result.SetValue(row, Value(LogicalType::BIGINT));
            continue;
          }
          const auto& value = rows[static_cast<size_t>(idx)][*column];
          if (!table_mode && field_name == "deleted") {
            result.SetValue(row, Value::BIGINT(value.GetValue<bool>() ? 1 : 0));
          } else {
            result.SetValue(row, value);
          }
        }
      });
  function.SetStability(FunctionStability::VOLATILE);
  function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
  function.SetFallible();
  return function;
}

ScalarFunction MakeLanceIndexFragmentsFunction(const char* name, bool table_mode) {
  vector<LogicalType> arguments = {LogicalType::BIGINT};
  if (!table_mode) {
    arguments.push_back(LogicalType::VARCHAR);
  }
  ScalarFunction function(
      Identifier(name), std::move(arguments), LogicalType::LIST(LogicalType::BIGINT),
      [table_mode](DataChunk& args, ExpressionState& state, Vector& result) {
        auto& context = state.GetContext();
        const auto& rows = table_mode ? IndexListState(context).TableRows(context)
                                      : IndexListState(context).IndexRows(context);
        for (idx_t row = 0; row < args.size(); row++) {
          const auto index = args.GetValue(0, row);
          if (index.IsNull()) {
            result.SetValue(row, Value(LogicalType::LIST(LogicalType::BIGINT)));
            continue;
          }
          const auto idx = index.GetValue<int64_t>();
          optional<idx_t> column;
          if (table_mode) {
            column = 6;
          } else {
            const auto field = args.GetValue(1, row);
            if (!field.IsNull()) {
              column = LanceIndexFragmentsColumn(field.GetValue<string>());
            }
          }
          if (idx < 0 || static_cast<size_t>(idx) >= rows.size() || !column.has_value()) {
            result.SetValue(row, Value(LogicalType::LIST(LogicalType::BIGINT)));
            continue;
          }
          result.SetValue(row, rows[static_cast<size_t>(idx)][*column]);
        }
      });
  function.SetStability(FunctionStability::VOLATILE);
  function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
  function.SetFallible();
  return function;
}

void RegisterLanceIndexScalar(ExtensionLoader& loader, ScalarFunction function) {
  const auto name = function.name.GetIdentifierName();
  CreateScalarFunctionInfo info(std::move(function));
  ::hyleon::common::detail::RegisterHelperFunction(loader.GetDatabaseInstance(), info, name);
}
}

void RegisterLanceIndexListFunctions(ExtensionLoader& loader) {
  RegisterLanceIndexScalar(loader, MakeLanceIndexCountFunction("__hyleon_index_count", false));
  RegisterLanceIndexScalar(loader, MakeLanceIndexCountFunction("__hyleon_table_count", true));
  RegisterLanceIndexScalar(loader, MakeLanceIndexTextFunction("__hyleon_index_text", false));
  RegisterLanceIndexScalar(loader, MakeLanceIndexTextFunction("__hyleon_table_text", true));
  RegisterLanceIndexScalar(loader, MakeLanceIndexBigintFunction("__hyleon_index_bigint", false));
  RegisterLanceIndexScalar(loader, MakeLanceIndexBigintFunction("__hyleon_table_bigint", true));
  RegisterLanceIndexScalar(loader,
                           MakeLanceIndexFragmentsFunction("__hyleon_index_fragments", false));
  RegisterLanceIndexScalar(loader,
                           MakeLanceIndexFragmentsFunction("__hyleon_table_fragments", true));
}

}
