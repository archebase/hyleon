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
#include "duckdb/hyleon/storage/lance/sql/resolver.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/common/text/bool_text.hpp"

#include <cstdint>
#include <exception>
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

  bool SupportStatementCache() const override {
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

unique_ptr<FunctionData> LanceSearchVectorBind(ClientContext& context,
                                               TableFunctionBindInput& input,
                                               vector<LogicalType>& return_types,
                                               vector<Identifier>& names) {
  if (input.inputs.size() < 3) {
    throw InvalidInputException("lance_vector_search requires (path, vector_column, vector)");
  }
  if (duckdb::hyleon::extension::Argument(input, 0, "LanceSearchVectorBind").IsNull()) {
    throw InvalidInputException("lance_vector_search requires a dataset root path");
  }
  if (duckdb::hyleon::extension::Argument(input, 1, "LanceSearchVectorBind").IsNull()) {
    throw InvalidInputException("lance_vector_search requires a non-null vector_column");
  }
  if (duckdb::hyleon::extension::Argument(input, 2, "LanceSearchVectorBind").IsNull()) {
    throw InvalidInputException("lance_vector_search requires a non-null query vector");
  }

  auto result = make_uniq<LanceKnnBindData>();
  result->vector_column =
      duckdb::hyleon::extension::ArgumentString(input, 1, "LanceSearchVectorBind");
  result->query =
      ParseQueryVector(duckdb::hyleon::extension::Argument(input, 2, "LanceSearchVectorBind"),
                       "lance_vector_search");
  result->namespace_filter = duckdb::hyleon::extension::StringArgument(input, "filter", {});

  result->explain_verbose =
      duckdb::hyleon::extension::BooleanArgument(input, "explain_verbose", result->explain_verbose);

  const auto options = ParseLanceSearchOptions(input, "lance_vector_search");
  result->k = options.k;
  result->nprobes = options.nprobes;
  result->refine_factor = options.refine_factor;
  result->prefilter = options.prefilter;
  result->use_index = options.use_index;

  if (auto* table = TryResolveNamespaceBackedSearchTable(
          context, duckdb::hyleon::extension::Argument(input, 0, "LanceSearchVectorBind"))) {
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
        HyleonRethrowIfFatal(ex, ::hyleon::common::failure::FailureGranularity::Row);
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
  result->dataset_entry = OpenSearchDatasetEntry(
      context, duckdb::hyleon::extension::Argument(input, 0, "LanceSearchVectorBind"),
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
  result["Lance Prefilter"] = ::hyleon::common::text::BoolText(bind_data.prefilter);
  result["Lance Use Index"] = ::hyleon::common::text::BoolText(bind_data.use_index);
  result["Lance Explain Verbose"] = ::hyleon::common::text::BoolText(bind_data.explain_verbose);
  result["Lance Dataset Cache Hit"] = ::hyleon::common::text::BoolText(bind_data.dataset_cache_hit);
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
}

void RegisterLanceVectorSearch(ExtensionLoader& loader) {
  auto configure = [](TableFunction& fun) {
    AddLanceSearchKeywordParameters(fun, kLanceSearchVectorKeywords);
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

}
