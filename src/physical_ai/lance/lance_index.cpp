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

#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "json_reader.hpp"
#include "lance_arrow_compat.hpp"
#include "lance_catalog_registry.hpp"
#include "lance_common.hpp"
#include "lance_dataset_cache.hpp"
#include "lance_ffi.hpp"
#include "lance_index_incremental.hpp"
#include "lance_metadata_store.hpp"
#include "lance_statement_grammar.hpp"
#include "lance_table_entry.hpp"
#include "metadata/metadata_store.hpp"
#include "parser_extension_plan.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/internal_catalog.hpp"
#include "pgwire/sql_quote.hpp"
#include "positional_arguments.hpp"
#include "string_util.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>

namespace duckdb {

namespace {

vector<string> StripMatchingColumnQualifier(const vector<string>& column_names,
                                            const vector<string>& table_qualifier) {
  if (column_names.size() <= 1 || table_qualifier.empty()) {
    return column_names;
  }

  auto max_prefix = std::min<idx_t>(column_names.size() - 1, table_qualifier.size());
  for (idx_t prefix_len = max_prefix; prefix_len > 0; prefix_len--) {
    auto qualifier_offset = table_qualifier.size() - prefix_len;
    bool matches = true;
    for (idx_t i = 0; i < prefix_len; i++) {
      if (!hyleon::pgwire::EqualFold(column_names[i], table_qualifier[qualifier_offset + i])) {
        matches = false;
        break;
      }
    }
    if (matches) {
      using column_diff_t = vector<string>::difference_type;
      auto prefix_len_diff = NumericCast<column_diff_t>(prefix_len);
      return {column_names.begin() + prefix_len_diff, column_names.end()};
    }
  }

  return column_names;
}

bool TryParseLanceFieldPathSegments(const string& path, vector<string>& out_segments) {
  out_segments.clear();
  auto s = physical_ai::TrimSpaceCopy(path);
  if (s.empty()) {
    return false;
  }

  idx_t i = 0;
  while (i < s.size()) {
    string segment;
    if (s[i] == '`') {
      i++;
      bool closed = false;
      while (i < s.size()) {
        auto c = s[i];
        if (c != '`') {
          segment.push_back(c);
          i++;
          continue;
        }
        if (i + 1 < s.size() && s[i + 1] == '`') {
          segment.push_back('`');
          i += 2;
          continue;
        }
        i++;
        closed = true;
        break;
      }
      if (!closed) {
        return false;
      }
    } else {
      auto start = i;
      while (i < s.size() && s[i] != '.') {
        if (s[i] == '`') {
          return false;
        }
        i++;
      }
      segment = s.substr(start, i - start);
    }

    if (segment.empty()) {
      return false;
    }
    out_segments.push_back(std::move(segment));

    if (i == s.size()) {
      return true;
    }
    if (s[i] != '.') {
      return false;
    }
    i++;
    if (i == s.size()) {
      return false;
    }
  }

  return !out_segments.empty();
}

string NormalizeTableIndexColumnPath(const string& column, const QualifiedName& table_name) {
  vector<string> segments;
  if (!TryParseLanceFieldPathSegments(column, segments)) {
    return column;
  }

  vector<string> const table_qualifier = {table_name.Catalog().GetIdentifierName(),
                                          table_name.Schema().GetIdentifierName(),
                                          table_name.Name().GetIdentifierName()};
  return FormatLanceFieldPath(StripMatchingColumnQualifier(segments, table_qualifier));
}

}

namespace {

LanceTableEntry* LookupIndexTableEntry(ClientContext& context, const string& catalog,
                                       const string& schema, const string& table) {
  auto& entry =
      Catalog::GetEntry(context, CatalogType::TABLE_ENTRY,
                        QualifiedName(Identifier(catalog), Identifier(schema), Identifier(table)));
  return TryAsLanceTableEntry(entry);
}

LanceTableEntry& ResolveIndexTableTarget(ClientContext& context, const string& catalog,
                                         const string& schema, const string& table,
                                         const char* function_name) {
  auto* lance_entry = LookupIndexTableEntry(context, catalog, schema, table);
  if (lance_entry == nullptr) {
    throw NotImplementedException(string(function_name) + " only supports tables backed by Lance");
  }
  return *lance_entry;
}

LanceTableEntry& ResolveIndexTableTargetForExecution(ClientContext& context, const string& catalog,
                                                     const string& schema, const string& table,
                                                     const char* function_name) {
  auto* lance_entry = LookupIndexTableEntry(context, catalog, schema, table);
  if (lance_entry == nullptr) {
    throw InternalException(string(function_name) + " resolved non-Lance table entry");
  }
  return *lance_entry;
}

string IndexDefinitionText(const string& schema, const string& table,
                           const hyleon::metadata::IndexInfo& index) {
  string definition = "CREATE INDEX " + hyleon::pgwire::QuoteDoubleQuoted(index.name) + " ON " +
                      hyleon::pgwire::QuoteDoubleQuoted(schema) + "." +
                      hyleon::pgwire::QuoteDoubleQuoted(table) + " USING " + index.index_type +
                      " (" + physical_ai::DecodeIndexColumnsJson(index.columns_json) + ")";
  const auto params = physical_ai::TrimSpaceCopy(index.params_json);
  if (!params.empty() && params != "{}") {
    definition += " WITH (params = " + hyleon::pgwire::QuoteDoubled(params, '\'') + ")";
  }
  return definition;
}

}

struct LanceIndexDdlBindData final : public FunctionData {
  string catalog;
  string schema;
  string table;
  string index_name;
  bool if_exists = false;
  bool no_op = false;
  bool registry_backed = false;
  int64_t table_id = 0;
  int64_t index_id = 0;
  int64_t index_version = 0;
  string table_text;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    auto copy = make_uniq<LanceIndexDdlBindData>();
    copy->catalog = catalog;
    copy->schema = schema;
    copy->table = table;
    copy->index_name = index_name;
    copy->if_exists = if_exists;
    copy->no_op = no_op;
    copy->registry_backed = registry_backed;
    copy->table_id = table_id;
    copy->index_id = index_id;
    copy->index_version = index_version;
    copy->table_text = table_text;
    return copy;
  }

