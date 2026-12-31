#include "lance_index_incremental.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "integer_value.hpp"
#include "json_reader.hpp"
#include "json_support.hpp"
#include "lance_common.hpp"
#include "lance_dataset_cache.hpp"
#include "lance_ffi.hpp"
#include "lance_metadata_store.hpp"
#include "lance_table_entry.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/bool_text.hpp"
#include "string_util.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace duckdb {

string NormalizeLanceIndexType(const string& index_type) {
  string value = hyleon::pgwire::UnfoldAscii(physical_ai::TrimSpaceCopy(index_type));
  value = StringUtil::Replace(value, "-", "_");
  value = StringUtil::Replace(value, " ", "_");
  return value == "ART" ? string("BTREE") : value;
}

string LanceIndexMissingMessage(const string& index_name) {
  return "Index with name \"" + index_name + "\" does not exist";
}

string LanceIndexExistsMessage(const string& index_name) {
  return "Index with name \"" + index_name + "\" already exists";
}

void ThrowLanceIndexMissing(const string& index_name) {
  throw CatalogException("%s", LanceIndexMissingMessage(index_name));
}

void ThrowLanceIndexExists(const string& index_name) {
  throw CatalogException("%s", LanceIndexExistsMessage(index_name));
}

namespace {

using hyleon::metadata::CatalogInfo;
using hyleon::metadata::IndexInfo;
using hyleon::metadata::SchemaInfo;
using hyleon::metadata::TableInfo;

string FoldedOptionKey(const string& key) {
  return hyleon::pgwire::FoldAscii(physical_ai::TrimSpaceCopy(key));
}

[[noreturn]] void ThrowLanceIndexOptionError(const string& key, const string& message) {
  throw BinderException("WITH " + key + " " + message);
}

void RequireLanceIndexOptionValue(const Value& value, const string& key) {
  if (value.IsNull()) {
    ThrowLanceIndexOptionError(key, "cannot be NULL");
  }
}

bool ValueToBool(const Value& value, const string& key) {
  RequireLanceIndexOptionValue(value, key);
  if (value.type().id() == LogicalTypeId::BOOLEAN) {
    return value.GetValue<bool>();
  }
  const auto signed_value = physical_ai::TryReadIntegerValue(value);
  if (signed_value) {
    return *signed_value != 0;
  }
  const auto unsigned_value = physical_ai::TryReadUnsignedIntegerValue(value);
  if (unsigned_value) {
    return *unsigned_value != 0;
  }
  if (value.type().id() == LogicalTypeId::VARCHAR) {
    const auto parsed = hyleon::pgwire::ParseBoolTextOption(value.GetValue<string>());
    if (!parsed.has_value()) {
      ThrowLanceIndexOptionError(key, "must be a boolean");
    }
    return *parsed;
  }
  ThrowLanceIndexOptionError(key, "must be a boolean");
}

int64_t ValueToPositiveBigInt(const Value& value, const string& key) {
  RequireLanceIndexOptionValue(value, key);
  int64_t result = 0;
  switch (value.type().id()) {
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::UTINYINT:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::UBIGINT:
    case LogicalTypeId::VARCHAR: {
      try {
        result = value.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
      } catch (const std::exception&) {
        ThrowLanceIndexOptionError(key, "must be a positive integer");
      }
      break;
    }
    default:
      ThrowLanceIndexOptionError(key, "must be a positive integer");
  }
  if (result <= 0) {
    ThrowLanceIndexOptionError(key, "must be a positive integer");
  }
  return result;
}

string ValueToString(const Value& value, const string& key) {
  RequireLanceIndexOptionValue(value, key);
  if (value.type().id() != LogicalTypeId::VARCHAR) {
    ThrowLanceIndexOptionError(key, "must be a string");
  }
  return value.GetValue<string>();
}

void AppendJsonValue(string& json, const Value& value) {
  if (value.IsNull()) {
    json += "null";
    return;
  }
  switch (value.type().id()) {
    case LogicalTypeId::BOOLEAN:
      json += hyleon::pgwire::BoolText(value.GetValue<bool>());
      return;
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::UTINYINT:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::UBIGINT:
    case LogicalTypeId::FLOAT:
    case LogicalTypeId::DOUBLE:
    case LogicalTypeId::DECIMAL:
      json += value.ToString();
      return;
    case LogicalTypeId::VARCHAR:
      json += physical_ai::JsonQuote(value.GetValue<string>());
      return;
    default:
      json += physical_ai::JsonQuote(value.ToString());
      return;
  }
}

vector<string> ParseUuidListValue(const Value& value, const string& key) {
  vector<string> out;
  RequireLanceIndexOptionValue(value, key);
  if (value.type().id() == LogicalTypeId::VARCHAR) {
    auto text = physical_ai::TrimSpaceCopy(value.GetValue<string>());
    if (!text.empty() && text.front() == '[') {
      text = text.substr(1, text.size() >= 2 ? text.size() - 2 : 0);
    }
    size_t start = 0;
    while (start <= text.size()) {
      auto comma = text.find(',', start);
      auto part = physical_ai::TrimSpaceCopy(
          comma == string::npos ? text.substr(start) : text.substr(start, comma - start));
      if (!part.empty() && part.front() == '\'' && part.back() == '\'' && part.size() >= 2) {
        part = part.substr(1, part.size() - 2);
      }
      if (!part.empty() && part.front() == '"' && part.back() == '"' && part.size() >= 2) {
        part = part.substr(1, part.size() - 2);
      }
      if (!part.empty()) {
        out.push_back(part);
      }
      if (comma == string::npos) {
        break;
      }
      start = comma + 1;
    }
    return out;
  }
  ThrowLanceIndexOptionError(key, "must be a list of UUID strings");
}

string IndexColumnsJsonOne(const string& column) {
  return physical_ai::JsonQuotedArray(vector<string>{column});
}

string IndexDetailsJsonLocal(const string& params_json) {
  auto text = physical_ai::TrimSpaceCopy(params_json);
  if (text.empty() || text == "{}") {
    return "{}";
  }
  const string key = "\"metric_type\"";
  auto at = text.find(key);
  while (at != string::npos) {
    auto quote = at + key.size();
    while (quote < text.size() && text[quote] != '"') {
      quote++;
    }
    if (quote >= text.size()) {
      break;
    }
    auto end_quote = text.find('"', quote + 1);
    if (end_quote == string::npos) {
      break;
    }
    for (auto i = quote + 1; i < end_quote; i++) {
      text[i] = hyleon::pgwire::UnfoldAscii(text[i]);
    }
    at = text.find(key, end_quote + 1);
  }
  return text;
}

void ResolveTargetTable(ClientContext& context, const string& catalog_name,
                        const string& schema_name, const string& table_name,
                        LanceTableEntry*& out_entry) {
  auto& entry = Catalog::GetEntry(
      context, CatalogType::TABLE_ENTRY,
      QualifiedName(Identifier(catalog_name), Identifier(schema_name), Identifier(table_name)));
  auto* lance = TryAsLanceTableEntry(entry);
  if (lance == nullptr) {
    throw NotImplementedException(
        "CREATE INDEX only supports tables backed by Lance; \"%s.%s.%s\" is not one", catalog_name,
        schema_name, table_name);
  }
  out_entry = lance;
}

}

