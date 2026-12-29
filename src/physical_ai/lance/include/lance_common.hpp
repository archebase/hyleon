#pragma once

#include <array>
#include <optional>
#include <set>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/parser/column_list.hpp"
#include "duckdb/planner/table_filter.hpp"

#include "lance_cache_config.hpp"
#include "lance_ffi.hpp"
#include "lance_filter_ir.hpp"
#include "metadata/metadata_store.hpp"
#include "session_option.hpp"

namespace hyleon::metadata {
class MetadataError;
class MetadataStore;
}
namespace duckdb {

class LanceTableEntry;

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

static constexpr const char* LANCE_ROW_ID_COLUMN_NAME = "_rowid";

static constexpr const char* LANCE_DEFAULT_SCHEMA = "public";

static constexpr const char* LANCE_FIELD_DEFAULT_EXPR_METADATA_KEY = "duckdb_default_expr";

static constexpr const char* LANCE_SCHEMA_CONSTRAINTS_METADATA_KEY = "duckdb_constraints";

static constexpr const char* LANCE_FIELD_PRIMARY_KEY_POSITION_METADATA_KEY =
    "lance-schema:unenforced-primary-key:position";

static constexpr const char* LANCE_COMMENT_METADATA_KEY = "comment";

static constexpr uint32_t LANCE_MEM_WAL_PRIMARY_KEY_BUCKETS = 16;

static constexpr const char* LANCE_STRICT_UNIQUE_SETTING = "hyleon_strict_unique";

static constexpr const char* LANCE_INTERNAL_DATASET_VERSION_OPTION = "__hyleon_dataset_version";
static constexpr const char* LANCE_INTERNAL_MEMWAL_VISIBLE_OPTION = "__hyleon_memwal_visible_txids";
static constexpr const char* LANCE_INTERNAL_MEMWAL_OWN_TXID_OPTION = "__hyleon_memwal_own_txid";
static constexpr const char* LANCE_INTERNAL_MEMWAL_VISIBLE_RANGES_OPTION =
    "__hyleon_memwal_visible_ranges";

static constexpr const char* LANCE_OPTION_MAX_ROWS_PER_FILE = "lance_max_rows_per_file";
static constexpr const char* LANCE_OPTION_MAX_BYTES_PER_FILE = "lance_max_bytes_per_file";
static constexpr const char* LANCE_OPTION_BATCH_READAHEAD = "lance_batch_readahead";
static constexpr const char* LANCE_OPTION_FRAGMENT_READAHEAD = "lance_fragment_readahead";
static constexpr const char* LANCE_OPTION_SMALL_FRAGMENT_READAHEAD =
    "lance_small_fragment_readahead";
static constexpr const char* LANCE_OPTION_DEFERRED_MATERIALIZATION =
    "lance_deferred_materialization";

static constexpr int64_t LANCE_MAX_READAHEAD = 1048576;

inline const std::array<physical_ai::SessionOptionSpec, 7>& LANCE_OPTIONS() {
  static const std::array<physical_ai::SessionOptionSpec, 7> spec = {{
      {LANCE_OPTION_MAX_ROWS_PER_FILE, LogicalTypeId::UBIGINT,
       "Rows per fragment a Lance write produces (0 keeps the engine default)", Value::UBIGINT(0),
       0, physical_ai::SESSION_OPTION_UNBOUNDED},
      {LANCE_OPTION_MAX_BYTES_PER_FILE, LogicalTypeId::UBIGINT,
       "Bytes per data file a Lance write produces (0 keeps the engine "
       "default)",
       Value::UBIGINT(0), 0, physical_ai::SESSION_OPTION_UNBOUNDED},
      {LANCE_OPTION_BATCH_READAHEAD, LogicalTypeId::BIGINT,
       "Batches a Lance scan stream keeps in flight", Value::BIGINT(8), -1, LANCE_MAX_READAHEAD},
      {LANCE_OPTION_FRAGMENT_READAHEAD, LogicalTypeId::BIGINT,
       "Fragments the Lance dataset scanner prefetches", Value::BIGINT(2), -1, LANCE_MAX_READAHEAD},
      {LANCE_OPTION_SMALL_FRAGMENT_READAHEAD, LogicalTypeId::BIGINT,
       "Fragments the dataset scanner prefetches for a table whose fragments "
       "all hold at most "
       "16 rows",
       Value::BIGINT(64), -1, LANCE_MAX_READAHEAD},
      {LANCE_OPTION_DEFERRED_MATERIALIZATION, LogicalTypeId::BOOLEAN,
       "Enable deferred materialization for heavy columns when filter pushdown "
       "fails",
       Value::BOOLEAN(true), 0, physical_ai::SESSION_OPTION_UNBOUNDED},
      {LANCE_STRICT_UNIQUE_SETTING, LogicalTypeId::BOOLEAN,
       "Refuse an INSERT into a Lance table that declares a PRIMARY KEY or "
       "UNIQUE constraint "
       "unless "
       "the statement declares ON CONFLICT",
       Value::BOOLEAN(false), 0, physical_ai::SESSION_OPTION_UNBOUNDED},
  }};
  ;
  return spec;
}

inline const std::array<physical_ai::SessionOptionSpec, 2>& CACHE_OPTIONS() {
  static const std::array<physical_ai::SessionOptionSpec, 2> spec = {{
      {LANCE_OPTION_WRITER_CACHE_ENABLED, LogicalTypeId::BOOLEAN, "Enable the MemWAL writer cache",
       Value::BOOLEAN(true), 0, physical_ai::SESSION_OPTION_UNBOUNDED},
      {LANCE_OPTION_WRITER_CACHE_MAX_ENTRIES, LogicalTypeId::UBIGINT,
       "Maximum entries in the MemWAL writer cache", Value::UBIGINT(16), 1,
       physical_ai::SESSION_OPTION_UNBOUNDED},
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

bool LanceIsTableFilterHint(const TableFilter& filter);

void CheckLanceStatementIsAutoCommit(ClientContext& context);

string LanceDefaultCatalogName(ClientContext& context);

string LanceDefaultSchemaName(ClientContext& context, const string& catalog);

QualifiedName LanceQualifyTableName(ClientContext& context, const QualifiedName& name);

string LanceQualifiedNameText(const QualifiedName& name);

unordered_map<string, string> LanceParseMetadataTsv(const char* ptr, const string& what);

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

int64_t LanceResolveTableSnapshotVersion(ClientContext& context, const LanceTableEntry& table);

int64_t LanceEnsureTransactionSnapshot(ClientContext& context, Catalog& catalog,
                                       hyleon::metadata::MetadataStore& store);

int64_t LanceEnsureRegistrySnapshot(ClientContext& context, hyleon::metadata::MetadataStore& store);

void LanceAppendTableSnapshotOptions(ClientContext& context, const LanceTableEntry& table,
                                     vector<string>& option_keys, vector<string>& option_values);
bool LanceCanUseCachedDatasetHandle(ClientContext& context, const LanceTableEntry& table);
void LanceAppendRegistrySnapshotOptions(ClientContext& context, Catalog& catalog,
                                        hyleon::metadata::MetadataStore& store, int64_t table_id,
                                        vector<string>& option_keys, vector<string>& option_values);

int64_t LanceResolveTransactionTableVersion(ClientContext& context, Catalog& catalog,
                                            hyleon::metadata::MetadataStore& store,
                                            int64_t table_id);

void PublishLanceExplicitAppend(ClientContext& context, Catalog& catalog, string dataset_uri,
                                vector<string> option_keys, vector<string> option_values,
                                string cache_key, void* lance_transaction, int64_t table_id,
                                hyleon::metadata::MetadataStore* store, const string& write_mode,
                                const string& metadata_path);

int64_t LanceRecordDdlCreateTable(ClientContext& context, Catalog& catalog,
                                  hyleon::metadata::MetadataStore& store, int64_t schema_id,
                                  const string& name, const string& location, const string& path,
                                  const string& metadata_path, int64_t dataset_version);

void LanceRecordDdlDropTable(ClientContext& context, Catalog& catalog,
                             hyleon::metadata::MetadataStore& store, int64_t table_id,
                             int64_t schema_id, const string& name);
void LanceBeginTableAlter(ClientContext& context, Catalog& catalog,
                          hyleon::metadata::MetadataStore& store, int64_t table_id,
                          const string& path, const string& metadata_path, int64_t base_version);
void LanceReserveAppendOnlyMemWalBase(ClientContext& context, const LanceTableEntry& table);
string LanceCrossDatasetConflictMessage();
[[noreturn]] void ThrowLanceCrossDatasetConflict();
bool LanceIsMetadataConflict(const hyleon::metadata::MetadataError& error);
void LanceThrowIfOptimisticConflict(const string& message);
void LanceRefreshAutoCommitSnapshot(ClientContext& context, Catalog& catalog,
                                    hyleon::metadata::MetadataStore& store);
void LanceFinishTableAlter(ClientContext& context, Catalog& catalog, int64_t table_id,
                           int64_t new_version);

struct LanceTrackedTableAlter {
  Catalog* catalog = nullptr;
  int64_t table_id = 0;
  int64_t old_version = 0;
  bool tracked = false;

  int64_t Finish(ClientContext& context, const string& path) const;
  void Settle(ClientContext& context, const string& path) const;
};
LanceTrackedTableAlter LanceTrackedAlterOf(const LanceTableEntry& table);
LanceTrackedTableAlter LanceBeginTrackedTableAlter(ClientContext& context,
                                                   const LanceTableEntry& table);
LanceTrackedTableAlter LanceBeginTrackedTableAlter(ClientContext& context,
                                                   const LanceTableEntry& table, const string& path,
                                                   const string& metadata_path);
void LanceMarkTableMaintenanceCompaction(ClientContext& context, Catalog& catalog,
                                         hyleon::metadata::MetadataStore& store, int64_t table_id);
void LanceRecordDdlRenameTable(ClientContext& context, Catalog& catalog,
                               hyleon::metadata::MetadataStore& store, int64_t table_id,
                               int64_t schema_id, const string& old_name, const string& new_name,
                               const string& path, const string& metadata_path,
                               int64_t base_version);
int64_t LanceRecordDdlCreateSchema(ClientContext& context, Catalog& catalog,
                                   hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                                   const string& name, const string& location);
void LanceRecordDdlDropSchema(ClientContext& context, Catalog& catalog,
                              hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                              int64_t schema_id, const string& name);
void LanceRecordDdlCreateIndex(ClientContext& context, Catalog& catalog,
                               hyleon::metadata::MetadataStore& store, int64_t table_id,
                               const string& name, const string& index_type,
                               const string& columns_json, const string& params_json,
                               const string& details_json, bool replace_existing);
void LanceRecordDdlDropIndex(ClientContext& context, Catalog& catalog,
                             hyleon::metadata::MetadataStore& store, int64_t table_id,
                             int64_t index_id, int64_t index_version);
void LanceMarkIndexMetadataChanged(ClientContext& context, Catalog& catalog);
void LanceRecordDdlCreatedTable(ClientContext& context, const string& catalog_name,
                                const string& schema_name, const string& table_name,
                                const string& location, const string& path,
                                int64_t dataset_version);

void LanceRunTransactionGc(ClientContext& context, hyleon::metadata::MetadataStore& store);

string LanceSuccessText(const string& prefix, const string& reason);

string LanceNormalizeS3Scheme(const string& path);
string LanceNormalizeObjectOpenScheme(const string& path);

string LanceS3Bucket(const string& location);
string LanceEndpointWithBucket(const string& endpoint, const string& bucket);
string LanceEndpointWithoutBucket(const string& endpoint, const string& bucket);

void RegisterLanceDeploymentCredentials(ClientContext& context, const string& catalog_name,
                                        const string& location);

struct LanceObjectLocation {
  string uri;
  vector<string> keys;
  vector<string> values;

  [[nodiscard]] string Identity() const;
};

LanceObjectLocation ResolveLanceObjectLocation(ClientContext& context, const string& path);

string ReadLanceObject(const LanceObjectLocation& location);
string ReadLanceObjectRange(const LanceObjectLocation& location, uint64_t offset, uint64_t length);

uint64_t LanceObjectSize(const LanceObjectLocation& location);

void BuildStorageOptionPointerArrays(const vector<string>& option_keys,
                                     const vector<string>& option_values,
                                     vector<const char*>& out_key_ptrs,
                                     vector<const char*>& out_value_ptrs);

class LanceStorageOptionPointers {
public:
  LanceStorageOptionPointers() = default;
  LanceStorageOptionPointers(const vector<string>& option_keys,
                             const vector<string>& option_values) {
    BuildStorageOptionPointerArrays(option_keys, option_values, key_ptrs_, value_ptrs_);
  }

  const char** Keys() {
    return key_ptrs_.empty() ? nullptr : key_ptrs_.data();
  }
  const char** Values() {
    return value_ptrs_.empty() ? nullptr : value_ptrs_.data();
  }
  [[nodiscard]] idx_t Count() const {
    return key_ptrs_.size();
  }

private:
  vector<const char*> key_ptrs_;
  vector<const char*> value_ptrs_;
};

class LanceNamespaceAuthPointers {
public:
  LanceNamespaceAuthPointers(const string& bearer_token, const string& api_key,
                             const string& delimiter, const string& headers_tsv)
      : bearer_token_(bearer_token.empty() ? nullptr : bearer_token.c_str()),
        api_key_(api_key.empty() ? nullptr : api_key.c_str()),
        delimiter_(delimiter.empty() ? nullptr : delimiter.c_str()),
        headers_tsv_(headers_tsv.empty() ? nullptr : headers_tsv.c_str()) {}

  [[nodiscard]] const char* BearerToken() const {
    return bearer_token_;
  }
  [[nodiscard]] const char* ApiKey() const {
    return api_key_;
  }
  [[nodiscard]] const char* Delimiter() const {
    return delimiter_;
  }
  [[nodiscard]] const char* HeadersTsv() const {
    return headers_tsv_;
  }

private:
  const char* bearer_token_;
  const char* api_key_;
  const char* delimiter_;
  const char* headers_tsv_;
};

static constexpr uint64_t LANCE_DEFAULT_MAX_ROWS_PER_FILE = 1024ULL * 1024ULL;
static constexpr uint64_t LANCE_DEFAULT_MAX_ROWS_PER_GROUP = 1024ULL;
static constexpr uint64_t LANCE_DEFAULT_MAX_BYTES_PER_FILE = 512ULL * 1024ULL * 1024ULL;

void ResolveLanceNamespaceAuth(ClientContext& context, const string& endpoint,
                               const unordered_map<string, Value>& options,
                               string& out_bearer_token, string& out_api_key);
void ResolveLanceNamespaceAuth(ClientContext& context, const string& endpoint,
                               const named_argument_map_t& options, string& out_bearer_token,
                               string& out_api_key);
void ResolveLanceNamespaceAuthOverrides(const unordered_map<string, Value>& options,
                                        string& out_bearer_token, string& out_api_key);

unordered_map<string, Value> BuildNamespaceAuthOverrideOptions(const string& bearer_token_override,
                                                               const string& api_key_override);

struct LanceNamespaceTarget {
  string endpoint;
  string bearer_token;
  string api_key;
  string delimiter;
  string headers_tsv;
};

struct LanceNamespaceEndpointOptions {
  string endpoint;
  string delimiter;
  string headers_tsv;
  string bearer_token_override;
  string api_key_override;
};

LanceNamespaceTarget ResolveLanceNamespaceTarget(ClientContext& context,
                                                 const LanceNamespaceEndpointOptions& options);

struct LanceNamespaceTableDescription {
  string location;
  vector<string> option_keys;
  vector<string> option_values;
  string error;
};

bool TryLanceNamespaceListTables(ClientContext& context, const LanceNamespaceTarget& target,
                                 const string& namespace_id, vector<string>& out_tables,
                                 string& out_error);

bool TryLanceDirNamespaceListTables(ClientContext& context, const string& root,
                                    vector<string>& out_tables, string& out_error);

LanceDatasetHandle LanceOpenDatasetInNamespace(ClientContext& context,
                                               const LanceNamespaceTarget& target,
                                               const string& table_id, string& out_table_uri);

LanceDatasetHandle LanceOpenDatasetInDirNamespace(ClientContext& context, const string& root,
                                                  const string& table_id,
                                                  const vector<string>& option_keys,
                                                  const vector<string>& option_values,
                                                  string& out_table_uri);

LanceDatasetHandle LanceOpenDatasetInDirNamespaceWithoutSession(const string& root,
                                                                const string& table_id,
                                                                const vector<string>& option_keys,
                                                                const vector<string>& option_values,
                                                                string& out_table_uri);

bool TryLanceNamespaceDescribeTable(ClientContext& context, const LanceNamespaceTarget& target,
                                    const string& table_id, LanceNamespaceTableDescription& out);

bool TryLanceNamespaceCreateEmptyTable(ClientContext& context, const LanceNamespaceTarget& target,
                                       const string& table_id, LanceNamespaceTableDescription& out);

bool TryLanceNamespaceDropTable(ClientContext& context, const LanceNamespaceTarget& target,
                                const string& table_id, string& out_error);

void ThrowLanceNamespaceCreateTable(const LanceNamespaceTableDescription& description);

void ThrowLanceNamespaceDropTable(const string& error);

void ThrowLanceNamespaceDescribeTable(const string& error);

class LanceTableEntry;

class LanceResolvedStorageOptions {
public:
  explicit LanceResolvedStorageOptions(ClientContext& context, const string& path);
  static LanceResolvedStorageOptions ForTable(ClientContext& context, const LanceTableEntry& table);

  [[nodiscard]] const string& OpenPath() const {
    return open_path_;
  }
  [[nodiscard]] const string& DisplayUri() const {
    return display_uri_;
  }
  [[nodiscard]] const vector<string>& Keys() const {
    return keys_;
  }
  [[nodiscard]] const vector<string>& Values() const {
    return values_;
  }

private:
  friend class LanceTableStorageOptionsBuilder;

  LanceResolvedStorageOptions() = default;
  static LanceResolvedStorageOptions Built(string open_path, vector<string> keys,
                                           vector<string> values);

  string open_path_;
  string display_uri_;
  vector<string> keys_;
  vector<string> values_;
};

struct LanceNamespaceTableConfig;

string LanceDirectoryNamespaceDatasetUri(const LanceNamespaceTableConfig& cfg);

static constexpr const char* LANCE_CATALOG_OWNER_FILE = ".hyleon_catalog_owner";
static constexpr const char* LANCE_LEGACY_CATALOG_OWNER_FILE = ".alloy_catalog_owner";

enum class LanceDatasetPresence : uint8_t {
  READABLE,
  MISSING,
  UNREADABLE,
};

string NormalizeLanceStorageLocation(const string& uri);

bool LanceStorageLocationHoldsEntries(ClientContext& context, const string& uri);

bool IsLanceNamespaceServiceLocation(const string& uri);

struct LanceLocationEntry {
  string name;
  string path;
  bool is_directory = false;
};

vector<LanceLocationEntry> ListLanceLocation(ClientContext& context, const string& directory);

bool LanceStorageLocationFileExists(ClientContext& context, const string& path);

inline constexpr const char* LANCE_DELETING_MARKER_FILE = ".hyleon_deleting";
inline constexpr const char* LANCE_LEGACY_DELETING_MARKER_FILE = ".alloy_deleting";

int64_t LanceLocationTotalSize(ClientContext& context, const string& directory);

bool LanceStorageLocationMarkedForDeletion(ClientContext& context, const string& dataset);

void RegisterLanceLocationCredentials(ClientContext& context, const string& location);

struct LanceCatalogOwnership {
  string location;
  string owner;
};

bool TryReadLanceCatalogOwner(ClientContext& context, const string& uri, string& out_owner);

bool ClaimLanceStorageLocation(ClientContext& context, const LanceCatalogOwnership& owned);

void ReleaseLanceCatalogOwnership(ClientContext& context, const string& uri, const string& owner);

bool LanceStorageLocationsEqual(const string& resolved_left, const string& resolved_right);

bool LanceStorageLocationContains(const string& resolved_outer, const string& resolved_inner);

void PrunePreviousLanceVersions(ClientContext& context, const string& dataset_path,
                                const vector<string>& option_keys,
                                const vector<string>& option_values);

void RemoveLanceDatasetAt(ClientContext& context, const string& uri);
void RemoveLanceDatasetWithOptions(const string& path, const vector<string>& option_keys,
                                   const vector<string>& option_values);

void RemoveLanceCatalogDatasets(ClientContext& context, const LanceCatalogOwnership& owned,
                                const std::set<std::string>& keep);

LanceTableEntry* TryResolveLanceTableEntry(ClientContext& context, const string& input);

LanceTableEntry* TryAsLanceTableEntry(CatalogEntry& entry);

LanceTableEntry& RequireLanceTableEntry(TableCatalogEntry& table, const char* caller);

void RefuseCoercedColumnWrite(const LanceTableEntry& table, const char* operation);

void CheckLanceTableWritable(ClientContext& context, const string& input, const char* operation);

void CheckLanceDatasetPathWritable(ClientContext& context, const string& path,
                                   const char* operation);

int64_t ResolveLanceMetadataCatalogId(ClientContext& context, const string& catalog_name);
int64_t ResolveLanceMetadataSchemaId(ClientContext& context, const string& catalog_name,
                                     const string& schema_name);
int64_t ResolveLanceMetadataTableId(ClientContext& context, const string& catalog_name,
                                    const string& schema_name, const string& table_name);

void RequireLanceSchemaCreate(ClientContext& context, int64_t schema_id, const string& catalog_name,
                              const string& schema_name, const char* action);
void RequireLanceCatalogCreate(ClientContext& context, int64_t catalog_id,
                               const string& catalog_name, const char* action);
void RequireLanceTableOwner(ClientContext& context, int64_t table_id, const string& catalog_name,
                            const string& schema_name, const string& table_name,
                            const char* action);

void DropLanceMaterializedTableEntry(ClientContext& context, const std::string& catalog,
                                     const std::string& schema, const std::string& table);
void DropLanceMaterializedSchemaEntry(ClientContext& context, const std::string& catalog,
                                      const std::string& schema);

struct OwnedLanceDataset {
  hyleon::metadata::CatalogInfo catalog;
  hyleon::metadata::SchemaInfo schema;
  hyleon::metadata::TableInfo table;
};

void EnsureLanceOwnedDatasetsRemovable(ClientContext& context,
                                       hyleon::metadata::MetadataStore& store,
                                       const std::vector<OwnedLanceDataset>& datasets);

void RemoveLanceOwnedDatasets(ClientContext& context,
                              const std::vector<OwnedLanceDataset>& datasets);

LanceDatasetHandle LanceOpenTableDataset(ClientContext& context, const LanceTableEntry& table,
                                         string& out_display_uri, bool at_snapshot = true);

inline ClientProperties LanceStorageClientProperties(ClientProperties props) {
  props.time_zone = "UTC";
  props.arrow_lossless_conversion = true;
  return props;
}

bool TryExtractLanceRowIds(Vector& rowid_vec, idx_t count, vector<uint64_t>& out_row_ids,
                           string& out_error);

}
