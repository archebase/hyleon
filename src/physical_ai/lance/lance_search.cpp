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

#include "exception_classify.hpp"
#include "lance_arrow_compat.hpp"
#include "lance_common.hpp"
#include "lance_dataset_cache.hpp"
#include "lance_ffi.hpp"
#include "lance_filter_ir.hpp"
#include "lance_pushdown_guard.hpp"
#include "lance_resolver.hpp"
#include "lance_table_entry.hpp"
#include "named_arguments.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/errors.hpp"
#include "positional_arguments.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

namespace duckdb {

namespace {

struct LanceKnnExplainRequest {
  const string* vector_column;
  const vector<float>* query;
  uint64_t k;
  uint64_t nprobes;
  uint64_t refine_factor;
  const string* filter_ir;
  bool prefilter;
  bool use_index;
  bool verbose;
};

struct LanceKnnExplainOutput {
  string plan;
  string error;
};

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
    if (hyleon::pgwire::EqualFold(out_display_uri, table->DatasetUri())) {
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
          HyleonRethrowIfFatal(ex, hyleon::pgwire::FailureGranularity::Row);
          throw InvalidInputException(function_name + " query vector elements must be numeric");
        }
    }
  }
  return out;
}

constexpr uint32_t LANCE_SEARCH_KEYWORD_K = 1U << 0U;
constexpr uint32_t LANCE_SEARCH_KEYWORD_NPROBES = 1U << 1U;
constexpr uint32_t LANCE_SEARCH_KEYWORD_REFINE_FACTOR = 1U << 2U;
constexpr uint32_t LANCE_SEARCH_KEYWORD_PREFILTER = 1U << 3U;
constexpr uint32_t LANCE_SEARCH_KEYWORD_USE_INDEX = 1U << 4U;
constexpr uint32_t LANCE_SEARCH_KEYWORD_EXPLAIN_VERBOSE = 1U << 5U;
constexpr uint32_t LANCE_SEARCH_KEYWORD_FILTER = 1U << 6U;
constexpr uint32_t LANCE_SEARCH_KEYWORD_ALPHA = 1U << 7U;
constexpr uint32_t LANCE_SEARCH_KEYWORD_OVERSAMPLE_FACTOR = 1U << 8U;

constexpr uint32_t LANCE_SEARCH_FTS_KEYWORDS =
    LANCE_SEARCH_KEYWORD_K | LANCE_SEARCH_KEYWORD_PREFILTER | LANCE_SEARCH_KEYWORD_FILTER;

constexpr uint32_t LANCE_SEARCH_VECTOR_KEYWORDS =
    LANCE_SEARCH_FTS_KEYWORDS | LANCE_SEARCH_KEYWORD_NPROBES | LANCE_SEARCH_KEYWORD_REFINE_FACTOR |
    LANCE_SEARCH_KEYWORD_USE_INDEX | LANCE_SEARCH_KEYWORD_EXPLAIN_VERBOSE;

constexpr uint32_t LANCE_SEARCH_HYBRID_KEYWORDS =
    LANCE_SEARCH_FTS_KEYWORDS | LANCE_SEARCH_KEYWORD_NPROBES | LANCE_SEARCH_KEYWORD_REFINE_FACTOR |
    LANCE_SEARCH_KEYWORD_USE_INDEX | LANCE_SEARCH_KEYWORD_ALPHA |
    LANCE_SEARCH_KEYWORD_OVERSAMPLE_FACTOR;

struct LanceSearchKeywordSpec {
  uint32_t keyword;
  const char* name;
  LogicalType type;
};

const vector<LanceSearchKeywordSpec>& LanceSearchKeywordSpecs() {
  static const vector<LanceSearchKeywordSpec> specs = {
      {LANCE_SEARCH_KEYWORD_K, "k", LogicalType::BIGINT},
      {LANCE_SEARCH_KEYWORD_NPROBES, "nprobes", LogicalType::BIGINT},
      {LANCE_SEARCH_KEYWORD_REFINE_FACTOR, "refine_factor", LogicalType::BIGINT},
      {LANCE_SEARCH_KEYWORD_PREFILTER, "prefilter", LogicalType::BOOLEAN},
      {LANCE_SEARCH_KEYWORD_USE_INDEX, "use_index", LogicalType::BOOLEAN},
      {LANCE_SEARCH_KEYWORD_EXPLAIN_VERBOSE, "explain_verbose", LogicalType::BOOLEAN},
      {LANCE_SEARCH_KEYWORD_FILTER, "filter", LogicalType::VARCHAR},
      {LANCE_SEARCH_KEYWORD_ALPHA, "alpha", LogicalType::FLOAT},
      {LANCE_SEARCH_KEYWORD_OVERSAMPLE_FACTOR, "oversample_factor", LogicalType::INTEGER},
  };
  return specs;
}

