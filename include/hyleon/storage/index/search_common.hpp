#pragma once

#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"

#include <cstdint>

namespace hyleon::storage {

using duckdb::ArrowScanLocalState;
using duckdb::ArrowSchemaWrapper;
using duckdb::ArrowTableSchema;
using duckdb::ClientContext;
using duckdb::Expression;
using duckdb::ExtensionLoader;
using duckdb::Identifier;
using duckdb::LogicalGet;
using duckdb::LogicalType;
using duckdb::shared_ptr;
using duckdb::TableFunction;
using duckdb::TableFunctionBindInput;
using duckdb::vector;
using std::string;

inline constexpr uint32_t kLanceSearchKeywordK = 1U << 0U;
inline constexpr uint32_t kLanceSearchKeywordNprobes = 1U << 1U;
inline constexpr uint32_t kLanceSearchKeywordRefineFactor = 1U << 2U;
inline constexpr uint32_t kLanceSearchKeywordPrefilter = 1U << 3U;
inline constexpr uint32_t kLanceSearchKeywordUseIndex = 1U << 4U;
inline constexpr uint32_t kLanceSearchKeywordExplainVerbose = 1U << 5U;
inline constexpr uint32_t kLanceSearchKeywordFilter = 1U << 6U;
inline constexpr uint32_t kLanceSearchKeywordAlpha = 1U << 7U;
inline constexpr uint32_t kLanceSearchKeywordOversampleFactor = 1U << 8U;

inline constexpr uint32_t kLanceSearchFtsKeywords =
    kLanceSearchKeywordK | kLanceSearchKeywordPrefilter | kLanceSearchKeywordFilter;

inline constexpr uint32_t kLanceSearchVectorKeywords =
    kLanceSearchFtsKeywords | kLanceSearchKeywordNprobes | kLanceSearchKeywordRefineFactor |
    kLanceSearchKeywordUseIndex | kLanceSearchKeywordExplainVerbose;

inline constexpr uint32_t kLanceSearchHybridKeywords =
    kLanceSearchFtsKeywords | kLanceSearchKeywordNprobes | kLanceSearchKeywordRefineFactor |
    kLanceSearchKeywordUseIndex | kLanceSearchKeywordAlpha | kLanceSearchKeywordOversampleFactor;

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

struct LanceSearchOptions {
  uint64_t k = 10;
  uint64_t nprobes = 0;
  uint64_t refine_factor = 0;
  bool prefilter = false;
  bool use_index = true;
  float alpha = 0.5F;
  uint32_t oversample_factor = 4;
};

struct LanceNamespaceSearchSchemaOutput {
  vector<string>* result_names;
  vector<LogicalType>* result_types;
  vector<Identifier>* names;
  vector<LogicalType>* return_types;
};

struct LanceNamespaceSearchConfigState {
  vector<const char*> option_key_ptrs;
  vector<const char*> option_value_ptrs;
  vector<const char*> column_ptrs;
  string bearer_token;
  string api_key;
  LanceNamespaceSearchConfig config{};
};

bool TryLanceExplainKnn(void* dataset, const LanceKnnExplainRequest& request,
                        LanceKnnExplainOutput& out);

shared_ptr<hyleon::storage::LanceDatasetCacheEntry> OpenSearchDatasetEntry(
    ClientContext& context, const Value& input, const string& function_name,
    string& out_display_uri, bool* out_cache_hit);

vector<float> ParseQueryVector(const Value& value, const string& function_name);

void AddLanceSearchKeywordParameters(TableFunction& fun, uint32_t keywords);

LanceSearchOptions ParseLanceSearchOptions(const TableFunctionBindInput& input,
                                           const string& function_name);

hyleon::storage::LanceTableEntry* TryResolveNamespaceBackedSearchTable(ClientContext& context,
                                                                       const Value& input);

string RequireNamespaceSearchColumn(const hyleon::storage::LanceTableEntry& table,
                                    const string& column, const string& function_name,
                                    const string& argument_name);

void RequireFixedSizeVectorSearchColumn(const hyleon::storage::LanceTableEntry& table,
                                        const string& column);

void PopulateNamespaceSearchSchema(ClientContext& context,
                                   const hyleon::storage::LanceTableEntry& table,
                                   const string& metric_name, ArrowSchemaWrapper& schema_root,
                                   ArrowTableSchema& arrow_table,
                                   LanceNamespaceSearchSchemaOutput output);

void FillNamespaceSearchConfig(ClientContext& context,
                               const hyleon::storage::LanceNamespaceTableConfig& cfg, uint64_t k,
                               bool prefilter, const string& filter, const vector<string>& columns,
                               LanceNamespaceSearchConfigState& state);

bool LanceLoadNextArrowChunk(void*& stream, ArrowScanLocalState& local_state);

string ResolveFtsIndexName(void* dataset, const string& text_column);

bool LancePushdownExpression(ClientContext& context, const LogicalGet& get, Expression& expr);

void RegisterLanceVectorSearch(ExtensionLoader& loader);
void RegisterLanceFtsSearch(ExtensionLoader& loader);
void RegisterLanceHybridSearch(ExtensionLoader& loader);

}
