#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/table_filter.hpp"

#include "duckdb/hyleon/extension/named_arguments.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/operators/lance/filter_ir.hpp"
#include "duckdb/hyleon/operators/lance/pushdown_guard.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/index/search_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/resolver.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/common/text/ascii_case.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::operators::lance {}
using namespace duckdb::hyleon::operators::lance;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::index {

namespace {
struct LanceSearchKeywordSpec {
  uint32_t keyword;
  const char* name;
  LogicalType type;
};

const vector<LanceSearchKeywordSpec>& LanceSearchKeywordSpecs() {
  static const vector<LanceSearchKeywordSpec> specs = {
      {kLanceSearchKeywordK, "k", LogicalType::BIGINT},
      {kLanceSearchKeywordNprobes, "nprobes", LogicalType::BIGINT},
      {kLanceSearchKeywordRefineFactor, "refine_factor", LogicalType::BIGINT},
      {kLanceSearchKeywordPrefilter, "prefilter", LogicalType::BOOLEAN},
      {kLanceSearchKeywordUseIndex, "use_index", LogicalType::BOOLEAN},
      {kLanceSearchKeywordExplainVerbose, "explain_verbose", LogicalType::BOOLEAN},
      {kLanceSearchKeywordFilter, "filter", LogicalType::VARCHAR},
      {kLanceSearchKeywordAlpha, "alpha", LogicalType::FLOAT},
      {kLanceSearchKeywordOversampleFactor, "oversample_factor", LogicalType::INTEGER},
  };
  return specs;
}

void ReadPositiveSearchCount(const TableFunctionBindInput& input, const string& function_name,
                             const string& name, uint64_t& out) {
  if (duckdb::hyleon::extension::NamedArgument(input, name.c_str()) == nullptr) {
    return;
  }
  const auto value = duckdb::hyleon::extension::IntegerArgument(input, name.c_str(), 0);
  if (value <= 0) {
    throw InvalidInputException(function_name + " requires " + name + " > 0");
  }
  out = NumericCast<uint64_t>(value);
}
}

bool TryLanceExplainKnn(void* dataset, const LanceKnnExplainRequest& request,
                        LanceKnnExplainOutput& out) {
  out = {};
  if (dataset == nullptr) {
    out.error = "dataset is null";
    return false;
  }
  if (request.query->empty()) {
    out.error = "query is empty";
    return false;
  }

  const uint8_t* filter_ptr = nullptr;
  idx_t filter_len = 0;
  if ((request.filter_ir != nullptr) && !request.filter_ir->empty()) {
    filter_ptr = const_data_ptr_cast(request.filter_ir->data());
    filter_len = NumericCast<idx_t>(request.filter_ir->size());
  }

  const auto* plan_ptr = lance_explain_knn_scan_ir(
      dataset, request.vector_column->c_str(), request.query->data(), request.query->size(),
      request.k, request.nprobes, request.refine_factor, filter_ptr,
      NumericCast<size_t>(filter_len), request.prefilter ? 1 : 0, request.use_index ? 1 : 0,
      request.verbose ? 1 : 0);
  if (plan_ptr == nullptr) {
    out.error = LanceErrorRawText(LanceConsumeLastError());
    return false;
  }

  out.plan = LanceTakeFfiString(plan_ptr);
  return true;
}

shared_ptr<LanceDatasetCacheEntry> OpenSearchDatasetEntry(ClientContext& context,
                                                          const Value& input,
                                                          const string& function_name,
                                                          string& out_display_uri,
                                                          bool* out_cache_hit) {
  out_display_uri = ResolveLanceDatasetUri(context, input, function_name);
  auto input_str = input.GetValue<string>();
  if (auto* table = TryResolveLanceTableEntry(context, input_str)) {
    if (::hyleon::common::text::EqualFold(out_display_uri, table->DatasetUri())) {
      return LanceGetOrOpenDatasetEntryForTable(context, *table, out_display_uri, out_cache_hit);
    }
  }

  auto entry = LanceGetOrOpenDatasetEntry(context, out_display_uri, out_cache_hit);
  if (entry) {
    out_display_uri = entry->DisplayUri();
  }
  return entry;
}

vector<float> ParseQueryVector(const Value& value, const string& function_name) {
  if (value.IsNull()) {
    throw InvalidInputException(function_name + " requires a non-null query vector");
  }
  if (value.type().id() != LogicalTypeId::LIST && value.type().id() != LogicalTypeId::ARRAY) {
    throw InvalidInputException(function_name + " requires query vector to be a LIST or ARRAY");
  }
  vector<Value> children;
  if (value.type().id() == LogicalTypeId::LIST) {
    children = ListValue::GetChildren(value);
  } else {
    children = ArrayValue::GetChildren(value);
  }
  if (children.empty()) {
    throw InvalidInputException(function_name + " requires a non-empty query vector");
  }

  auto cast_f32 = [&function_name](double v) {
    if (!std::isfinite(v)) {
      throw InvalidInputException(function_name + " query vector contains non-finite value");
    }
    auto max_v = static_cast<double>(std::numeric_limits<float>::max());
    if (v > max_v || v < -max_v) {
      throw InvalidInputException(function_name + " query vector value is out of float32 range");
    }
    return static_cast<float>(v);
  };

  vector<float> out;
  out.reserve(children.size());
  for (auto& child : children) {
    if (child.IsNull()) {
      throw InvalidInputException(function_name + " query vector contains NULL");
    }
    switch (child.type().id()) {
      case LogicalTypeId::FLOAT:
        out.push_back(cast_f32(child.GetValue<float>()));
        break;
      case LogicalTypeId::DOUBLE:
        out.push_back(cast_f32(child.GetValue<double>()));
        break;
      case LogicalTypeId::TINYINT:
      case LogicalTypeId::SMALLINT:
      case LogicalTypeId::INTEGER:
      case LogicalTypeId::BIGINT:
        out.push_back(cast_f32(static_cast<double>(child.GetValue<int64_t>())));
        break;
      case LogicalTypeId::UTINYINT:
      case LogicalTypeId::USMALLINT:
      case LogicalTypeId::UINTEGER:
      case LogicalTypeId::UBIGINT:
        out.push_back(cast_f32(static_cast<double>(child.GetValue<uint64_t>())));
        break;
      default:
        try {
          auto dbl = child.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
          out.push_back(cast_f32(dbl));
        } catch (std::exception& ex) {
          HyleonRethrowIfFatal(ex, ::hyleon::common::failure::FailureGranularity::Row);
          throw InvalidInputException(function_name + " query vector elements must be numeric");
        }
    }
  }
  return out;
}

void AddLanceSearchKeywordParameters(TableFunction& fun, uint32_t keywords) {
  for (const auto& spec : LanceSearchKeywordSpecs()) {
    if ((keywords & spec.keyword) != 0) {
      AddLanceKeywordParameter(fun.GetSignature(), spec.name, spec.type);
    }
  }
}

LanceSearchOptions ParseLanceSearchOptions(const TableFunctionBindInput& input,
                                           const string& function_name) {
  LanceSearchOptions options;

  ReadPositiveSearchCount(input, function_name, "k", options.k);
  ReadPositiveSearchCount(input, function_name, "nprobes", options.nprobes);
  ReadPositiveSearchCount(input, function_name, "refine_factor", options.refine_factor);

  options.prefilter =
      duckdb::hyleon::extension::BooleanArgument(input, "prefilter", options.prefilter);
  options.use_index =
      duckdb::hyleon::extension::BooleanArgument(input, "use_index", options.use_index);

  if (duckdb::hyleon::extension::NamedArgument(input, "alpha") != nullptr) {
    const auto alpha =
        static_cast<float>(duckdb::hyleon::extension::DoubleArgument(input, "alpha", 0));
    if (!std::isfinite(alpha) || alpha < 0.0F || alpha > 1.0F) {
      throw InvalidInputException(function_name + " requires alpha to be finite and within [0, 1]");
    }
    options.alpha = alpha;
  }

  if (duckdb::hyleon::extension::NamedArgument(input, "oversample_factor") != nullptr) {
    const auto oversample =
        duckdb::hyleon::extension::IntegerArgument(input, "oversample_factor", 0);
    if (oversample < 1) {
      throw InvalidInputException(function_name + " requires oversample_factor >= 1");
    }
    options.oversample_factor = NumericCast<uint32_t>(oversample);
  }

  return options;
}

LanceTableEntry* TryResolveNamespaceBackedSearchTable(ClientContext& context, const Value& input) {
  auto input_str = input.GetValue<string>();
  auto* table = TryResolveLanceTableEntry(context, input_str);
  if ((table == nullptr) || !table->IsNamespaceBacked()) {
    return nullptr;
  }
  return table;
}

string RequireNamespaceSearchColumn(const LanceTableEntry& table, const string& column,
                                    const string& function_name, const string& argument_name) {
  for (const auto& col : table.GetColumns().Physical()) {
    if (col.Name() == column) {
      return col.Name().GetIdentifierName();
    }
  }
  throw InvalidInputException(function_name + " requires " + argument_name +
                              " to name an existing column on " +
                              "namespace-backed table: " + column);
}

void RequireFixedSizeVectorSearchColumn(const LanceTableEntry& table, const string& column) {
  for (const auto& col : table.GetColumns().Physical()) {
    if (col.Name() != column) {
      continue;
    }
    const auto& type = col.Type();
    if (type.id() == LogicalTypeId::ARRAY) {
      return;
    }
    const string description = type.id() == LogicalTypeId::LIST
                                   ? "a variable-length list (" + type.ToString() + ")"
                                   : "a plain " + type.ToString() + " column";
    string message = "vector column '";
    message.append(column);
    message.append("' is ");
    message.append(description);
    message.append(
        "; KNN search requires a fixed-size vector column (Arrow FixedSizeList): declare it as "
        "FLOAT[N] or DOUBLE[N], for example CREATE TABLE t (");
    message.append(column);
    message.append(
        " FLOAT[512]); a variable-length list column is stored as a plain list and cannot be "
        "searched");
    throw InvalidInputException(message);
  }
}

void PopulateNamespaceSearchSchema(ClientContext& context, const LanceTableEntry& table,
                                   const string& metric_name, ArrowSchemaWrapper& schema_root,
                                   ArrowTableSchema& arrow_table,
                                   LanceNamespaceSearchSchemaOutput output) {
  vector<string> field_names;
  vector<LogicalType> field_types;
  field_names.reserve(table.GetColumns().PhysicalColumnCount() + 1);
  field_types.reserve(table.GetColumns().PhysicalColumnCount() + 1);
  for (const auto& col : table.GetColumns().Physical()) {
    field_names.push_back(col.Name().GetIdentifierName());
    field_types.push_back(col.Type());
  }
  field_names.push_back(metric_name);
  field_types.push_back(LogicalType::FLOAT);

  memset(&schema_root.arrow_schema, 0, sizeof(schema_root.arrow_schema));
  auto props = LanceStorageClientProperties(context.GetClientProperties());
  ArrowConverter::ToArrowSchema(&schema_root.arrow_schema, field_types, field_names, props);
  LanceCoerceArrowSchemaForDuckDB(schema_root.arrow_schema);
  ArrowTableFunction::PopulateArrowTableSchema(context, arrow_table, schema_root.arrow_schema);
  *output.result_names = arrow_table.GetNames();
  *output.result_types = arrow_table.GetTypes();
  LanceAssignNames(*output.names, *output.result_names);
  *output.return_types = *output.result_types;
}

void FillNamespaceSearchConfig(ClientContext& context, const LanceNamespaceTableConfig& cfg,
                               uint64_t k, bool prefilter, const string& filter,
                               const vector<string>& columns,
                               LanceNamespaceSearchConfigState& state) {
  auto& out_config = state.config;
  out_config.table_id = cfg.table_id.c_str();
  out_config.k = k;
  out_config.prefilter = prefilter ? 1 : 0;
  out_config.filter = filter.empty() ? nullptr : filter.c_str();

  state.column_ptrs = LanceStringPointerArray(columns);
  out_config.columns = state.column_ptrs.empty() ? nullptr : state.column_ptrs.data();
  out_config.columns_len = state.column_ptrs.size();

  if (cfg.IsDirectory()) {
    out_config.namespace_kind = LanceNamespaceKindDirectory;
    out_config.root = cfg.root.c_str();
    BuildStorageOptionPointerArrays(cfg.option_keys, cfg.option_values, state.option_key_ptrs,
                                    state.option_value_ptrs);
    out_config.option_keys = state.option_key_ptrs.empty() ? nullptr : state.option_key_ptrs.data();
    out_config.option_values =
        state.option_value_ptrs.empty() ? nullptr : state.option_value_ptrs.data();
    out_config.options_len = state.option_key_ptrs.size();
    return;
  }

  out_config.namespace_kind = LanceNamespaceKindRest;
  const auto& endpoint_options = cfg.endpoint_options;
  out_config.endpoint = endpoint_options.endpoint.c_str();
  out_config.delimiter =
      endpoint_options.delimiter.empty() ? nullptr : endpoint_options.delimiter.c_str();
  out_config.headers_tsv =
      endpoint_options.headers_tsv.empty() ? nullptr : endpoint_options.headers_tsv.c_str();

  const LanceNamespaceTarget target = ResolveLanceNamespaceTarget(context, endpoint_options);
  state.bearer_token = target.bearer_token;
  state.api_key = target.api_key;
  out_config.bearer_token = state.bearer_token.empty() ? nullptr : state.bearer_token.c_str();
  out_config.api_key = state.api_key.empty() ? nullptr : state.api_key.c_str();
}

bool LancePushdownExpression([[maybe_unused]] ClientContext& context,
                             [[maybe_unused]] const LogicalGet& get, Expression& expr) {
  return LanceComparisonIsDistinctFrom(expr);
}

bool LanceLoadNextArrowChunk(void*& stream, ArrowScanLocalState& local_state) {
  if (stream == nullptr) {
    return false;
  }

  OwnedArrowBatch batch;
  if (!LanceNextStreamBatchToArrowChunk(stream, batch)) {
    return false;
  }

  batch.CoerceLanceColumns();

  local_state.chunk = std::move(batch.chunk);
  local_state.Reset();
  return true;
}

string ResolveFtsIndexName(void* dataset, const string& text_column) {
  const auto* name_ptr = lance_get_fts_index_name(dataset, text_column.c_str());
  if (name_ptr == nullptr) {
    throw IOException("Failed to resolve the Lance FTS index" + LanceFormatErrorSuffix());
  }
  return LanceTakeFfiString(name_ptr);
}

void RegisterLanceSearch(ExtensionLoader& loader) {
  RegisterLanceVectorSearch(loader);
  RegisterLanceFtsSearch(loader);
  RegisterLanceHybridSearch(loader);
}

}
