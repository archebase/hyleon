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
#include "hyleon/common/text/bool_text.hpp"

#include <cstddef>
#include <cstdint>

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
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::index {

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

  bool SupportStatementCache() const override {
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
  if (duckdb::hyleon::extension::Argument(input, 0, "LanceFtsBind").IsNull()) {
    throw InvalidInputException("lance_fts requires a dataset root path");
  }
  if (duckdb::hyleon::extension::Argument(input, 1, "LanceFtsBind").IsNull()) {
    throw InvalidInputException("lance_fts requires a non-null text_column");
  }
  if (duckdb::hyleon::extension::Argument(input, 2, "LanceFtsBind").IsNull()) {
    throw InvalidInputException("lance_fts requires a non-null query");
  }

  auto result = make_uniq<LanceSearchBindData>();
  result->mode = LanceSearchMode::Fts;
  result->text_column = duckdb::hyleon::extension::ArgumentString(input, 1, "LanceFtsBind");
  result->query = duckdb::hyleon::extension::ArgumentString(input, 2, "LanceFtsBind");
  result->namespace_filter = duckdb::hyleon::extension::StringArgument(input, "filter", {});

  const auto options = ParseLanceSearchOptions(input, "lance_fts");
  result->k = options.k;
  result->prefilter = options.prefilter;

  if (auto* table = TryResolveNamespaceBackedSearchTable(
          context, duckdb::hyleon::extension::Argument(input, 0, "LanceFtsBind"))) {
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
      OpenSearchDatasetEntry(context, duckdb::hyleon::extension::Argument(input, 0, "LanceFtsBind"),
                             "lance_fts", result->file_path, &result->dataset_cache_hit);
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
  if (duckdb::hyleon::extension::Argument(input, 0, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a dataset root path");
  }
  if (duckdb::hyleon::extension::Argument(input, 1, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a non-null vector_column");
  }
  if (duckdb::hyleon::extension::Argument(input, 2, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a non-null query vector");
  }
  if (duckdb::hyleon::extension::Argument(input, 3, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a non-null text_column");
  }
  if (duckdb::hyleon::extension::Argument(input, 4, "LanceHybridBind").IsNull()) {
    throw InvalidInputException("lance_hybrid_search requires a non-null query");
  }

  auto result = make_uniq<LanceSearchBindData>();
  result->mode = LanceSearchMode::Hybrid;
  result->file_path.clear();
  result->dataset_entry = OpenSearchDatasetEntry(
      context, duckdb::hyleon::extension::Argument(input, 0, "LanceHybridBind"),
      "lance_hybrid_search", result->file_path, &result->dataset_cache_hit);
  result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
  result->vector_column = duckdb::hyleon::extension::ArgumentString(input, 1, "LanceHybridBind");
  result->vector_query = ParseQueryVector(
      duckdb::hyleon::extension::Argument(input, 2, "LanceHybridBind"), "lance_hybrid_search");
  result->text_column = duckdb::hyleon::extension::ArgumentString(input, 3, "LanceHybridBind");
  result->text_query = duckdb::hyleon::extension::ArgumentString(input, 4, "LanceHybridBind");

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
  result["Lance Prefilter"] = ::hyleon::common::text::BoolText(bind_data.prefilter);
  result["Lance Dataset Cache Hit"] = ::hyleon::common::text::BoolText(bind_data.dataset_cache_hit);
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
    result["Lance Use Index"] = ::hyleon::common::text::BoolText(bind_data.use_index);
    result["Lance Alpha"] = to_string(bind_data.alpha);
    result["Lance Oversample Factor"] = to_string(bind_data.oversample_factor);
  }

  return result;
}

InsertionOrderPreservingMap<string> LanceSearchToString(TableFunctionToStringInput& input) {
  const auto& bind_data = input.bind_data->Cast<LanceSearchBindData>();
  return LanceSearchBindToString(bind_data);
}
}

void RegisterLanceFtsSearch(ExtensionLoader& loader) {
  TableFunction fts("lance_fts", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
                    LanceSearchFunc, LanceFtsBind, LanceSearchInitGlobal, LanceSearchLocalInit);
  AddLanceSearchKeywordParameters(fts, kLanceSearchFtsKeywords);
  fts.projection_pushdown = true;
  fts.filter_pushdown = true;
  fts.filter_prune = true;
  fts.pushdown_expression = LancePushdownExpression;
  fts.to_string = LanceSearchToString;
  loader.RegisterFunction(fts);
}

void RegisterLanceHybridSearch(ExtensionLoader& loader) {
  auto configure = [](TableFunction& fun) {
    AddLanceSearchKeywordParameters(fun, kLanceSearchHybridKeywords);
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