  [[nodiscard]] bool Equals(const FunctionData& other_p) const override {
    const auto& other = other_p.Cast<LanceIndexDdlBindData>();
    return catalog == other.catalog && schema == other.schema && table == other.table &&
           index_name == other.index_name && if_exists == other.if_exists && no_op == other.no_op &&
           registry_backed == other.registry_backed && table_id == other.table_id &&
           index_id == other.index_id && index_version == other.index_version &&
           table_text == other.table_text;
  }
};

namespace {

LanceDatasetHandle OpenIndexDdlDataset(ClientContext& context,
                                       const LanceIndexDdlBindData& bind_data,
                                       const char* function_name) {
  string display_uri;
  auto& lance_entry = ResolveIndexTableTargetForExecution(
      context, bind_data.catalog, bind_data.schema, bind_data.table, function_name);
  return LanceOpenTableDataset(context, lance_entry, display_uri);
}

void InvalidateIndexDdlDatasetCache(ClientContext& context, const LanceIndexDdlBindData& bind_data,
                                    const char* function_name) {
  auto& lance_entry = ResolveIndexTableTargetForExecution(
      context, bind_data.catalog, bind_data.schema, bind_data.table, function_name);
  LanceInvalidateDatasetCacheForTable(context, lance_entry);
}

}

struct LanceIndexDdlGlobalState final : public GlobalTableFunctionState {
  bool finished = false;
};