void AddLanceSearchKeywordParameters(TableFunction& fun, uint32_t keywords) {
  for (const auto& spec : LanceSearchKeywordSpecs()) {
    if ((keywords & spec.keyword) != 0) {
      AddLanceKeywordParameter(fun.GetSignature(), spec.name, spec.type);
    }
  }
}

struct LanceSearchOptions {
  uint64_t k = 10;
  uint64_t nprobes = 0;
  uint64_t refine_factor = 0;
  bool prefilter = false;
  bool use_index = true;
  float alpha = 0.5F;
  uint32_t oversample_factor = 4;
};

void ReadPositiveSearchCount(const TableFunctionBindInput& input, const string& function_name,
                             const string& name, uint64_t& out) {
  if (physical_ai::NamedArgument(input, name.c_str()) == nullptr) {
    return;
  }
  const auto value = physical_ai::IntegerArgument(input, name.c_str(), 0);
  if (value <= 0) {
    throw InvalidInputException(function_name + " requires " + name + " > 0");
  }
  out = NumericCast<uint64_t>(value);
}

LanceSearchOptions ParseLanceSearchOptions(const TableFunctionBindInput& input,
                                           const string& function_name) {
  LanceSearchOptions options;

  ReadPositiveSearchCount(input, function_name, "k", options.k);
  ReadPositiveSearchCount(input, function_name, "nprobes", options.nprobes);
  ReadPositiveSearchCount(input, function_name, "refine_factor", options.refine_factor);

  options.prefilter = physical_ai::BooleanArgument(input, "prefilter", options.prefilter);
  options.use_index = physical_ai::BooleanArgument(input, "use_index", options.use_index);

  if (physical_ai::NamedArgument(input, "alpha") != nullptr) {
    const auto alpha = static_cast<float>(physical_ai::DoubleArgument(input, "alpha", 0));
    if (!std::isfinite(alpha) || alpha < 0.0F || alpha > 1.0F) {
      throw InvalidInputException(function_name + " requires alpha to be finite and within [0, 1]");
    }
    options.alpha = alpha;
  }

  if (physical_ai::NamedArgument(input, "oversample_factor") != nullptr) {
    const auto oversample = physical_ai::IntegerArgument(input, "oversample_factor", 0);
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

struct LanceNamespaceSearchSchemaOutput {
  vector<string>* result_names;
  vector<LogicalType>* result_types;
  vector<Identifier>* names;
  vector<LogicalType>* return_types;
};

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

struct LanceNamespaceSearchConfigState {
  vector<const char*> option_key_ptrs;
  vector<const char*> option_value_ptrs;
  vector<const char*> column_ptrs;
  string bearer_token;
  string api_key;
  LanceNamespaceSearchConfig config{};
};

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
    out_config.namespace_kind = LANCE_NAMESPACE_KIND_DIRECTORY;
    out_config.root = cfg.root.c_str();
    BuildStorageOptionPointerArrays(cfg.option_keys, cfg.option_values, state.option_key_ptrs,
                                    state.option_value_ptrs);
    out_config.option_keys = state.option_key_ptrs.empty() ? nullptr : state.option_key_ptrs.data();
    out_config.option_values =
        state.option_value_ptrs.empty() ? nullptr : state.option_value_ptrs.data();
    out_config.options_len = state.option_key_ptrs.size();
    return;
  }

  out_config.namespace_kind = LANCE_NAMESPACE_KIND_REST;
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

}

struct LanceKnnBindData : public TableFunctionData {
  string file_path;
  string vector_column;
  vector<float> query;
  uint64_t k = 0;
  uint64_t nprobes = 0;
  uint64_t refine_factor = 0;
  bool prefilter = true;
  bool use_index = true;
  bool explain_verbose = false;
  bool namespace_backed = false;
  LanceNamespaceTableConfig namespace_config;
  string namespace_filter;
  string namespace_plan_error;

  shared_ptr<LanceDatasetCacheEntry> dataset_entry;
  void* dataset = nullptr;
  bool dataset_cache_hit = false;
  ArrowSchemaWrapper schema_root;
  ArrowTableSchema arrow_table;
  vector<string> names;
  vector<LogicalType> types;

  vector<string> lance_pushed_filter_ir_parts;

  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }
};