void LanceBuildIndexStatementOptions(const case_insensitive_map_t<Value>& options,
                                     const string& index_type, LanceIndexStatementOptions& out) {
  out = {};
  out.mode = "create";
  out.train = true;

  bool has_params = false;
  bool has_passthrough = false;
  optional<bool> replace_value;
  optional<bool> train_value;
  optional<bool> enable_partition_rebalancing_value;
  optional<string> index_uuid;
  optional<string> transaction_properties;
  optional<int64_t> max_rows_per_task;
  optional<int64_t> max_rows_per_segment;
  optional<int64_t> num_indices_to_merge;
  bool enable_partition_rebalancing = false;
  optional<int64_t> max_rows_to_consolidate;
  optional<string> segments_json;
  vector<pair<string, Value>> passthrough;

  for (const auto& kv : options) {
    const auto key = FoldedOptionKey(kv.first);
    if (key == "mode") {
      auto mode = hyleon::pgwire::FoldAscii(ValueToString(kv.second, "mode"));
      if (mode != "create" && mode != "append" && mode != "merge" && mode != "retrain" &&
          mode != "consolidate") {
        throw BinderException(
            "WITH mode must be one of create, append, merge, retrain, consolidate");
      }
      out.mode = mode;
    } else if (key == "replace") {
      out.replace = ValueToBool(kv.second, "replace");
      replace_value = out.replace;
    } else if (key == "train") {
      out.train = ValueToBool(kv.second, "train");
      train_value = out.train;
    } else if (key == "index_uuid") {
      index_uuid = ValueToString(kv.second, "index_uuid");
    } else if (key == "params") {
      out.params_json = ValueToString(kv.second, "params");
      has_params = true;
    } else if (key == "transaction_properties") {
      transaction_properties = ValueToString(kv.second, "transaction_properties");
    } else if (key == "max_rows_per_task") {
      max_rows_per_task = ValueToPositiveBigInt(kv.second, "max_rows_per_task");
    } else if (key == "max_rows_per_segment") {
      max_rows_per_segment = ValueToPositiveBigInt(kv.second, "max_rows_per_segment");
    } else if (key == "num_indices_to_merge") {
      num_indices_to_merge = ValueToPositiveBigInt(kv.second, "num_indices_to_merge");
    } else if (key == "enable_partition_rebalancing") {
      enable_partition_rebalancing = ValueToBool(kv.second, "enable_partition_rebalancing");
      enable_partition_rebalancing_value = enable_partition_rebalancing;
    } else if (key == "max_rows_to_consolidate") {
      max_rows_to_consolidate = ValueToPositiveBigInt(kv.second, "max_rows_to_consolidate");
    } else if (key == "segments_to_consolidate") {
      segments_json =
          physical_ai::JsonQuotedArray(ParseUuidListValue(kv.second, "segments_to_consolidate"));
    } else {
      if (out.mode != "create" && out.mode != "append") {
        throw BinderException("WITH " + key + " is not valid for mode=" + out.mode);
      }
      passthrough.emplace_back(kv.first, kv.second);
      has_passthrough = true;
    }
  }

  std::vector<size_t> order(passthrough.size());
  for (size_t index = 0; index < order.size(); ++index) {
    order[index] = index;
  }
  std::sort(order.begin(), order.end(), [&](size_t left, size_t right) {
    return FoldedOptionKey(passthrough[left].first) < FoldedOptionKey(passthrough[right].first);
  });
  vector<pair<string, Value>> sorted;
  sorted.reserve(passthrough.size());
  for (const size_t index : order) {
    sorted.push_back(std::move(passthrough[index]));
  }
  passthrough = std::move(sorted);

  if (has_params && has_passthrough) {
    throw BinderException("WITH params cannot be combined with individual index parameters");
  }
  if (has_passthrough && out.mode != "create" && out.mode != "append") {
    throw BinderException("Index parameters are not valid for mode=" + out.mode);
  }
  if (!out.params_json.empty() && out.mode != "create" && out.mode != "append") {
    throw BinderException("WITH params is only valid for mode=create or mode=append");
  }
  if (out.mode != "create" && options.find("replace") != options.end()) {
    throw BinderException("WITH replace is only valid for mode=create");
  }
  if (out.mode != "create" && out.mode != "append") {
    if (options.find("train") != options.end()) {
      throw BinderException("WITH train is not valid for mode=" + out.mode);
    }
    if (options.find("index_uuid") != options.end()) {
      throw BinderException("WITH index_uuid is not valid for mode=" + out.mode);
    }
  }
  if (out.mode != "merge") {
    if (options.find("num_indices_to_merge") != options.end() ||
        options.find("enable_partition_rebalancing") != options.end()) {
      throw BinderException("merge options are only valid for mode=merge");
    }
  }
  if (out.mode != "consolidate") {
    if (options.find("max_rows_to_consolidate") != options.end() ||
        options.find("segments_to_consolidate") != options.end()) {
      throw BinderException("consolidate options are only valid for mode=consolidate");
    }
  }
  if (out.mode == "consolidate") {
    if (max_rows_to_consolidate.has_value() && segments_json.has_value()) {
      throw BinderException(
          "max_rows_to_consolidate and segments_to_consolidate cannot be combined");
    }
    if (max_rows_to_consolidate.has_value() &&
        (num_indices_to_merge.has_value() ||
         options.find("enable_partition_rebalancing") != options.end() ||
         max_rows_per_segment.has_value())) {
      throw BinderException(
          "max_rows_to_consolidate cannot be combined with merge or segment-size options");
    }
  }

  if (!has_params && has_passthrough) {
    string json = "{";
    bool first = true;
    for (const auto& kv : passthrough) {
      string value_json;
      AppendJsonValue(value_json, kv.second);
      physical_ai::JsonAppendObjectField(json, first, kv.first, value_json);
    }
    json += "}";
    out.params_json = json;
  }

  (void)index_type;

  string opts = "{";
  bool first_option = true;
  physical_ai::JsonAppendObjectField(opts, first_option, "mode", physical_ai::JsonQuote(out.mode));
  if (replace_value.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "replace",
                                       string(hyleon::pgwire::BoolText(*replace_value)));
  }
  if (train_value.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "train",
                                       string(hyleon::pgwire::BoolText(*train_value)));
  }
  if (index_uuid.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "index_uuid",
                                       physical_ai::JsonQuote(*index_uuid));
  }
  if (transaction_properties.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "transaction_properties",
                                       physical_ai::JsonQuote(*transaction_properties));
  }
  if (max_rows_per_task.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "max_rows_per_task", *max_rows_per_task);
  }
  if (max_rows_per_segment.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "max_rows_per_segment",
                                       *max_rows_per_segment);
  }
  if (num_indices_to_merge.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "num_indices_to_merge",
                                       *num_indices_to_merge);
  }
  if (enable_partition_rebalancing_value.has_value()) {
    physical_ai::JsonAppendObjectField(
        opts, first_option, "enable_partition_rebalancing",
        string(hyleon::pgwire::BoolText(*enable_partition_rebalancing_value)));
  }
  if (max_rows_to_consolidate.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "max_rows_to_consolidate",
                                       *max_rows_to_consolidate);
  }
  if (segments_json.has_value()) {
    physical_ai::JsonAppendObjectField(opts, first_option, "segments_to_consolidate",
                                       *segments_json);
  }
  opts.push_back('}');
  out.options_json = opts;
}