namespace {

unique_ptr<FunctionData> LanceDropIndexNamedBind(ClientContext& context,
                                                 TableFunctionBindInput& input,
                                                 vector<LogicalType>& return_types,
                                                 vector<Identifier>& names) {
  if (input.inputs.size() != 2) {
    throw BinderException("DROP INDEX requires an index name");
  }
  for (const auto& i : input.inputs) {
    if (i.IsNull()) {
      throw BinderException("DROP INDEX inputs cannot be NULL");
    }
  }
  auto index_name = physical_ai::ArgumentString(input, 0, "bind");
  auto if_exists = physical_ai::ArgumentCastBool(input, 1, "bind");
  if (index_name.empty()) {
    throw BinderException("DROP INDEX index name cannot be empty");
  }

  string catalog;
  string schema;
  string table;
  bool no_op = false;
  int64_t table_id = 0;
  int64_t index_id = 0;
  int64_t index_version = 0;
  string table_text;
  if (!MetadataStoreConfigured(context)) {
    if (if_exists) {
      no_op = true;
    } else {
      ThrowLanceIndexMissing(index_name);
    }
  } else {
    auto& store = GetMetadataStore(context);
    const auto snapshot_tsn = LanceEnsureRegistrySnapshot(context, store);
    hyleon::metadata::IndexInfo existing;
    hyleon::metadata::ResolvedTableEntry resolved;
    const bool found =
        (snapshot_tsn > 0 ? store.GetIndexAtSnapshot(index_name, snapshot_tsn, existing)
                          : store.GetIndex(index_name, existing)) &&
        hyleon::metadata::ResolveTableById(store, existing.table_id, resolved);
    if (!found) {
      if (if_exists) {
        no_op = true;
      } else {
        ThrowLanceIndexMissing(index_name);
      }
    } else {
      auto& lance_entry = ResolveIndexTableTarget(
          context, resolved.catalog.name, resolved.schema.name, resolved.table.name, "DROP INDEX");
      lance_entry.CheckCatalogWritable("DROP INDEX");
      RequireLanceTableOwner(context, lance_entry.RegistryTableId(), resolved.catalog.name,
                             resolved.schema.name, resolved.table.name, "DROP INDEX");
      catalog = resolved.catalog.name;
      schema = resolved.schema.name;
      table = resolved.table.name;
      table_id = resolved.table.id;
      index_id = existing.id;
      index_version = existing.version;
      table_text = catalog + "." + schema + "." + table;
    }
  }

  return_types = {LogicalType::BIGINT};
  names = {"Count"};
  auto result = make_uniq<LanceIndexDdlBindData>();
  result->catalog = std::move(catalog);
  result->schema = std::move(schema);
  result->table = std::move(table);
  result->index_name = std::move(index_name);
  result->if_exists = if_exists;
  result->no_op = no_op;
  result->registry_backed = !no_op;
  result->table_id = table_id;
  result->index_id = index_id;
  result->index_version = index_version;
  result->table_text = std::move(table_text);
  return result;
}

unique_ptr<GlobalTableFunctionState> LanceIndexDdlInitGlobal(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<LanceIndexDdlGlobalState>();
}

void LanceDropIndexFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  auto& gstate = data.global_state->Cast<LanceIndexDdlGlobalState>();
  if (gstate.finished) {
    output.SetChildCardinality(0);
    return;
  }
  gstate.finished = true;

  const auto& bind_data = data.bind_data->Cast<LanceIndexDdlBindData>();
  if (bind_data.no_op) {
    output.SetChildCardinality(0);
    return;
  }
  auto& store = GetMetadataStore(context);
  auto& lance_entry = ResolveIndexTableTargetForExecution(
      context, bind_data.catalog, bind_data.schema, bind_data.table, "__lance_drop_index_table");
  lance_entry.CheckCatalogWritable("DROP INDEX");
  RequireLanceTableOwner(context, lance_entry.RegistryTableId(), bind_data.catalog,
                         bind_data.schema, bind_data.table, "DROP INDEX");
  const string dataset_path = lance_entry.DatasetUri();
  auto& table_catalog = lance_entry.catalog;
  auto alter = LanceBeginTrackedTableAlter(context, lance_entry);
  auto dataset = OpenIndexDdlDataset(context, bind_data, "__lance_drop_index_table");