namespace {

void LancePushdownComplexFilter([[maybe_unused]] ClientContext& context, LogicalGet& get,
                                FunctionData* bind_data, vector<unique_ptr<Expression>>& filters) {
  if ((bind_data == nullptr) || filters.empty()) {
    return;
  }
  auto& scan_bind = bind_data->Cast<LanceKnnBindData>();
  if (scan_bind.namespace_backed) {
    return;
  }

  for (auto& expr : filters) {
    if (!expr || expr->HasParameter() || expr->IsVolatile()) {
      continue;
    }
    if (LanceDistinctFromIsColumnConstant(*expr)) {
      continue;
    }
    string filter_ir;
    if (!TryBuildLanceExprFilterIR(get, scan_bind.names, scan_bind.types, true, *expr, filter_ir)) {
      continue;
    }
    scan_bind.lance_pushed_filter_ir_parts.push_back(std::move(filter_ir));
  }
}

bool LancePushdownExpression([[maybe_unused]] ClientContext& context,
                             [[maybe_unused]] const LogicalGet& get, Expression& expr) {
  return LanceComparisonIsDistinctFrom(expr);
}

unique_ptr<FunctionData> LanceSearchVectorBind(ClientContext& context,
                                               TableFunctionBindInput& input,
                                               vector<LogicalType>& return_types,
                                               vector<Identifier>& names) {
  if (input.inputs.size() < 3) {
    throw InvalidInputException("lance_vector_search requires (path, vector_column, vector)");
  }
  if (physical_ai::Argument(input, 0, "LanceSearchVectorBind").IsNull()) {
    throw InvalidInputException("lance_vector_search requires a dataset root path");
  }
  if (physical_ai::Argument(input, 1, "LanceSearchVectorBind").IsNull()) {
    throw InvalidInputException("lance_vector_search requires a non-null vector_column");
  }
  if (physical_ai::Argument(input, 2, "LanceSearchVectorBind").IsNull()) {
    throw InvalidInputException("lance_vector_search requires a non-null query vector");
  }

  auto result = make_uniq<LanceKnnBindData>();
  result->vector_column = physical_ai::ArgumentString(input, 1, "LanceSearchVectorBind");
  result->query = ParseQueryVector(physical_ai::Argument(input, 2, "LanceSearchVectorBind"),
                                   "lance_vector_search");
  result->namespace_filter = physical_ai::StringArgument(input, "filter", {});

  result->explain_verbose =
      physical_ai::BooleanArgument(input, "explain_verbose", result->explain_verbose);

  const auto options = ParseLanceSearchOptions(input, "lance_vector_search");
  result->k = options.k;
  result->nprobes = options.nprobes;
  result->refine_factor = options.refine_factor;
  result->prefilter = options.prefilter;
  result->use_index = options.use_index;

  if (auto* table = TryResolveNamespaceBackedSearchTable(
          context, physical_ai::Argument(input, 0, "LanceSearchVectorBind"))) {
    result->namespace_backed = true;
    result->namespace_config = table->NamespaceConfig();
    result->file_path = table->DatasetUri();
    result->vector_column = RequireNamespaceSearchColumn(*table, result->vector_column,
                                                         "lance_vector_search", "vector_column");
    RequireFixedSizeVectorSearchColumn(*table, result->vector_column);
    if (result->namespace_config.IsDirectory()) {
      try {
        string display_uri;
        result->dataset_entry = LanceGetOrOpenDatasetEntryForTable(context, *table, display_uri,
                                                                   &result->dataset_cache_hit);
        result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
      } catch (const std::exception& ex) {
        HyleonRethrowIfFatal(ex, hyleon::pgwire::FailureGranularity::Row);
        result->namespace_plan_error = ex.what();
      }
    }
    if ((result->dataset != nullptr) && LanceDatasetMemWalEnabled(result->dataset)) {
      throw NotImplementedException(
          "lance_vector_search is not supported for namespace-backed Lance MemWAL tables");
    }
    if (result->prefilter && result->namespace_filter.empty()) {
      throw InvalidInputException(
          "lance_vector_search requires explicit filter when prefilter=true "
          "on namespace-backed tables");
    }
    PopulateNamespaceSearchSchema(context, *table, "_distance", result->schema_root,
                                  result->arrow_table,
                                  {&result->names, &result->types, &names, &return_types});
    return result;
  }

  if (!result->namespace_filter.empty()) {
    throw InvalidInputException(
        "lance_vector_search filter parameter is only supported for "
        "namespace-backed tables");
  }

  result->file_path.clear();
  result->dataset_entry =
      OpenSearchDatasetEntry(context, physical_ai::Argument(input, 0, "LanceSearchVectorBind"),
                             "lance_vector_search", result->file_path, &result->dataset_cache_hit);
  result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;

  LanceRequireDataset(result->dataset, result->file_path);

  auto* schema_handle =
      lance_get_knn_schema(result->dataset, result->vector_column.c_str(), result->query.data(),
                           result->query.size(), result->k, result->nprobes, result->refine_factor,
                           result->prefilter ? 1 : 0, result->use_index ? 1 : 0);
  LanceLoadArrowSchema(
      context, schema_handle, "Lance KNN", result->file_path,
      {&result->schema_root.arrow_schema, &result->arrow_table, &result->names, &result->types},
      return_types, names);
  return result;
}

unique_ptr<GlobalTableFunctionState> LanceKnnInitGlobal([[maybe_unused]] ClientContext& context,
                                                        TableFunctionInitInput& input) {
  const auto& bind_data = input.bind_data->Cast<LanceKnnBindData>();
  auto state = make_uniq_base<GlobalTableFunctionState, LanceStreamGlobalState>();
  auto& global = state->Cast<LanceStreamGlobalState>();

  LanceStreamInitGlobalProjection(input, bind_data.types, global);

  if (bind_data.namespace_backed) {
    return state;
  }

  auto table_filters = BuildLanceTableFilterIRParts(bind_data.names, bind_data.types, input, true);
  if (bind_data.prefilter && !table_filters.all_prefilterable_filters_pushed) {
    throw InvalidInputException(
        "lance_vector_search requires filter pushdown "
        "for prefilterable columns when "
        "prefilter=true");
  }

  LanceStreamApplyFilterIR(table_filters, bind_data.lance_pushed_filter_ir_parts,
                           bind_data.prefilter, global.lance_filter_ir, global.filter_pushed_down);
  return state;
}

unique_ptr<LocalTableFunctionState> LanceKnnLocalInit(ExecutionContext& context,
                                                      TableFunctionInitInput& input,
                                                      GlobalTableFunctionState* global_state) {
  const auto& bind_data = input.bind_data->Cast<LanceKnnBindData>();
  auto& global = global_state->Cast<LanceStreamGlobalState>();

  auto result = LanceStreamInitLocalState(context, input, global);

  if (bind_data.namespace_backed) {
    LanceNamespaceSearchConfigState state;
    FillNamespaceSearchConfig(context.client, bind_data.namespace_config, bind_data.k,
                              bind_data.prefilter, bind_data.namespace_filter,
                              global.namespace_columns, state);
    LanceNamespaceVectorSearchOptions options{};
    options.vector_column = bind_data.vector_column.c_str();
    options.query_values = bind_data.query.data();
    options.query_len = bind_data.query.size();
    options.nprobes = bind_data.nprobes;
    options.refine_factor = bind_data.refine_factor;
    options.use_index = bind_data.use_index ? 1 : 0;
    result->stream = lance_create_namespace_vector_search_stream(&state.config, &options);
    if (result->stream == nullptr) {
      throw IOException(
          "Failed to create Lance namespace vector search "
          "stream" +
          LanceFormatErrorSuffix());
    }
    return result;
  }

  const uint8_t* const filter_ir =
      global.lance_filter_ir.empty() ? nullptr : const_data_ptr_cast(global.lance_filter_ir.data());
  auto filter_ir_len = global.lance_filter_ir.size();
  result->stream = lance_create_knn_stream_ir(
      bind_data.dataset, bind_data.vector_column.c_str(), bind_data.query.data(),
      bind_data.query.size(), bind_data.k, bind_data.nprobes, bind_data.refine_factor, filter_ir,
      filter_ir_len, bind_data.prefilter ? 1 : 0, bind_data.use_index ? 1 : 0);
  if ((result->stream == nullptr) && (filter_ir != nullptr) && !bind_data.prefilter) {
    global.filter_pushed_down = false;
    result->filter_pushed_down = false;
    result->stream = lance_create_knn_stream_ir(
        bind_data.dataset, bind_data.vector_column.c_str(), bind_data.query.data(),
        bind_data.query.size(), bind_data.k, bind_data.nprobes, bind_data.refine_factor, nullptr, 0,
        bind_data.prefilter ? 1 : 0, bind_data.use_index ? 1 : 0);
  }
  if (result->stream == nullptr) {
    throw IOException("Failed to create Lance KNN stream" + LanceFormatErrorSuffix());
  }

  return result;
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

bool LanceKnnLoadNextBatch(LanceStreamLocalState& local_state) {
  return LanceLoadNextArrowChunk(local_state.stream, local_state);
}

void LanceKnnFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  if (!data.local_state) {
    return;
  }

  const auto& bind_data = data.bind_data->Cast<LanceKnnBindData>();
  auto& global_state = data.global_state->Cast<LanceStreamGlobalState>();
  auto& local_state = data.local_state->Cast<LanceStreamLocalState>();

  LanceStreamScanOutput(context, output, local_state, global_state, bind_data.arrow_table,
                        [&]() { return LanceKnnLoadNextBatch(local_state); });
}

InsertionOrderPreservingMap<string> LanceKnnToString(TableFunctionToStringInput& input) {
  InsertionOrderPreservingMap<string> result;
  const auto& bind_data = input.bind_data->Cast<LanceKnnBindData>();

  result["Lance Path"] = bind_data.file_path;
  result["Lance Search Backend"] =
      bind_data.namespace_backed ? "namespace_query_table" : "dataset_scan";
  result["Lance Vector Column"] = bind_data.vector_column;
  result["Lance K"] = to_string(bind_data.k);
  result["Lance Nprobes"] = to_string(bind_data.nprobes);
  result["Lance Refine Factor"] = to_string(bind_data.refine_factor);
  result["Lance Query Dim"] = to_string(bind_data.query.size());
  result["Lance Prefilter"] = hyleon::pgwire::BoolText(bind_data.prefilter);
  result["Lance Use Index"] = hyleon::pgwire::BoolText(bind_data.use_index);
  result["Lance Explain Verbose"] = hyleon::pgwire::BoolText(bind_data.explain_verbose);
  result["Lance Dataset Cache Hit"] = hyleon::pgwire::BoolText(bind_data.dataset_cache_hit);
  if (!bind_data.namespace_filter.empty()) {
    result["Lance Namespace Filter"] = bind_data.namespace_filter;
  }

  if (bind_data.namespace_backed) {
    if (bind_data.dataset != nullptr) {
      LanceKnnExplainOutput explain;
      if (TryLanceExplainKnn(bind_data.dataset,
                             {&bind_data.vector_column, &bind_data.query, bind_data.k,
                              bind_data.nprobes, bind_data.refine_factor, nullptr,
                              bind_data.prefilter, bind_data.use_index, bind_data.explain_verbose},
                             explain)) {
        result["Lance Plan (Bind)"] = explain.plan;
      } else if (!explain.error.empty()) {
        result["Lance Plan Error (Bind)"] = explain.error;
      }
    } else if (!bind_data.namespace_plan_error.empty()) {
      result["Lance Plan Error (Bind)"] = bind_data.namespace_plan_error;
    }
    return result;
  }

  result["Lance Pushed Filter Parts"] = to_string(bind_data.lance_pushed_filter_ir_parts.size());
  string filter_ir_msg;
  if (!bind_data.lance_pushed_filter_ir_parts.empty()) {
    TryEncodeLanceFilterIRMessage(bind_data.lance_pushed_filter_ir_parts, filter_ir_msg);
  }
  result["Lance Filter IR Bytes (Bind)"] = to_string(filter_ir_msg.size());

  LanceKnnExplainOutput explain;
  if (TryLanceExplainKnn(
          bind_data.dataset,
          {&bind_data.vector_column, &bind_data.query, bind_data.k, bind_data.nprobes,
           bind_data.refine_factor, filter_ir_msg.empty() ? nullptr : &filter_ir_msg,
           bind_data.prefilter, bind_data.use_index, bind_data.explain_verbose},
          explain)) {
    result["Lance Plan (Bind)"] = explain.plan;
  } else if (!explain.error.empty()) {
    result["Lance Plan Error (Bind)"] = explain.error;
  }

  return result;
}

void RegisterLanceVectorSearch(ExtensionLoader& loader) {
  auto configure = [](TableFunction& fun) {
    AddLanceSearchKeywordParameters(fun, LANCE_SEARCH_VECTOR_KEYWORDS);
    fun.projection_pushdown = true;
    fun.filter_pushdown = true;
    fun.filter_prune = true;
    fun.pushdown_expression = LancePushdownExpression;
    fun.pushdown_complex_filter = LancePushdownComplexFilter;
    fun.to_string = LanceKnnToString;
  };

  TableFunction search_f32(
      "lance_vector_search",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::LIST(LogicalType::FLOAT)},
      LanceKnnFunc, LanceSearchVectorBind, LanceKnnInitGlobal, LanceKnnLocalInit);
  configure(search_f32);
  loader.RegisterFunction(search_f32);