namespace {

struct LanceIndexApplyBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string index_name;
  string column;
  string index_type;
  string params_json;
  string options_json;
  string mode;
  bool replace = false;
  bool if_not_exists = false;
  bool has_fragment_filter = false;
  bool no_op = false;
  bool had_existing = false;
  bool is_replace = false;
  int64_t table_id = 0;
  int64_t index_id = 0;
  int64_t index_version = 0;
  string table_text;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    auto copy = make_uniq<LanceIndexApplyBindData>();
    copy->catalog = catalog;
    copy->schema = schema;
    copy->table = table;
    copy->index_name = index_name;
    copy->column = column;
    copy->index_type = index_type;
    copy->params_json = params_json;
    copy->options_json = options_json;
    copy->mode = mode;
    copy->replace = replace;
    copy->if_not_exists = if_not_exists;
    copy->has_fragment_filter = has_fragment_filter;
    copy->no_op = no_op;
    copy->had_existing = had_existing;
    copy->is_replace = is_replace;
    copy->table_id = table_id;
    copy->index_id = index_id;
    copy->index_version = index_version;
    copy->table_text = table_text;
    return copy;
  }

  [[nodiscard]] bool Equals(const FunctionData& other_p) const override {
    const auto& other = other_p.Cast<LanceIndexApplyBindData>();
    return catalog == other.catalog && schema == other.schema && table == other.table &&
           index_name == other.index_name && column == other.column &&
           index_type == other.index_type && params_json == other.params_json &&
           options_json == other.options_json && mode == other.mode && replace == other.replace &&
           if_not_exists == other.if_not_exists &&
           has_fragment_filter == other.has_fragment_filter && no_op == other.no_op;
  }
};

