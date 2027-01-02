#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/parser/column_list.hpp"
#include "duckdb/planner/table_filter.hpp"

#include "hyleon/extension/session_option.hpp"
#include "hyleon/sql/optimizer/lance_filter_ir.hpp"
#include "hyleon/storage/cache/cache_config.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"

namespace hyleon::storage {

using duckdb::AlterInfo;
using duckdb::ArrowArrayWrapper;
using duckdb::ArrowScanGlobalState;
using duckdb::ArrowScanLocalState;
using duckdb::ArrowTableFunction;
using duckdb::ArrowTableSchema;
using duckdb::CatalogEntry;
using duckdb::ClientContext;
using duckdb::ClientProperties;
using duckdb::ColumnList;
using duckdb::Constraint;
using duckdb::DataChunk;
using duckdb::ExecutionContext;
using duckdb::FunctionSignature;
using duckdb::Identifier;
using duckdb::LogicalType;
using duckdb::LogicalTypeId;
using duckdb::MinValue;
using duckdb::NumericCast;
using duckdb::QualifiedName;
using duckdb::SelectionVector;
using duckdb::TableFilter;
using duckdb::TableFilterSet;
using duckdb::TableFunctionInitInput;
using duckdb::unique_ptr;
using duckdb::Value;
using duckdb::vector;
using duckdb::Vector;
using hyleon::sql::LanceFilterIRBuildResult;
using std::pair;
using std::string;
using std::unordered_map;

class LanceTableEntry;
struct LanceNamespaceTableConfig;
}  // namespace hyleon::storage
namespace hyleon::storage {

struct LanceError {
  int32_t code = 0;
  string message;
  string raw_message;

  [[nodiscard]] bool IsEmpty() const {
    return code == 0 && message.empty();
  }
};

LanceError LanceConsumeLastError();
string LanceFormatErrorSuffix();
string LanceErrorText(const string& error);
string LanceErrorText(const LanceError& error);
string LanceErrorRawText(const LanceError& error);

void LanceRequireDataset(void* dataset, const string& display_uri);

bool LanceDatasetMemWalEnabled(void* dataset);
bool LancePrimaryKeyContainsDuplicates(ClientContext& context, const string& table_name,
                                       const vector<string>& primary_key_columns);
void LanceEnableMemWalForTable(ClientContext& context, const string& catalog, const string& schema,
                               const string& table);

class LanceDatasetHandle {
public:
  LanceDatasetHandle() = default;
  LanceDatasetHandle(void* dataset_p, string display_uri_p);
  static LanceDatasetHandle Adopt(void* dataset_p, string display_uri_p = {});
  ~LanceDatasetHandle();

  LanceDatasetHandle(const LanceDatasetHandle&) = delete;
  LanceDatasetHandle& operator=(const LanceDatasetHandle&) = delete;
  LanceDatasetHandle(LanceDatasetHandle&& other) noexcept;
  LanceDatasetHandle& operator=(LanceDatasetHandle&& other) noexcept;