  auto rc = lance_dataset_drop_index(dataset.Handle(), bind_data.index_name.c_str());
  dataset = LanceDatasetHandle();
  if (rc != 0) {
    throw IOException("Failed to drop Lance index" + LanceFormatErrorSuffix());
  }
  InvalidateIndexDdlDatasetCache(context, bind_data, "__lance_drop_index_table");
  alter.Finish(context, dataset_path);

  if (bind_data.registry_backed) {
    LanceRecordDdlDropIndex(context, table_catalog, store, bind_data.table_id, bind_data.index_id,
                            bind_data.index_version);
    LanceMarkIndexMetadataChanged(context, table_catalog);
  }

  output.SetChildCardinality(0);
}

bool ReadJSONFragmentId(duckdb_yyjson::yyjson_val* value, int64_t& fragment_id) {
  if (value == nullptr || !duckdb_yyjson::yyjson_is_int(value)) {
    return false;
  }
  const std::optional<int64_t> parsed = physical_ai::TryReadJSONInt64(value);
  if (!parsed.has_value()) {
    fragment_id = 0;
    return true;
  }
  fragment_id = *parsed;
  return true;
}

vector<Value> ParseFragmentIds(const string& json) {
  vector<Value> result;
  const auto text = physical_ai::TrimSpaceCopy(json);
  if (text.empty()) {
    return result;
  }
  duckdb_yyjson::yyjson_read_err error{};
  const auto document = physical_ai::JSONDocument::Parse(text, 0, error);
  auto* root = document.Root();
  physical_ai::ForEachJSONArrayItem(root, [&](duckdb_yyjson::yyjson_val* item) {
    auto* value = physical_ai::JSONField(item, "fragment_id");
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
    hyleon::metadata::ResolvedTableEntry resolved;
    if (!hyleon::metadata::ResolveTableById(store, index.table_id, resolved)) {
      continue;
    }
    const auto& table = resolved.table;
    const auto& schema = resolved.schema;
    const auto& catalog = resolved.catalog;
    const auto details = index.details_json.empty() ? string("{}") : index.details_json;
    rows.push_back(
        {Value(catalog.name), Value(schema.name), Value(table.name), Value::BIGINT(table.id),
         Value::BIGINT(index.id), Value(index.name), Value(index.index_type),
         Value(physical_ai::DecodeIndexColumnsJson(index.columns_json)), Value(index.params_json),
         Value::BIGINT(index.rows_indexed), Value::BIGINT(index.size_bytes), Value(details),
         Value::BOOLEAN(index.deleted), Value(IndexDefinitionText(schema.name, table.name, index)),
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
  hyleon::internal::RegisterHelperFunction(loader.GetDatabaseInstance(), info, name);
}

TableFunction LanceDropIndexNamedTableFunction() {
  TableFunction function("__hyleon_drop_index", {LogicalType::VARCHAR, LogicalType::BOOLEAN},
                         LanceDropIndexFunc, LanceDropIndexNamedBind, LanceIndexDdlInitGlobal);
  return function;
}

}

enum class LanceIndexStmtKind : uint8_t { Create = 0, DropNamed = 1 };

struct LanceIndexParseData final : public ParserExtensionParseData {
  explicit LanceIndexParseData(LanceIndexStmtKind kind_p) : kind(kind_p) {}

  LanceIndexStmtKind kind;

  string index_name;
  string target_sql;
  bool target_is_path = false;
  bool has_target = false;

  vector<string> columns;
  string index_type;
  string params_json;
  string options_json;
  string mode = "create";
  bool replace = false;
  bool unique = false;
  bool if_not_exists = false;
  bool if_exists = false;
  bool has_from_clause = false;
  unique_ptr<SelectStatement> fragment_query;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override {
    auto out = make_uniq<LanceIndexParseData>(kind);
    out->index_name = index_name;
    out->target_sql = target_sql;
    out->target_is_path = target_is_path;
    out->has_target = has_target;
    out->columns = columns;
    out->index_type = index_type;
    out->params_json = params_json;
    out->options_json = options_json;
    out->mode = mode;
    out->replace = replace;
    out->unique = unique;
    out->if_not_exists = if_not_exists;
    out->if_exists = if_exists;
    out->has_from_clause = has_from_clause;
    if (fragment_query) {
      out->fragment_query = unique_ptr_cast<SQLStatement, SelectStatement>(fragment_query->Copy());
    }
    return out;
  }

  [[nodiscard]] string ToString() const override {
    string text;
    switch (kind) {
      case LanceIndexStmtKind::Create:
        text = "CREATE ";
        if (unique) {
          text += "UNIQUE ";
        }
        text += "INDEX ";
        if (if_not_exists) {
          text += "IF NOT EXISTS ";
        }
        text += index_name;
        if (has_target) {
          text += " ON " + target_sql;
          if (!index_type.empty()) {
            text += " USING " + index_type;
          }
          text += " (" + StringUtil::Join(columns, ", ") + ")";
        }
        if (!options_json.empty()) {
          text += " WITH (mode = '" + mode + "')";
        }
        if (has_from_clause) {
          text += " FROM (...)";
        }
        return text;
      case LanceIndexStmtKind::DropNamed:
        text = "DROP INDEX ";
        if (if_exists) {
          text += "IF EXISTS ";
        }
        return text + index_name;
      default:
        return "LANCE INDEX STMT";
    }
  }
};

namespace {

ParserExtensionPlanResult LanceIndexPlan([[maybe_unused]] ParserExtensionInfo* info,
                                         ClientContext& context,
                                         unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<LanceIndexParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("LanceIndexPlan received unexpected parse data");
  }

  ParserExtensionPlanResult result;
  optional_ptr<QualifiedName> qname;
  QualifiedName parsed;
  if (!parse_data->target_is_path && !parse_data->target_sql.empty()) {
    parsed = LanceQualifyTableName(context, QualifiedName::Parse(parse_data->target_sql));
    qname = &parsed;
  }
  switch (parse_data->kind) {
    case LanceIndexStmtKind::Create: {
      if (parse_data->unique) {
        throw NotImplementedException(
            "UNIQUE is not supported: a Lance index is not a unique constraint");
      }
      if (parse_data->target_is_path) {
        throw NotImplementedException(
            "CREATE INDEX requires a table name: indexes are catalog objects; create the table "
            "first");
      }
      if (parse_data->columns.size() > 1) {
        throw NotImplementedException("Lance CREATE INDEX currently supports a single column");
      }
      if (parse_data->mode == "create" && !parse_data->has_target) {
        throw ParserException("CREATE INDEX requires ON <table>");
      }
      if (parse_data->if_not_exists && parse_data->mode != "create") {
        throw BinderException("IF NOT EXISTS is only valid with mode=create");
      }
      if (parse_data->has_from_clause && parse_data->mode != "append") {
        throw BinderException("FROM is only valid with mode=append");
      }
      string catalog;
      string schema;
      string table;
      string column;
      if (parse_data->has_target && qname) {
        catalog = qname->Catalog().GetIdentifierName();
        schema = qname->Schema().GetIdentifierName();
        table = qname->Name().GetIdentifierName();
        if (!parse_data->columns.empty()) {
          column = NormalizeTableIndexColumnPath(parse_data->columns[0], *qname);
        }
      }
      auto function = LanceIndexCreatePlanTableFunction();
      function.function_info =
          make_shared_ptr<LanceIndexPlanInfo>(std::move(parse_data->fragment_query));
      result.function = std::move(function);
      result.parameters = {
          Value(catalog),
          Value(schema),
          Value(table),
          Value(parse_data->index_name),
          Value(std::move(column)),
          Value(parse_data->index_type),
          Value(parse_data->params_json),
          Value(parse_data->options_json),
          Value(parse_data->mode),
          Value::BOOLEAN(parse_data->replace),
          Value::BOOLEAN(parse_data->if_not_exists),
          Value::BOOLEAN(parse_data->has_from_clause),
      };
      result.return_type = StatementReturnType::QUERY_RESULT;
      break;
    }
    case LanceIndexStmtKind::DropNamed: {
      result.function = LanceDropIndexNamedTableFunction();
      result.parameters = {Value(parse_data->index_name), Value::BOOLEAN(parse_data->if_exists)};
      result.return_type = StatementReturnType::NOTHING;
      break;
    }
    default:
      throw InternalException("unknown Lance index statement kind");
  }

  return result;
}

}

namespace {

ParserExtension LanceIndexParserExtension() {
  return physical_ai::StatementParserExtension(LanceIndexPlan);
}

}

void RegisterLanceIndex([[maybe_unused]] DBConfig& config, ExtensionLoader& loader) {
  physical_ai::InstallStatementParserExtension(
      physical_ai::StatementParserExtension(LanceIndexPlan), LanceIndexPlan);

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

namespace {

string IndexColumnText(const ParsedExpression& expression) {
  if (expression.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
    return expression.ToString();
  }
  const auto& column_ref = expression.Cast<ColumnRefExpression>();
  vector<string> names;
  names.reserve(column_ref.ColumnNames().size());
  for (const auto& name : column_ref.ColumnNames()) {
    names.push_back(name.GetIdentifierName());
  }
  return FormatLanceFieldPath(names);
}

case_insensitive_map_t<Value> WithOptionsToValues(
    const case_insensitive_map_t<unique_ptr<ParsedExpression>>& options) {
  case_insensitive_map_t<Value> values;
  for (const auto& entry : options) {
    const auto& expression = *entry.second;
    if (expression.GetExpressionClass() == ExpressionClass::CONSTANT) {
      values.emplace(entry.first, expression.Cast<ConstantExpression>().GetLiteral().ToValue());
      continue;
    }
    if (expression.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
      const auto& column_ref = expression.Cast<ColumnRefExpression>();
      if (!column_ref.IsQualified()) {
        values.emplace(entry.first, Value(column_ref.GetColumnName().GetIdentifierName()));
        continue;
      }
    }
    values.emplace(entry.first, Value(expression.ToString()));
  }
  return values;
}

arena_ptr<TransformResultValue> FinalizeHyleonIndexTarget(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto& target = list.Child<ChoiceParseResult>(0).GetResult();
  if (hyleon::pgwire::EqualFold(target.Name(), "StringLiteral")) {
    auto path = transformer.Transform<string>(target);
    return transformer.MakeResult<pair<string, bool>>(make_pair(std::move(path), true));
  }
  auto table = transformer.Transform<unique_ptr<BaseTableRef>>(target);
  return transformer.MakeResult<pair<string, bool>>(
      make_pair(table->GetQualifiedName().ToString(), false));
}

arena_ptr<TransformResultValue> FinalizeHyleonCreateIndex(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  bool if_not_exists = false;
  transformer.TransformOptional(list, 3, if_not_exists);

  const auto index_name = transformer.Transform<QualifiedName>(list, 4).ToString();
  const auto target = transformer.Transform<pair<string, bool>>(list, 6);

  string index_type = "BTREE";
  auto& using_clause = list.Child<OptionalParseResult>(7);
  if (using_clause.HasResult()) {
    auto& using_list = using_clause.GetResult().Cast<ListParseResult>();
    index_type = NormalizeLanceIndexType(
        transformer.Transform<Identifier>(using_list, 1).GetIdentifierName());
  }

  vector<string> columns;
  auto& column_list = PEGTransformerFactory::ExtractResultFromParens(list.GetChild(8));
  for (auto& element : PEGTransformerFactory::ExtractParseResultsFromList(column_list)) {
    auto expression = transformer.Transform<unique_ptr<ParsedExpression>>(element.get());
    columns.push_back(IndexColumnText(*expression));
  }

  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(list, 9, options);
  LanceIndexStatementOptions build_options;
  LanceBuildIndexStatementOptions(WithOptionsToValues(options), index_type, build_options);

  auto data = make_uniq<LanceIndexParseData>(LanceIndexStmtKind::Create);
  data->index_name = index_name;
  data->target_sql = target.first;
  data->target_is_path = target.second;
  data->has_target = true;
  data->columns = std::move(columns);
  data->index_type = std::move(index_type);
  data->params_json = std::move(build_options.params_json);
  data->options_json = std::move(build_options.options_json);
  data->mode = std::move(build_options.mode);
  data->replace = build_options.replace;
  data->unique = list.Child<OptionalParseResult>(1).HasResult();
  data->if_not_exists = if_not_exists;
  auto& from_clause = list.Child<OptionalParseResult>(10);
  if (from_clause.HasResult()) {
    auto& from_list = from_clause.GetResult().Cast<ListParseResult>();
    auto& inner = PEGTransformerFactory::ExtractResultFromParens(from_list.GetChild(1));
    data->fragment_query = transformer.Transform<unique_ptr<SelectStatement>>(inner);
    data->has_from_clause = true;
  }
  return HyleonExtensionStatementResult(transformer, LanceIndexParserExtension(), std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonCreateIndexExisting(PEGTransformer& transformer,
                                                                  ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  bool if_not_exists = false;
  transformer.TransformOptional(list, 3, if_not_exists);
  const auto index_name = transformer.Transform<QualifiedName>(list, 4).ToString();

  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(list, 5, options);
  LanceIndexStatementOptions build_options;
  LanceBuildIndexStatementOptions(WithOptionsToValues(options), "", build_options);
  if (build_options.mode == "create") {
    throw ParserException("CREATE INDEX requires ON <table> for mode=create");
  }
  auto data = make_uniq<LanceIndexParseData>(LanceIndexStmtKind::Create);
  data->index_name = index_name;
  data->has_target = false;
  data->params_json = std::move(build_options.params_json);
  data->options_json = std::move(build_options.options_json);
  data->mode = std::move(build_options.mode);
  data->replace = build_options.replace;
  data->unique = list.Child<OptionalParseResult>(1).HasResult();
  data->if_not_exists = if_not_exists;
  auto& from_clause = list.Child<OptionalParseResult>(6);
  if (from_clause.HasResult()) {
    auto& from_list = from_clause.GetResult().Cast<ListParseResult>();
    auto& inner = PEGTransformerFactory::ExtractResultFromParens(from_list.GetChild(1));
    data->fragment_query = transformer.Transform<unique_ptr<SelectStatement>>(inner);
    data->has_from_clause = true;
  }
  return HyleonExtensionStatementResult(transformer, LanceIndexParserExtension(), std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonCreateIndexDiagnostic(
    [[maybe_unused]] PEGTransformer& transformer, ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  if (!list.Child<OptionalParseResult>(4).HasResult()) {
    throw ParserException("CREATE INDEX requires an index name");
  }
  if (!list.Child<OptionalParseResult>(6).HasResult()) {
    throw ParserException("CREATE INDEX requires ON <table>");
  }
  auto& using_clause = list.Child<OptionalParseResult>(7);
  if (using_clause.HasResult()) {
    auto& using_list = using_clause.GetResult().Cast<ListParseResult>();
    if (!using_list.Child<OptionalParseResult>(1).HasResult()) {
      throw ParserException("CREATE INDEX requires USING <type>");
    }
  }
  throw ParserException("CREATE INDEX requires a non-empty column list");
}

arena_ptr<TransformResultValue> FinalizeHyleonDropIndex(PEGTransformer& transformer,
                                                        ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  bool if_exists = false;
  transformer.TransformOptional(list, 2, if_exists);

  auto data = make_uniq<LanceIndexParseData>(LanceIndexStmtKind::DropNamed);
  data->index_name = transformer.Transform<QualifiedName>(list, 3).ToString();
  data->if_exists = if_exists;
  return HyleonExtensionStatementResult(transformer, LanceIndexParserExtension(), std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonDropIndexTarget(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw ParserException(
      "DROP INDEX names an index only: an index is a catalog object, so it takes no target");
}

arena_ptr<TransformResultValue> FinalizeHyleonDropIndexWithoutName(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw ParserException("DROP INDEX requires an index name");
}

arena_ptr<TransformResultValue> FinalizeHyleonShowIndexesPath(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException(
      "SHOW INDEXES requires a table name: indexes are catalog objects, so a dataset path cannot "
      "be a target");
}

}

vector<GrammarChange> HyleonIndexGrammarChanges() {
  vector<GrammarChange> changes;
  changes.push_back(GrammarChange::AddRule("HyleonIndexTarget <- StringLiteral / BaseTableName",
                                           StartHyleonRule<FinalizeHyleonIndexTarget>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateIndexDiagnostic <- 'CREATE' 'UNIQUE'? 'INDEX' IfNotExists? QualifiedName? "
      "'ON'? HyleonIndexTarget? ('USING' Identifier?)? ('(' List(IndexElement)? ')')? WithList?",
      StartHyleonRule<FinalizeHyleonCreateIndexDiagnostic>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonCreateIndexDiagnostic"));
  changes.push_back(
      GrammarChange::AddRule("HyleonIndexFromClause <- 'FROM' Parens(SelectStatementInternal)"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateIndexExistingStatement <- 'CREATE' 'UNIQUE'? 'INDEX' IfNotExists? QualifiedName "
      "WithList? HyleonIndexFromClause?",
      StartHyleonRule<FinalizeHyleonCreateIndexExisting>));
  changes.push_back(
      GrammarChange::PrependChoice("Statement", "HyleonCreateIndexExistingStatement"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateIndexStatement <- 'CREATE' 'UNIQUE'? 'INDEX' IfNotExists? QualifiedName 'ON' "
      "HyleonIndexTarget ('USING' Identifier)? Parens(List(IndexElement)) WithList? "
      "HyleonIndexFromClause?",
      StartHyleonRule<FinalizeHyleonCreateIndex>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonCreateIndexStatement"));
  changes.push_back(GrammarChange::AddRule("HyleonDropIndexWithoutName <- 'DROP' 'INDEX' IfExists?",
                                           StartHyleonRule<FinalizeHyleonDropIndexWithoutName>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonDropIndexWithoutName"));
  changes.push_back(
      GrammarChange::AddRule("HyleonDropIndexStatement <- 'DROP' 'INDEX' IfExists? QualifiedName",
                             StartHyleonRule<FinalizeHyleonDropIndex>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonDropIndexStatement"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonDropIndexTarget <- 'DROP' 'INDEX' IfExists? QualifiedName 'ON' HyleonIndexTarget?",
      StartHyleonRule<FinalizeHyleonDropIndexTarget>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonDropIndexTarget"));
  changes.push_back(
      GrammarChange::AddRule("HyleonShowIndexesPath <- 'SHOW' 'INDEXES' 'FROM' StringLiteral",
                             StartHyleonRule<FinalizeHyleonShowIndexesPath>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonShowIndexesPath"));
  return changes;
}

}