struct LanceIndexApplyState final : public GlobalTableFunctionState {
  vector<uint64_t> fragment_ids;
  bool executed = false;
  string mode;
  string target;
  string metrics;

  [[nodiscard]] idx_t MaxThreads() const override {
    return 1;
  }
};

unique_ptr<LanceIndexApplyBindData> BindLanceIndexApply(ClientContext& context,
                                                        const vector<Value>& scalars,
                                                        vector<LogicalType>& return_types,
                                                        vector<Identifier>& names) {
  if (scalars.size() != 12) {
    throw BinderException("CREATE INDEX plan requires 12 scalar inputs");
  }
  auto arg = [&](idx_t idx) -> const Value& {
    if (scalars[idx].IsNull()) {
      throw BinderException("CREATE INDEX plan input %llu cannot be NULL",
                            static_cast<uint64_t>(idx));
    }
    return scalars[idx];
  };
  auto catalog = arg(0).GetValue<string>();
  auto schema = arg(1).GetValue<string>();
  auto table = arg(2).GetValue<string>();
  auto index_name = arg(3).GetValue<string>();
  auto column = arg(4).GetValue<string>();
  auto index_type = arg(5).GetValue<string>();
  auto params_json = arg(6).GetValue<string>();
  auto options_json = arg(7).GetValue<string>();
  auto mode = hyleon::pgwire::FoldAscii(arg(8).GetValue<string>());
  auto replace = arg(9).DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
  auto if_not_exists = arg(10).DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
  auto has_fragment_filter = arg(11).DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();

  if (!MetadataStoreConfigured(context)) {
    throw CatalogException("CREATE INDEX requires the metadata store to be configured");
  }
  auto& store = GetMetadataStore(context);
  const auto snapshot_tsn = LanceEnsureRegistrySnapshot(context, store);
  IndexInfo existing;
  const bool has_existing = snapshot_tsn > 0
                                ? store.GetIndexAtSnapshot(index_name, snapshot_tsn, existing)
                                : store.GetIndex(index_name, existing);

  const bool has_target = !catalog.empty() || !schema.empty() || !table.empty();
  if (!has_target) {
    if (!has_existing) {
      ThrowLanceIndexMissing(index_name);
    }
    hyleon::metadata::ResolvedTableEntry resolved;
    if (!hyleon::metadata::ResolveTableById(store, existing.table_id, resolved)) {
      ThrowLanceIndexMissing(index_name);
    }
    catalog = resolved.catalog.name;
    schema = resolved.schema.name;
    table = resolved.table.name;
  }
  if (catalog.empty() || schema.empty() || table.empty()) {
    throw BinderException("CREATE INDEX requires ON <table>");
  }

  LanceTableEntry* lance_entry = nullptr;
  ResolveTargetTable(context, catalog, schema, table, lance_entry);
  lance_entry->CheckCatalogWritable("CREATE INDEX");
  hyleon::metadata::ResolvedTableEntry resolved;
  if (!hyleon::metadata::ResolveCatalogTable(store, catalog, schema, table, resolved)) {
    throw NotImplementedException(
        "Cannot create an index on %s.%s.%s: indexes are catalog objects, so the table has to be "
        "registered in a catalog created by CREATE DATABASE",
        catalog, schema, table);
  }
  const CatalogInfo catalog_row = resolved.catalog;
  const SchemaInfo schema_row = resolved.schema;
  const TableInfo table_row = resolved.table;
  RequireLanceTableOwner(context, table_row.id, catalog, schema, table, "CREATE INDEX");
  if (has_existing && existing.table_id != table_row.id) {
    ThrowLanceIndexExists(index_name);
  }

  if (!index_type.empty()) {
    index_type = NormalizeLanceIndexType(index_type);
  }
  if (mode == "create") {
    if (column.empty()) {
      throw BinderException("CREATE INDEX requires a column");
    }
    if (index_type.empty()) {
      index_type = "BTREE";
    }
  }

  bool no_op = false;
  bool is_replace = false;
  if (has_existing) {
    const auto existing_columns = physical_ai::DecodeIndexColumnsJson(existing.columns_json);
    if (mode == "create") {
      if (replace) {
        is_replace = true;
      } else if (if_not_exists) {
        no_op = true;
      } else {
        ThrowLanceIndexExists(index_name);
      }
    } else if (mode == "append") {
      if (!column.empty() && column != existing_columns) {
        throw BinderException("Index \"%s\" is on column %s, not %s", index_name, existing_columns,
                              column);
      }
      if (column.empty()) {
        column = existing_columns;
      }
      if (!index_type.empty() &&
          NormalizeLanceIndexType(index_type) != NormalizeLanceIndexType(existing.index_type)) {
        throw BinderException("Index \"%s\" has type %s, not %s", index_name, existing.index_type,
                              index_type);
      }
      if (index_type.empty()) {
        index_type = existing.index_type;
      }
      if (!params_json.empty() &&
          IndexDetailsJsonLocal(params_json) !=
              (existing.details_json.empty() ? string("{}") : existing.details_json)) {
        throw BinderException("Index \"%s\" already exists with different parameters", index_name);
      }
      if (params_json.empty()) {
        params_json = existing.params_json;
      }
    } else {
      if (!column.empty() && column != existing_columns) {
        throw BinderException("Index \"%s\" is on column %s, not %s", index_name, existing_columns,
                              column);
      }
      if (!index_type.empty() &&
          NormalizeLanceIndexType(index_type) != NormalizeLanceIndexType(existing.index_type)) {
        throw BinderException("Index \"%s\" has type %s, not %s", index_name, existing.index_type,
                              index_type);
      }
      column = existing_columns;
      index_type = existing.index_type;
      params_json = existing.params_json;
    }
  } else {
    if (mode == "create" || mode == "append") {
      if (column.empty()) {
        throw BinderException("CREATE INDEX requires ON <table> and a column");
      }
      if (index_type.empty()) {
        index_type = "BTREE";
      }
    } else {
      ThrowLanceIndexMissing(index_name);
    }
  }
  if (mode == "retrain" || mode == "consolidate") {
    const auto is_vector = index_type.starts_with("IVF_") || index_type.find("IVF") != string::npos;
    if (!is_vector) {
      throw BinderException("mode=%s only applies to vector indexes, not %s", mode, index_type);
    }
  }

  return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
  names = {Identifier("Mode"), Identifier("Target"), Identifier("MetricsJSON")};
  auto result = make_uniq<LanceIndexApplyBindData>();
  result->catalog = std::move(catalog);
  result->schema = std::move(schema);
  result->table = std::move(table);
  result->index_name = std::move(index_name);
  result->column = std::move(column);
  result->index_type = std::move(index_type);
  result->params_json = std::move(params_json);
  result->options_json = std::move(options_json);
  result->mode = std::move(mode);
  result->replace = replace;
  result->if_not_exists = if_not_exists;
  result->has_fragment_filter = has_fragment_filter;
  result->no_op = no_op;
  result->had_existing = has_existing;
  result->is_replace = is_replace;
  if (result->if_not_exists && result->options_json.size() >= 2 &&
      result->options_json.back() == '}') {
    result->options_json.insert(result->options_json.size() - 1, ",\"if_not_exists\":true");
  }
  result->table_id = table_row.id;
  if (has_existing) {
    result->index_id = existing.id;
    result->index_version = existing.version;
  }
  result->table_text = result->catalog + "." + result->schema + "." + result->table;
  if (result->has_fragment_filter && !result->no_op) {
    CheckLanceStatementIsAutoCommit(context);
    LanceTableEntry* flush_table = nullptr;
    ResolveTargetTable(context, result->catalog, result->schema, result->table, flush_table);
    string display_uri;
    auto* flush_store = flush_table->RegistryStore();
    auto alter = LanceBeginTrackedTableAlter(context, *flush_table);
    LanceInvalidateDatasetCacheForTable(context, *flush_table);
    auto dataset = LanceOpenTableDataset(context, *flush_table, display_uri, false);
    LanceCompactMemWalBeforeIndex(dataset.Handle(), !context.transaction.IsAutoCommit());
    alter.Finish(context, flush_table->DatasetUri());
    LanceSyncTableIndexMetadata(context, *flush_table, display_uri, dataset.Handle());
    if (alter.tracked) {
      LanceRefreshAutoCommitSnapshot(context, flush_table->catalog, *flush_store);
    }
  }
  return result;
}