  TableFunction search_f64(
      "lance_vector_search",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::LIST(LogicalType::DOUBLE)},
      LanceKnnFunc, LanceSearchVectorBind, LanceKnnInitGlobal, LanceKnnLocalInit);
  configure(search_f64);
  loader.RegisterFunction(search_f64);
}

string ResolveFtsIndexName(void* dataset, const string& text_column) {
  const auto* name_ptr = lance_get_fts_index_name(dataset, text_column.c_str());
  if (name_ptr == nullptr) {
    throw IOException("Failed to resolve the Lance FTS index" + LanceFormatErrorSuffix());
  }
  return LanceTakeFfiString(name_ptr);
}

}

enum class LanceSearchMode : uint8_t { Fts = 0, Hybrid = 1 };

struct LanceSearchBindData : public TableFunctionData {
  LanceSearchMode mode = LanceSearchMode::Fts;

  string file_path;
  bool prefilter = false;
  bool namespace_backed = false;
  LanceNamespaceTableConfig namespace_config;
  string namespace_filter;
  string namespace_plan_error;

  string text_column;
  string query;
  string fts_index_name;

  string vector_column;
  vector<float> vector_query;
  string text_query;
  uint64_t nprobes = 0;
  uint64_t refine_factor = 0;
  bool use_index = true;
  float alpha = 0.5F;
  uint32_t oversample_factor = 4;