  [[nodiscard]] void* Handle() const {
    return dataset_;
  }
  [[nodiscard]] const string& DisplayUri() const {
    return display_uri_;
  }
  void SetDisplayUri(string display_uri) {
    display_uri_ = std::move(display_uri);
  }
  explicit operator bool() const {
    return dataset_ != nullptr;
  }

private:
  void* dataset_ = nullptr;
  string display_uri_;
};

string UnreadableLanceDatasetError(const string& table_name, const string& error);

bool IsComputedSearchColumn(const string& name);

bool LanceFieldPathSegmentNeedsQuoting(const string& segment);

string FormatLanceFieldPath(const vector<string>& segments);

void AddLanceKeywordParameter(FunctionSignature& signature, const char* name, LogicalType type);

static constexpr const char* kLanceRowIdColumnName = "_rowid";

static constexpr const char* kLanceDefaultSchema = "public";

static constexpr const char* kLanceFieldDefaultExprMetadataKey = "duckdb_default_expr";

static constexpr const char* kLanceSchemaConstraintsMetadataKey = "duckdb_constraints";

static constexpr const char* kLanceFieldPrimaryKeyPositionMetadataKey =
    "lance-schema:unenforced-primary-key:position";

static constexpr const char* kLanceCommentMetadataKey = "comment";

static constexpr uint32_t kLanceMemWalPrimaryKeyBuckets = 16;

static constexpr const char* kLanceStrictUniqueSetting = "hyleon_strict_unique";

static constexpr const char* kLanceInternalDatasetVersionOption = "__hyleon_dataset_version";
static constexpr const char* kLanceInternalMemwalVisibleOption = "__hyleon_memwal_visible_txids";
static constexpr const char* kLanceInternalMemwalOwnTxidOption = "__hyleon_memwal_own_txid";
static constexpr const char* kLanceInternalMemwalVisibleRangesOption =
    "__hyleon_memwal_visible_ranges";

static constexpr const char* kLanceOptionMaxRowsPerFile = "lance_max_rows_per_file";
static constexpr const char* kLanceOptionMaxBytesPerFile = "lance_max_bytes_per_file";
static constexpr const char* kLanceOptionBatchReadahead = "lance_batch_readahead";
static constexpr const char* kLanceOptionFragmentReadahead = "lance_fragment_readahead";
static constexpr const char* kLanceOptionSmallFragmentReadahead = "lance_small_fragment_readahead";
static constexpr const char* kLanceOptionDeferredMaterialization = "lance_deferred_materialization";

static constexpr int64_t kLanceMaxReadahead = 1048576;

inline const std::array<hyleon::extension::SessionOptionSpec, 7>& LANCE_OPTIONS() {
  static const std::array<hyleon::extension::SessionOptionSpec, 7> spec = {{
      {kLanceOptionMaxRowsPerFile, LogicalTypeId::UBIGINT,
       "Rows per fragment a Lance write produces (0 keeps the engine default)", Value::UBIGINT(0),
       0, hyleon::extension::kSessionOptionUnbounded},
      {kLanceOptionMaxBytesPerFile, LogicalTypeId::UBIGINT,
       "Bytes per data file a Lance write produces (0 keeps the engine "
       "default)",
       Value::UBIGINT(0), 0, hyleon::extension::kSessionOptionUnbounded},
      {kLanceOptionBatchReadahead, LogicalTypeId::BIGINT,
       "Batches a Lance scan stream keeps in flight", Value::BIGINT(8), -1, kLanceMaxReadahead},
      {kLanceOptionFragmentReadahead, LogicalTypeId::BIGINT,
       "Fragments the Lance dataset scanner prefetches", Value::BIGINT(2), -1, kLanceMaxReadahead},
      {kLanceOptionSmallFragmentReadahead, LogicalTypeId::BIGINT,
       "Fragments the dataset scanner prefetches for a table whose fragments "
       "all hold at most "
       "16 rows",
       Value::BIGINT(64), -1, kLanceMaxReadahead},
      {kLanceOptionDeferredMaterialization, LogicalTypeId::BOOLEAN,
       "Enable deferred materialization for heavy columns when filter pushdown "
       "fails",
       Value::BOOLEAN(true), 0, hyleon::extension::kSessionOptionUnbounded},
      {kLanceStrictUniqueSetting, LogicalTypeId::BOOLEAN,
       "Refuse an INSERT into a Lance table that declares a PRIMARY KEY or "
       "UNIQUE constraint "
       "unless "
       "the statement declares ON CONFLICT",
       Value::BOOLEAN(false), 0, hyleon::extension::kSessionOptionUnbounded},
  }};
  ;
  return spec;
}

inline const std::array<hyleon::extension::SessionOptionSpec, 2>& CACHE_OPTIONS() {
  static const std::array<hyleon::extension::SessionOptionSpec, 2> spec = {{
      {kLanceOptionWriterCacheEnabled, LogicalTypeId::BOOLEAN, "Enable the MemWAL writer cache",
       Value::BOOLEAN(true), 0, hyleon::extension::kSessionOptionUnbounded},
      {kLanceOptionWriterCacheMaxEntries, LogicalTypeId::UBIGINT,
       "Maximum entries in the MemWAL writer cache", Value::UBIGINT(16), 1,
       hyleon::extension::kSessionOptionUnbounded},
  }};
  return spec;
}

void ApplyDuckDBFilters(ClientContext& context, TableFilterSet& filters, DataChunk& chunk,
                        SelectionVector& sel);

struct LanceStreamGlobalState : public ArrowScanGlobalState {
  string lance_filter_ir;
  bool filter_pushed_down = false;
  vector<string> namespace_columns;
};

struct LanceStreamLocalState : public ArrowScanLocalState {
  explicit LanceStreamLocalState(unique_ptr<ArrowArrayWrapper> current_chunk,
                                 ClientContext& context)
      : ArrowScanLocalState(std::move(current_chunk), context), filter_sel(STANDARD_VECTOR_SIZE) {}