unique_ptr<GlobalTableFunctionState> LanceIndexApplyInitGlobal(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<LanceIndexApplyState>();
}

OperatorResultType LanceIndexApplyInOut([[maybe_unused]] ExecutionContext& context,
                                        TableFunctionInput& data, DataChunk& input,
                                        DataChunk& output) {
  const auto& bind_data = data.bind_data->Cast<LanceIndexApplyBindData>();
  auto& state = data.global_state->Cast<LanceIndexApplyState>();
  if (!bind_data.has_fragment_filter) {
    output.SetChildCardinality(0);
    return OperatorResultType::NEED_MORE_INPUT;
  }
  for (idx_t row = 0; row < input.size(); row++) {
    const auto value = input.GetValue(0, row);
    if (value.IsNull()) {
      throw InvalidInputException("fragment query returned NULL fragment_id");
    }
    const auto fragment = value.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
    if (fragment == std::numeric_limits<int64_t>::min()) {
      continue;
    }
    if (fragment < 0 || static_cast<uint64_t>(fragment) >
                            static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
      throw InvalidInputException("fragment_id is outside the supported range: %lld", fragment);
    }
    state.fragment_ids.push_back(static_cast<uint64_t>(fragment));
  }
  output.SetChildCardinality(0);
  return OperatorResultType::NEED_MORE_INPUT;
}

