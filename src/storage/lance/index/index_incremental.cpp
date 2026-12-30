#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/hyleon/extension/integer_value.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/common/text/whitespace.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>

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
using namespace ::hyleon::common::json;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::index {

string NormalizeLanceIndexType(const string& index_type) {
  string value =
      ::hyleon::common::text::UnfoldAscii(::hyleon::common::text::TrimSpaceCopy(index_type));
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
string FoldedOptionKey(const string& key) {
  return ::hyleon::common::text::FoldAscii(::hyleon::common::text::TrimSpaceCopy(key));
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
  const auto signed_value = duckdb::hyleon::extension::TryReadIntegerValue(value);
  if (signed_value) {
    return *signed_value != 0;
  }
  const auto unsigned_value = duckdb::hyleon::extension::TryReadUnsignedIntegerValue(value);
  if (unsigned_value) {
    return *unsigned_value != 0;
  }
  if (value.type().id() == LogicalTypeId::VARCHAR) {
    const auto parsed = ::hyleon::common::text::ParseBoolTextOption(value.GetValue<string>());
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
      json += ::hyleon::common::text::BoolText(value.GetValue<bool>());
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
      json += ::hyleon::common::json::JsonQuote(value.GetValue<string>());
      return;
    default:
      json += ::hyleon::common::json::JsonQuote(value.ToString());
      return;
  }
}

vector<string> ParseUuidListValue(const Value& value, const string& key) {
  vector<string> out;
  RequireLanceIndexOptionValue(value, key);
  if (value.type().id() == LogicalTypeId::VARCHAR) {
    auto text = ::hyleon::common::text::TrimSpaceCopy(value.GetValue<string>());
    if (!text.empty() && text.front() == '[') {
      text = text.substr(1, text.size() >= 2 ? text.size() - 2 : 0);
    }
    size_t start = 0;
    while (start <= text.size()) {
      auto comma = text.find(',', start);
      auto part = ::hyleon::common::text::TrimSpaceCopy(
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
      auto mode = ::hyleon::common::text::FoldAscii(ValueToString(kv.second, "mode"));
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
      segments_json = ::hyleon::common::json::JsonQuotedArray(
          ParseUuidListValue(kv.second, "segments_to_consolidate"));
    } else {
      if (out.mode != "create" && out.mode != "append") {
        throw BinderException("WITH " + key + " is not valid for mode=" + out.mode);
      }
      passthrough.emplace_back(kv.first, kv.second);
      has_passthrough = true;
    }
  }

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
      ::hyleon::common::json::JsonAppendObjectField(json, first, kv.first, value_json);
    }
    json += "}";
    out.params_json = json;
  }

  (void)index_type;

  string opts = "{";
  bool first_option = true;
  ::hyleon::common::json::JsonAppendObjectField(opts, first_option, "mode",
                                                ::hyleon::common::json::JsonQuote(out.mode));
  if (replace_value.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(
        opts, first_option, "replace", string(::hyleon::common::text::BoolText(*replace_value)));
  }
  if (train_value.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(
        opts, first_option, "train", string(::hyleon::common::text::BoolText(*train_value)));
  }
  if (index_uuid.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(opts, first_option, "index_uuid",
                                                  ::hyleon::common::json::JsonQuote(*index_uuid));
  }
  if (transaction_properties.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(
        opts, first_option, "transaction_properties",
        ::hyleon::common::json::JsonQuote(*transaction_properties));
  }
  if (max_rows_per_task.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(opts, first_option, "max_rows_per_task",
                                                  *max_rows_per_task);
  }
  if (max_rows_per_segment.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(opts, first_option, "max_rows_per_segment",
                                                  *max_rows_per_segment);
  }
  if (num_indices_to_merge.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(opts, first_option, "num_indices_to_merge",
                                                  *num_indices_to_merge);
  }
  if (enable_partition_rebalancing_value.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(
        opts, first_option, "enable_partition_rebalancing",
        string(::hyleon::common::text::BoolText(*enable_partition_rebalancing_value)));
  }
  if (max_rows_to_consolidate.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(opts, first_option, "max_rows_to_consolidate",
                                                  *max_rows_to_consolidate);
  }
  if (segments_json.has_value()) {
    ::hyleon::common::json::JsonAppendObjectField(opts, first_option, "segments_to_consolidate",
                                                  *segments_json);
  }
  opts.push_back('}');
  out.options_json = opts;
}

}