  void* stream = nullptr;
  bool filter_pushed_down = false;
  SelectionVector filter_sel;

  ~LanceStreamLocalState() override {
    if (stream != nullptr) {
      lance_close_stream(stream);
    }
  }
  LanceStreamLocalState(const LanceStreamLocalState&) = delete;
  LanceStreamLocalState& operator=(const LanceStreamLocalState&) = delete;
  LanceStreamLocalState(LanceStreamLocalState&&) = delete;
  LanceStreamLocalState& operator=(LanceStreamLocalState&&) = delete;
};

struct LanceStreamOutputMetrics {
  void RowsScanned([[maybe_unused]] idx_t rows) const {}
  void OutputConverted([[maybe_unused]] DataChunk& output) const {}
};

template <typename LOAD_NEXT, typename METRICS = LanceStreamOutputMetrics>
void LanceStreamScanOutput(ClientContext& context, DataChunk& output,
                           LanceStreamLocalState& local_state, ArrowScanGlobalState& global_state,
                           const ArrowTableSchema& arrow_table, LOAD_NEXT load_next,
                           METRICS metrics = METRICS{}) {
  while (true) {
    if (local_state.chunk_offset >= NumericCast<idx_t>(local_state.chunk->arrow_array.length)) {
      if (!load_next()) {
        return;
      }
    }

    auto const remaining =
        NumericCast<idx_t>(local_state.chunk->arrow_array.length) - local_state.chunk_offset;
    auto const output_size = MinValue<idx_t>(STANDARD_VECTOR_SIZE, remaining);
    metrics.RowsScanned(output_size);

    if (global_state.CanRemoveFilterColumns()) {
      local_state.all_columns.Reset();
      local_state.all_columns.SetChildCardinality(output_size);
      ArrowTableFunction::ArrowToDuckDB(local_state, arrow_table.GetColumns(),
                                        local_state.all_columns, false);
      local_state.chunk_offset += output_size;
      if ((local_state.filters != nullptr) && !local_state.filter_pushed_down) {
        ApplyDuckDBFilters(context, *local_state.filters, local_state.all_columns,
                           local_state.filter_sel);
      }
      output.ReferenceColumns(local_state.all_columns, global_state.projection_ids);
    } else {
      output.SetChildCardinality(output_size);
      ArrowTableFunction::ArrowToDuckDB(local_state, arrow_table.GetColumns(), output, false);
      metrics.OutputConverted(output);
      local_state.chunk_offset += output_size;
      if ((local_state.filters != nullptr) && !local_state.filter_pushed_down) {
        ApplyDuckDBFilters(context, *local_state.filters, output, local_state.filter_sel);
      }
    }

    if (output.size() == 0) {
      continue;
    }
    output.Verify();
    return;
  }
}

void LanceStreamInitGlobalProjection(const TableFunctionInitInput& input,
                                     const vector<LogicalType>& types,
                                     LanceStreamGlobalState& global);

void LanceStreamApplyFilterIR(const LanceFilterIRBuildResult& table_filters,
                              const vector<string>& extra_parts, bool prefilter,
                              string& out_filter_ir, bool& out_filter_pushed_down);

unique_ptr<LanceStreamLocalState> LanceStreamInitLocalState(ExecutionContext& context,
                                                            TableFunctionInitInput& input,
                                                            LanceStreamGlobalState& global);

void LanceAssignNames(vector<Identifier>& out, const vector<string>& names);

void CheckLanceStatementIsAutoCommit(ClientContext& context);

string LanceDefaultCatalogName(ClientContext& context);

string LanceDefaultSchemaName(ClientContext& context, const string& catalog);

QualifiedName LanceQualifyTableName(ClientContext& context, const QualifiedName& name);

string LanceQualifiedNameText(const QualifiedName& name);

unordered_map<string, string> LanceParseMetadataTsv(const char* ptr, const string& what);

string EncodeLanceMetadataValue(const string& value);

string DecodeLanceMetadataValue(const string& value);

LanceNamedFieldStats* LanceListNamedFieldStats(void* dataset, size_t& count);

LanceFragmentStats* LanceListFragmentStats(void* dataset, size_t& count);

string LanceTakeFfiString(const char* ptr);

inline vector<const char*> LanceStringPointerArray(const vector<string>& values) {
  vector<const char*> pointers;
  pointers.reserve(values.size());
  for (const auto& value : values) {
    pointers.push_back(value.c_str());
  }
  return pointers;
}

inline void LanceEmitRowCount(DataChunk& output, int64_t rows) {
  output.SetChildCardinality(1);
  output.data[0].SetValue(0, Value::BIGINT(rows));
}

void LanceFreeFfiString(const char* ptr);

vector<string> LanceSplitFfiLines(const char* ptr);

vector<pair<string, string>> LanceParseFfiTsvRows(const char* ptr);

void LancePersistConstraints(void* dataset, const vector<unique_ptr<Constraint>>& constraints);

std::optional<string> LanceReadTableComment(void* dataset);

unordered_map<string, string> LanceReadColumnMetadata(void* dataset, const string& column);

std::optional<string> LanceReadColumnComment(void* dataset, const string& column);

void LanceApplyTableCommentMetadata(void* dataset, CatalogEntry& entry);

void LanceUpdateTableComment(void* dataset, const string& display_uri, const Value& comment);

void LanceUpdateColumnComment(void* dataset, const string& display_uri, const string& column,
                              const Value& comment);

vector<string> LancePrimaryKeyColumns(const vector<unique_ptr<Constraint>>& constraints);

void LanceInitializeMemWalForNewTable(void* dataset, const vector<string>& primary_key_columns);

string LanceMemWalCompactionOptionsJson(bool retain_source_sstables = false);

void LanceCompactMemWalBeforeIndex(void* dataset, bool retain_source_sstables = false);

vector<bool> LanceColumnNullability(const ColumnList& columns,
                                    const vector<unique_ptr<Constraint>>& constraints);

void LanceApplyColumnNullability(ArrowSchema& schema, const vector<bool>& nullable);

void LancePopulateColumnsFromDataset(ClientContext& context, void* dataset, ColumnList& out_columns,
                                     vector<unique_ptr<Constraint>>* out_constraints,
                                     vector<string>* out_coerced_columns);

void LancePopulateColumnsFromArrowSchema(ClientContext& context, ArrowSchema& schema,
                                         ColumnList& out_columns,
                                         vector<string>* out_coerced_columns);

LanceDatasetHandle LanceOpenPathDataset(ClientContext& context, const string& path);

int64_t LanceDatasetLatestVersion(ClientContext& context, const string& path);

LanceDatasetHandle LanceOpenResolvedDataset(ClientContext& context, const string& open_path,
                                            const vector<string>& option_keys,
                                            const vector<string>& option_values);

LanceDatasetHandle LanceOpenResolvedDatasetAtVersion(ClientContext& context,
                                                     const string& open_path, uint64_t version,
                                                     const vector<string>& option_keys,
                                                     const vector<string>& option_values);

string LanceSuccessText(const string& prefix, const string& reason);

inline ClientProperties LanceStorageClientProperties(ClientProperties props) {
  props.time_zone = "UTC";
  props.arrow_lossless_conversion = true;
  return props;
}

bool TryExtractLanceRowIds(Vector& rowid_vec, idx_t count, vector<uint64_t>& out_row_ids,
                           string& out_error);

}  // namespace hyleon::storage