void ExecuteIndexApply(ClientContext& context, const LanceIndexApplyBindData& bind_data,
                       const vector<uint64_t>& fragment_ids, string& out_mode, string& out_target,
                       string& out_metrics) {
  out_mode = bind_data.mode;
  auto& store = GetMetadataStore(context);
  hyleon::metadata::ResolvedTableEntry resolved_table;
  if (!hyleon::metadata::ResolveCatalogTable(store, bind_data.catalog, bind_data.schema,
                                             bind_data.table, resolved_table)) {
    throw CatalogException("Table \"%s\" is not registered", bind_data.table_text);
  }
  const CatalogInfo catalog_row = resolved_table.catalog;
  const SchemaInfo schema_row = resolved_table.schema;
  const TableInfo table_row = resolved_table.table;
  LanceTableEntry* table = nullptr;
  ResolveTargetTable(context, bind_data.catalog, bind_data.schema, bind_data.table, table);
  table->CheckCatalogWritable("CREATE INDEX");
  RequireLanceTableOwner(context, table_row.id, bind_data.catalog, bind_data.schema,
                         bind_data.table, "CREATE INDEX");

  const auto snapshot_tsn = LanceEnsureTransactionSnapshot(context, table->catalog, store);
  const string dataset_path = table->DatasetUri();
  auto& table_catalog = table->catalog;
  auto alter = LanceBeginTrackedTableAlter(context, *table);

  string display_uri;
  LanceInvalidateDatasetCacheForTable(context, *table);
  auto dataset = LanceOpenTableDataset(context, *table, display_uri, false);
  out_target = display_uri;

  const bool explicit_empty = bind_data.has_fragment_filter && fragment_ids.empty();
  if (!bind_data.no_op && !explicit_empty) {
    LanceCompactMemWalBeforeIndex(dataset.Handle(), !context.transaction.IsAutoCommit());
  }
  if (explicit_empty) {
    IndexInfo existing;
    const bool exists = snapshot_tsn > 0
                            ? store.GetIndexAtSnapshot(bind_data.index_name, snapshot_tsn, existing)
                            : store.GetIndex(bind_data.index_name, existing);
    if (!exists) {
      throw InvalidInputException(
          "CREATE INDEX mode=append selected no fragments for new index \"%s\"",
          bind_data.index_name);
    }
  }

  static const uint64_t empty_fragment = 0;
  const uint64_t* ids_ptr = nullptr;
  size_t ids_len = 0;
  if (bind_data.has_fragment_filter) {
    ids_ptr = fragment_ids.empty() ? &empty_fragment : fragment_ids.data();
    ids_len = fragment_ids.size();
  }
  const char* const column_ptr = bind_data.column.empty() ? nullptr : bind_data.column.c_str();
  const char* const type_ptr =
      bind_data.index_type.empty() ? nullptr : bind_data.index_type.c_str();
  const char* const params_ptr =
      bind_data.params_json.empty() ? nullptr : bind_data.params_json.c_str();
  const char* const options_ptr =
      bind_data.options_json.empty() ? nullptr : bind_data.options_json.c_str();
  char* metrics_ptr = nullptr;
  const auto rc = lance_dataset_apply_index_change(dataset.Handle(), bind_data.index_name.c_str(),
                                                   column_ptr, type_ptr, params_ptr, options_ptr,
                                                   ids_ptr, ids_len, &metrics_ptr);
  if (rc != 0) {
    const auto error = LanceFormatErrorSuffix();
    if (error.find("conflict") != string::npos || error.find("Conflict") != string::npos ||
        error.find("retry") != string::npos || error.find("Retry") != string::npos) {
      throw SerializationException("Index \"%s\" changed concurrently: retry CREATE INDEX%s",
                                   bind_data.index_name, error);
    }
    throw IOException("Failed to apply Lance index change" + error);
  }
  out_metrics = "{}";
  if (metrics_ptr != nullptr) {
    out_metrics = LanceTakeFfiString(metrics_ptr);
  }
  dataset = LanceDatasetHandle();
  LanceInvalidateDatasetCacheForTable(context, *table);
  alter.Finish(context, dataset_path);

  if ((bind_data.mode == "create" && bind_data.is_replace) ||
      (!bind_data.had_existing && (bind_data.mode == "create" || bind_data.mode == "append"))) {
    IndexInfo existing_index;
    const bool exists = snapshot_tsn > 0 ? store.GetIndexAtSnapshot(bind_data.index_name,
                                                                    snapshot_tsn, existing_index)
                                         : store.GetIndex(bind_data.index_name, existing_index);
    if (!exists || bind_data.is_replace) {
      LanceRecordDdlCreateIndex(context, table_catalog, store, table_row.id, bind_data.index_name,
                                bind_data.index_type, IndexColumnsJsonOne(bind_data.column),
                                bind_data.params_json, IndexDetailsJsonLocal(bind_data.params_json),
                                exists);
    }
  }

  auto refreshed = LanceOpenTableDataset(context, *table, display_uri);
  hyleon::metadata::ResolvedTableEntry refreshed_row;
  const auto resolved = hyleon::metadata::ResolveCatalogTable(
      store, bind_data.catalog, bind_data.schema, bind_data.table, refreshed_row);
  if (resolved && refreshed.Handle() != nullptr) {
    LanceSyncTableIndexMetadataRow(context, refreshed_row.table, refreshed.Handle());
  }
  LanceMarkIndexMetadataChanged(context, table_catalog);
  out_mode = bind_data.mode;
  (void)table_row;
}