  uint64_t k = 10;

  shared_ptr<LanceDatasetCacheEntry> dataset_entry;
  void* dataset = nullptr;
  bool dataset_cache_hit = false;
  ArrowSchemaWrapper schema_root;
  ArrowTableSchema arrow_table;
  vector<string> names;
  vector<LogicalType> types;

  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }
};

namespace {

bool LanceSearchLoadNextBatch(ClientContext& context, LanceStreamLocalState& local_state,
                              const LanceSearchBindData& bind_data,
                              LanceStreamGlobalState& global) {
  if (local_state.stream == nullptr) {
    if (bind_data.namespace_backed) {
      LanceNamespaceSearchConfigState state;
      FillNamespaceSearchConfig(context, bind_data.namespace_config, bind_data.k,
                                bind_data.prefilter, bind_data.namespace_filter,
                                global.namespace_columns, state);
      LanceNamespaceFtsSearchOptions options{};
      options.text_column = bind_data.text_column.c_str();
      options.query = bind_data.query.c_str();
      local_state.stream = lance_create_namespace_fts_search_stream(&state.config, &options);
      if (local_state.stream == nullptr) {
        throw IOException("Failed to create Lance namespace FTS stream" + LanceFormatErrorSuffix());
      }
    } else {
      const uint8_t* const filter_ir = global.lance_filter_ir.empty()
                                           ? nullptr
                                           : const_data_ptr_cast(global.lance_filter_ir.data());
      auto filter_ir_len = NumericCast<idx_t>(global.lance_filter_ir.size());

      auto create_stream = [&](const uint8_t* ir, idx_t ir_len) -> void* {
        if (bind_data.mode == LanceSearchMode::Fts) {
          return lance_create_fts_stream_ir(
              bind_data.dataset, bind_data.text_column.c_str(), bind_data.query.c_str(),
              bind_data.k, ir, NumericCast<size_t>(ir_len), bind_data.prefilter ? 1 : 0);
        }
        return lance_create_hybrid_stream_ir(
            bind_data.dataset, bind_data.vector_column.c_str(), bind_data.vector_query.data(),
            bind_data.vector_query.size(), bind_data.text_column.c_str(),
            bind_data.text_query.c_str(), bind_data.k, bind_data.nprobes, bind_data.refine_factor,
            ir, NumericCast<size_t>(ir_len), bind_data.prefilter ? 1 : 0,
            bind_data.use_index ? 1 : 0, bind_data.alpha, bind_data.oversample_factor);
      };

      local_state.stream = create_stream(filter_ir, filter_ir_len);
      if ((local_state.stream == nullptr) && (filter_ir != nullptr) && !bind_data.prefilter) {
        global.filter_pushed_down = false;
        local_state.filter_pushed_down = false;
        local_state.stream = create_stream(nullptr, 0);
      }
      if (local_state.stream == nullptr) {
        throw IOException("Failed to create Lance search stream" + LanceFormatErrorSuffix());
      }
    }
  }

  return LanceLoadNextArrowChunk(local_state.stream, local_state);
}

unique_ptr<FunctionData> LanceFtsBind(ClientContext& context, TableFunctionBindInput& input,
                                      vector<LogicalType>& return_types,
                                      vector<Identifier>& names) {
  if (input.inputs.size() < 3) {
    throw InvalidInputException("lance_fts requires (path, text_column, query)");
  }
  if (physical_ai::Argument(input, 0, "LanceFtsBind").IsNull()) {
    throw InvalidInputException("lance_fts requires a dataset root path");
  }
  if (physical_ai::Argument(input, 1, "LanceFtsBind").IsNull()) {
    throw InvalidInputException("lance_fts requires a non-null text_column");
  }
  if (physical_ai::Argument(input, 2, "LanceFtsBind").IsNull()) {
    throw InvalidInputException("lance_fts requires a non-null query");
  }

  auto result = make_uniq<LanceSearchBindData>();
  result->mode = LanceSearchMode::Fts;
  result->text_column = physical_ai::ArgumentString(input, 1, "LanceFtsBind");
  result->query = physical_ai::ArgumentString(input, 2, "LanceFtsBind");
  result->namespace_filter = physical_ai::StringArgument(input, "filter", {});

  const auto options = ParseLanceSearchOptions(input, "lance_fts");
  result->k = options.k;
  result->prefilter = options.prefilter;

  if (auto* table = TryResolveNamespaceBackedSearchTable(
          context, physical_ai::Argument(input, 0, "LanceFtsBind"))) {
    result->namespace_backed = true;
    result->namespace_config = table->NamespaceConfig();
    result->file_path = table->DatasetUri();
    result->text_column =
        RequireNamespaceSearchColumn(*table, result->text_column, "lance_fts", "text_column");
    if (result->namespace_config.IsDirectory()) {
      string display_uri;
      auto entry = LanceGetOrOpenDatasetEntryForTable(context, *table, display_uri);
      if (entry && LanceDatasetMemWalEnabled(entry->Handle())) {
        throw NotImplementedException(
            "lance_fts is not supported for namespace-backed Lance MemWAL tables");
      }
    }
    if (result->prefilter && result->namespace_filter.empty()) {
      throw InvalidInputException(
          "lance_fts requires explicit filter when prefilter=true on "
          "namespace-backed tables");
    }
    PopulateNamespaceSearchSchema(context, *table, "_score", result->schema_root,
                                  result->arrow_table,
                                  {&result->names, &result->types, &names, &return_types});
    return result;
  }

  if (!result->namespace_filter.empty()) {
    throw InvalidInputException(
        "lance_fts filter parameter is only supported for namespace-backed "
        "tables");
  }

  result->file_path.clear();
  result->dataset_entry =
      OpenSearchDatasetEntry(context, physical_ai::Argument(input, 0, "LanceFtsBind"), "lance_fts",
                             result->file_path, &result->dataset_cache_hit);
  result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;

  LanceRequireDataset(result->dataset, result->file_path);

  result->fts_index_name = ResolveFtsIndexName(result->dataset, result->text_column);

  auto* schema_handle =
      lance_get_fts_schema(result->dataset, result->text_column.c_str(), result->query.c_str(),
                           result->k, result->prefilter ? 1 : 0);
  LanceLoadArrowSchema(
      context, schema_handle, "Lance FTS", result->file_path,
      {&result->schema_root.arrow_schema, &result->arrow_table, &result->names, &result->types},
      return_types, names);
  return result;
}

unique_ptr<FunctionData> LanceHybridBind(ClientContext& context, TableFunctionBindInput& input,
                                         vector<LogicalType>& return_types,
                                         vector<Identifier>& names) {
  if (input.inputs.size() < 5) {
    throw InvalidInputException(
        "lance_hybrid_search requires (path, "
        "vector_column, vector, text_column, text)");
  }
  if (physical_ai::Argument(input, 0, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a dataset root path");
  }
  if (physical_ai::Argument(input, 1, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a non-null vector_column");
  }
  if (physical_ai::Argument(input, 2, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a non-null query vector");
  }
  if (physical_ai::Argument(input, 3, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a non-null text_column");
  }
  if (physical_ai::Argument(input, 4, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a non-null query");
  }

  auto result = make_uniq<LanceSearchBindData>();
  result->mode = LanceSearchMode::Hybrid;
  result->file_path.clear();
  result->dataset_entry =
      OpenSearchDatasetEntry(context, physical_ai::Argument(input, 0, "LanceHybridBind"),
                             "lance_hybrid_search", result->file_path, &result->dataset_cache_hit);
  result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
  result->vector_column = physical_ai::ArgumentString(input, 1, "LanceHybridBind");
  result->vector_query =
      ParseQueryVector(physical_ai::Argument(input, 2, "LanceHybridBind"), "lance_hybrid_search");
  result->text_column = physical_ai::ArgumentString(input, 3, "LanceHybridBind");
  result->text_query = physical_ai::ArgumentString(input, 4, "LanceHybridBind");

  const auto options = ParseLanceSearchOptions(input, "lance_hybrid_search");
  result->k = options.k;
  result->nprobes = options.nprobes;
  result->refine_factor = options.refine_factor;
  result->prefilter = options.prefilter;
  result->use_index = options.use_index;
  result->alpha = options.alpha;
  result->oversample_factor = options.oversample_factor;

  LanceRequireDataset(result->dataset, result->file_path);

  result->fts_index_name = ResolveFtsIndexName(result->dataset, result->text_column);

  auto* schema_handle = lance_get_hybrid_schema(result->dataset);
  LanceLoadArrowSchema(
      context, schema_handle, "Lance hybrid", result->file_path,
      {&result->schema_root.arrow_schema, &result->arrow_table, &result->names, &result->types},
      return_types, names);
  return result;
}

unique_ptr<GlobalTableFunctionState> LanceSearchInitGlobal([[maybe_unused]] ClientContext& context,
                                                           TableFunctionInitInput& input) {
  const auto& bind_data = input.bind_data->Cast<LanceSearchBindData>();
  auto state = make_uniq_base<GlobalTableFunctionState, LanceStreamGlobalState>();
  auto& global = state->Cast<LanceStreamGlobalState>();

  LanceStreamInitGlobalProjection(input, bind_data.types, global);

  if (bind_data.namespace_backed) {
    return state;
  }

  auto table_filters = BuildLanceTableFilterIRParts(bind_data.names, bind_data.types, input, true);
  if (bind_data.prefilter && !table_filters.all_prefilterable_filters_pushed) {
    const auto* function_name =
        bind_data.mode == LanceSearchMode::Fts ? "lance_fts" : "lance_hybrid_search";
    throw InvalidInputException(string(function_name) +
                                " requires filter pushdown for prefilterable "
                                "columns when prefilter=true");
  }

  LanceStreamApplyFilterIR(table_filters, {}, bind_data.prefilter, global.lance_filter_ir,
                           global.filter_pushed_down);
  return state;
}

unique_ptr<LocalTableFunctionState> LanceSearchLocalInit(ExecutionContext& context,
                                                         TableFunctionInitInput& input,
                                                         GlobalTableFunctionState* global_state) {
  auto& global = global_state->Cast<LanceStreamGlobalState>();

  return LanceStreamInitLocalState(context, input, global);
}

void LanceSearchFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  if (!data.local_state) {
    return;
  }

  const auto& bind_data = data.bind_data->Cast<LanceSearchBindData>();
  auto& global_state = data.global_state->Cast<LanceStreamGlobalState>();
  auto& local_state = data.local_state->Cast<LanceStreamLocalState>();

  LanceStreamScanOutput(context, output, local_state, global_state, bind_data.arrow_table, [&]() {
    return LanceSearchLoadNextBatch(context, local_state, bind_data, global_state);
  });
}

InsertionOrderPreservingMap<string> LanceSearchBindToString(const LanceSearchBindData& bind_data) {
  InsertionOrderPreservingMap<string> result;
  result["Lance Path"] = bind_data.file_path;
  result["Lance Search Backend"] =
      bind_data.namespace_backed ? "namespace_query_table" : "dataset_scan";
  result["Lance Search Mode"] = bind_data.mode == LanceSearchMode::Fts ? "fts" : "hybrid";
  result["Lance K"] = to_string(bind_data.k);
  result["Lance Prefilter"] = hyleon::pgwire::BoolText(bind_data.prefilter);
  result["Lance Dataset Cache Hit"] = hyleon::pgwire::BoolText(bind_data.dataset_cache_hit);
  if (!bind_data.namespace_filter.empty()) {
    result["Lance Namespace Filter"] = bind_data.namespace_filter;
  }
  if (bind_data.fts_index_name.empty()) {
    result["Lance FTS Index"] = "(flat scan)";
  } else {
    result["Lance FTS Index"] = bind_data.fts_index_name;
  }

  if (bind_data.mode == LanceSearchMode::Fts) {
    result["Lance Text Column"] = bind_data.text_column;
    result["Lance Query"] = bind_data.query;
  } else {
    result["Lance Vector Column"] = bind_data.vector_column;
    result["Lance Text Column"] = bind_data.text_column;
    result["Lance Vector Query Dim"] = to_string(bind_data.vector_query.size());
    result["Lance Text Query"] = bind_data.text_query;
    result["Lance Nprobes"] = to_string(bind_data.nprobes);
    result["Lance Refine Factor"] = to_string(bind_data.refine_factor);
    result["Lance Use Index"] = hyleon::pgwire::BoolText(bind_data.use_index);
    result["Lance Alpha"] = to_string(bind_data.alpha);
    result["Lance Oversample Factor"] = to_string(bind_data.oversample_factor);
  }

  return result;
}

InsertionOrderPreservingMap<string> LanceSearchToString(TableFunctionToStringInput& input) {
  const auto& bind_data = input.bind_data->Cast<LanceSearchBindData>();
  return LanceSearchBindToString(bind_data);
}

void RegisterLanceFtsSearch(ExtensionLoader& loader) {
  TableFunction fts("lance_fts", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
                    LanceSearchFunc, LanceFtsBind, LanceSearchInitGlobal, LanceSearchLocalInit);
  AddLanceSearchKeywordParameters(fts, LANCE_SEARCH_FTS_KEYWORDS);
  fts.projection_pushdown = true;
  fts.filter_pushdown = true;
  fts.filter_prune = true;
  fts.pushdown_expression = LancePushdownExpression;
  fts.to_string = LanceSearchToString;
  loader.RegisterFunction(fts);
}

void RegisterLanceHybridSearch(ExtensionLoader& loader) {
  auto configure = [](TableFunction& fun) {
    AddLanceSearchKeywordParameters(fun, LANCE_SEARCH_HYBRID_KEYWORDS);
    fun.projection_pushdown = true;
    fun.filter_pushdown = true;
    fun.filter_prune = true;
    fun.pushdown_expression = LancePushdownExpression;
    fun.to_string = LanceSearchToString;
  };

  TableFunction hybrid_f32(
      "lance_hybrid_search",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::LIST(LogicalType::FLOAT),
       LogicalType::VARCHAR, LogicalType::VARCHAR},
      LanceSearchFunc, LanceHybridBind, LanceSearchInitGlobal, LanceSearchLocalInit);
  configure(hybrid_f32);
  loader.RegisterFunction(hybrid_f32);

  TableFunction hybrid_f64(
      "lance_hybrid_search",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::LIST(LogicalType::DOUBLE),
       LogicalType::VARCHAR, LogicalType::VARCHAR},
      LanceSearchFunc, LanceHybridBind, LanceSearchInitGlobal, LanceSearchLocalInit);
  configure(hybrid_f64);
  loader.RegisterFunction(hybrid_f64);
}

}

void RegisterLanceSearch(ExtensionLoader& loader) {
  RegisterLanceVectorSearch(loader);
  RegisterLanceFtsSearch(loader);
  RegisterLanceHybridSearch(loader);
}

}