OperatorFinalizeResultType LanceIndexApplyFinal(ExecutionContext& context, TableFunctionInput& data,
                                                DataChunk& output) {
  auto& state = data.global_state->Cast<LanceIndexApplyState>();
  if (state.executed) {
    output.SetChildCardinality(0);
    return OperatorFinalizeResultType::FINISHED;
  }
  state.executed = true;
  const auto& bind_data = data.bind_data->Cast<LanceIndexApplyBindData>();
  if (state.fragment_ids.size() > 1) {
    vector<uint64_t> sorted = state.fragment_ids;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    state.fragment_ids = std::move(sorted);
  }
  ExecuteIndexApply(context.client, bind_data, state.fragment_ids, state.mode, state.target,
                    state.metrics);
  output.data[0].Append(Value(state.mode));
  output.data[1].Append(Value(state.target));
  output.data[2].Append(Value(state.metrics));
  output.SetChildCardinality(1);
  return OperatorFinalizeResultType::FINISHED;
}

}

TableFunction LanceIndexApplyTableFunction() {
  auto function = TableFunction(
      "__lance_apply_index_change",
      {LogicalType::TABLE, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN,
       LogicalType::BOOLEAN},
      nullptr, nullptr, LanceIndexApplyInitGlobal);
  function.in_out_function = LanceIndexApplyInOut;
  function.in_out_function_final = LanceIndexApplyFinal;
  function.projection_pushdown = false;
  function.parallelism = TableFunctionParallelism::FORCE_SINGLE_THREADED;
  return function;
}

namespace {

// DuckDB's extension-statement binder casts the planned operator to LogicalGet. Bind the
// fragment query into a LogicalGet over an unregistered in-out function: the function object is
// never added to the catalog, so callers cannot discover or call it by SQL name.
unique_ptr<LogicalOperator> LanceIndexCreatePlanBindOperator(ClientContext& context,
                                                             TableFunctionBindInput& input,
                                                             TableIndex bind_index,
                                                             vector<Identifier>& return_names) {
  auto* info = input.info ? dynamic_cast<LanceIndexPlanInfo*>(input.info.get()) : nullptr;
  unique_ptr<SelectStatement> statement;
  if (info != nullptr && info->fragment_query) {
    auto copied = unique_ptr_cast<SQLStatement, SelectStatement>(info->fragment_query->Copy());
    auto combined = make_uniq<SetOperationNode>();
    combined->setop_type = SetOperationType::UNION;
    combined->setop_all = true;
    combined->children.push_back(std::move(copied->node));
    auto sentinel = make_uniq<SelectNode>();
    sentinel->from_table = make_uniq<EmptyTableRef>();
    sentinel->select_list.push_back(
        ConstantExpression::Integer(std::numeric_limits<int64_t>::min()));
    combined->children.push_back(std::move(sentinel));
    copied->node = std::move(combined);
    statement = std::move(copied);
  } else {
    Parser parser(context);
    parser.ParseQuery("SELECT CAST(NULL AS BIGINT)");
    if (parser.statements.size() != 1) {
      throw InternalException("could not build empty fragment subquery");
    }
    statement = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0]));
  }

  vector<LogicalType> return_types;
  auto bind_data = BindLanceIndexApply(context, input.inputs, return_types, return_names);
  auto binder = Binder::CreateBinder(context, input.binder.get());
  auto child = binder->Bind(*statement->node);
  if (child.types.size() != 1 || !child.types[0].IsIntegral()) {
    throw BinderException("FROM clause must return exactly one integer fragment_id column");
  }
  auto function = LanceIndexApplyTableFunction();
  auto get = make_uniq<LogicalGet>(bind_index, BoundTableFunction(function), std::move(bind_data),
                                   std::move(return_types), return_names);
  get->parameters = input.inputs;
  get->named_parameters = input.named_parameters;
  get->input_table_types = child.types;
  get->input_table_names = child.names;
  for (idx_t i = 0; i < get->returned_types.size(); i++) {
    get->AddColumnId(i);
  }
  get->children.push_back(std::move(child.plan));
  return get;
}

}

TableFunction LanceIndexCreatePlanTableFunction() {
  auto function = TableFunction(
      "__lance_create_index_plan",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BOOLEAN},
      nullptr, nullptr);
  function.bind_operator = LanceIndexCreatePlanBindOperator;
  return function;
}

}
