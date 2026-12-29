#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace hyleon::metadata {

class MetadataError : public std::runtime_error {
public:
  explicit MetadataError(const std::string& message) : std::runtime_error(message) {}
  MetadataError(const std::string& message, std::string_view sqlstate)
      : std::runtime_error(message), sqlstate_(sqlstate) {}

  [[nodiscard]] const std::string& sqlstate() const {
    return sqlstate_;
  }

private:
  std::string sqlstate_;
};

enum class MetadataBackend : uint8_t { Duckdb, Postgres };

inline constexpr int64_t kMetadataSchemaVersion = 11;

struct MetadataConfig {
  MetadataBackend backend = MetadataBackend::Duckdb;
  std::string path;
  std::string dsn;
  int64_t pool_size = 8;
};

enum class CatalogStorage : uint8_t { Local, Remote };

enum class CatalogOwnership : uint8_t { Managed, ReadWrite, ReadOnly };

struct RoleInfo {
  int64_t id = 0;
  std::string name;
  bool superuser = false;
  bool can_login = false;
  std::string password_verifier;
  std::string created_at;
  std::string updated_at;
};

struct RoleUpdate {
  std::optional<bool> superuser;
  std::optional<bool> can_login;
  std::optional<std::string> password_verifier;
  bool clear_password = false;
};

struct RoleMemberInfo {
  int64_t id = 0;
  int64_t role_id = 0;
  int64_t member_id = 0;
  int64_t grantor_id = 0;
};

struct PrivilegeInfo {
  std::string object_type;
  int64_t object_id = 0;
  int64_t role_id = 0;
  std::string privilege;
  int64_t grantor_id = 0;
};

struct CatalogInfo {
  int64_t id = 0;
  std::string name;
  std::string location;
  CatalogStorage storage = CatalogStorage::Local;
  CatalogOwnership ownership = CatalogOwnership::Managed;
  std::string endpoint;
  bool deleted = false;
  std::string purge_started_at;
  std::string created_at;
  std::string updated_at;
  int64_t owner_id = 0;

  [[nodiscard]] bool ReadOnly() const {
    return ownership == CatalogOwnership::ReadOnly;
  }
};

struct SchemaInfo {
  int64_t id = 0;
  int64_t catalog_id = 0;
  std::string name;
  std::string location;
  bool deleted = false;
  std::string purge_started_at;
  int64_t owner_id = 0;
};

struct PartitionSpecInfo {
  int64_t table_id = 0;
  std::string partition_column;
  std::string partition_method;
  std::string spec_json;
  std::string created_at;
  std::string updated_at;
};

struct PartitionInfo {
  int64_t table_id = 0;
  std::string partition_name;
  int64_t lower_bound = 0;
  int64_t upper_bound = 0;
  std::string location;
  int64_t dataset_version = 0;
  int64_t row_count = 0;
  int64_t fragment_count = 0;
  std::string status = "ACTIVE";
  std::string created_at;
  std::string updated_at;
};

struct TableInfo {
  int64_t id = 0;
  int64_t schema_id = 0;
  std::string name;
  std::string location;
  int64_t version = 0;
  std::string snapshot_id;
  bool deleted = false;
  int64_t statistics_retention = 0;
  std::string purge_started_at;
  int64_t dataset_version = 0;
  std::string fragments_json;
  std::string catalog_fragments_json;
  int64_t fragments_version = 0;
  int64_t owner_id = 0;
};

struct IndexInfo {
  int64_t id = 0;
  int64_t table_id = 0;
  std::string name;
  std::string index_type;
  std::string columns_json;
  std::string params_json;
  int64_t rows_indexed = 0;
  int64_t size_bytes = 0;
  std::string details_json;
  bool deleted = false;
  int64_t version = 0;
  std::string created_at;
  std::string updated_at;
  int64_t dataset_version = 0;
  std::string metadata_json;
  std::string covered_fragments_json;
  std::string uncovered_fragments_json;
};

enum class TableUpdateResult : uint8_t { Updated, VersionConflict, NameTaken, NotFound };

enum class WriteResult : uint8_t {
  Changed,
  Unchanged,
  Duplicate,
  NotFound,
};

struct FunctionInfo {
  int64_t id = 0;
  std::string name;
  std::string argument_types;
  std::string return_type;
  std::string library;
  std::string content_digest;
  bool disabled = false;
  std::string restore_error;
  std::string created_at;
};

struct StatisticsInfo {
  int64_t table_id = 0;
  std::string snapshot_id;
  int64_t row_count = 0;
  std::string columns_json;
  std::string collected_at;
};

struct TransactionParticipant {
  int64_t table_id = 0;
  int64_t base_version = 0;
  int64_t new_version = 0;
  std::string path;
  bool memwal = false;
  std::string memwal_ranges;
  std::string write_mode = "base_write";
  bool maintenance_compaction = false;
  int64_t maintenance_cutoff_tsn = 0;
};

struct DdlOperation {
  std::string action;
  int64_t table_id = 0;
  int64_t schema_id = 0;
  int64_t catalog_id = 0;
  std::string name;
  std::string new_name;
  std::string location;
  std::string path;
  int64_t dataset_version = 0;
  std::string index_type;
  std::string columns_json;
  std::string params_json;
  std::string details_json;
  bool replace_existing = false;
  int64_t index_id = 0;
  int64_t index_version = 0;
  int64_t owner_id = 0;
};

struct VisibleVersionRow {
  int64_t commit_tsn = 0;
  int64_t dataset_version = 0;
  std::string path;
  std::string transaction_id;
  std::string memwal_ranges;
  std::string base_publication_kind;
  std::string write_mode;
  int64_t maintenance_cutoff_tsn = 0;
};

struct GcTask {
  int64_t task_id = 0;
  std::string kind;
  int64_t table_id = 0;
  std::string path;
  int64_t dataset_version = 0;
  std::string payload;
  int64_t attempts = 0;
  std::string claimed_by;
  int64_t claim_expires_at_unix_seconds = 0;
};

inline constexpr int64_t kStatisticsRetentionPerTable = 8;

inline constexpr int64_t kStatisticsRetentionInherit = 0;

inline constexpr int64_t kMinimumStatisticsRetention = 1;

inline constexpr int64_t kMaximumStatisticsRetention = 100;

enum class MetadataParamKind : uint8_t { Text, Integer, Boolean };

struct MetadataParam {
  MetadataParamKind kind = MetadataParamKind::Text;
  std::string text;
  int64_t integer = 0;
  bool boolean = false;
};

using MetadataParams = std::vector<MetadataParam>;

struct CatalogTree {
  std::vector<CatalogInfo> catalogs;
  std::vector<SchemaInfo> schemas;
  std::vector<TableInfo> tables;

  [[nodiscard]] const SchemaInfo* FindSchema(const std::string& name) const;
  [[nodiscard]] const TableInfo* FindTable(int64_t schema_id, const std::string& name) const;
};

struct MetadataStatementCounts {
  int64_t statements = 0;
  int64_t prepares = 0;
  int64_t reuse = 0;
};

inline constexpr std::string_view kMetadataStatementCountersVariable =
    "HYLEON_METADATA_STATEMENT_COUNTERS";

inline constexpr std::string_view kMetadataKeepResultVariable = "HYLEON_METADATA_KEEP_RESULT";

class MetadataStatementCounters {
public:
  MetadataStatementCounters() = default;
  ~MetadataStatementCounters() = default;

  MetadataStatementCounters(const MetadataStatementCounters&) = delete;
  MetadataStatementCounters& operator=(const MetadataStatementCounters&) = delete;
  MetadataStatementCounters(MetadataStatementCounters&&) = delete;
  MetadataStatementCounters& operator=(MetadataStatementCounters&&) = delete;

  static void Enable();
  static void Reset();
  [[nodiscard]] static MetadataStatementCounts Read();
};

class MetadataStore {
public:
  MetadataStore() = default;
  virtual ~MetadataStore() = default;
  MetadataStore(const MetadataStore&) = delete;
  MetadataStore& operator=(const MetadataStore&) = delete;
  MetadataStore(MetadataStore&&) = delete;
  MetadataStore& operator=(MetadataStore&&) = delete;

  virtual int64_t Initialize() = 0;
  [[nodiscard]] virtual MetadataBackend Backend() const = 0;

  virtual void BeginSessionTransaction() = 0;
  virtual void CommitSessionTransaction() = 0;
  virtual void RollbackSessionTransaction() = 0;

  virtual std::vector<CatalogInfo> ListCatalogs() = 0;
  virtual std::vector<CatalogInfo> ListAllCatalogs() = 0;
  virtual CatalogTree ListCatalogTrees(bool include_dropped_catalogs,
                                       bool include_dropped_tables) = 0;
  virtual bool GetCatalog(const std::string& name, CatalogInfo& result) = 0;
  virtual bool GetCatalogById(int64_t catalog_id, CatalogInfo& result) = 0;
  virtual WriteResult CreateCatalog(const std::string& name, const std::string& location,
                                    CatalogStorage storage, CatalogOwnership ownership,
                                    const std::string& endpoint, CatalogInfo& result,
                                    int64_t owner_id = 0) = 0;
  virtual WriteResult DropCatalog(const std::string& name) = 0;
  virtual bool GetDeletedCatalog(const std::string& name, CatalogInfo& result) = 0;
  virtual WriteResult RestoreCatalog(const std::string& name,
                                     const std::optional<std::string>& new_name,
                                     CatalogInfo& result) = 0;
  virtual WriteResult BeginPurgeCatalog(const std::string& name) = 0;
  virtual WriteResult PurgeCatalog(const std::string& name) = 0;
  virtual bool GetSchema(int64_t catalog_id, const std::string& name, SchemaInfo& result) = 0;
  virtual bool GetSchemaById(int64_t schema_id, SchemaInfo& result) = 0;
  virtual bool GetDeletedSchema(int64_t catalog_id, const std::string& name,
                                SchemaInfo& result) = 0;
  virtual std::vector<SchemaInfo> ListSchemas(int64_t catalog_id) = 0;
  virtual std::vector<SchemaInfo> ListDroppedSchemas(int64_t catalog_id) = 0;
  virtual WriteResult CreateSchema(int64_t catalog_id, const std::string& name,
                                   const std::string& location, SchemaInfo& result,
                                   int64_t owner_id = 0) = 0;
  virtual WriteResult DropSchema(int64_t catalog_id, const std::string& name) = 0;
  virtual WriteResult RestoreSchema(int64_t catalog_id, const std::string& name,
                                    const std::optional<std::string>& new_name,
                                    SchemaInfo& result) = 0;
  virtual WriteResult BeginPurgeSchema(int64_t catalog_id, const std::string& name) = 0;
  virtual WriteResult PurgeSchema(int64_t catalog_id, const std::string& name) = 0;

  virtual bool GetTable(int64_t schema_id, const std::string& name, TableInfo& result) = 0;
  virtual bool GetDeletedTable(int64_t schema_id, const std::string& name, TableInfo& result) = 0;
  virtual bool GetTableById(int64_t table_id, TableInfo& result) = 0;
  virtual std::vector<TableInfo> ListTables(int64_t schema_id) = 0;
  virtual std::vector<TableInfo> ListDroppedTables(int64_t schema_id) = 0;
  virtual WriteResult CreateTable(int64_t schema_id, const std::string& name,
                                  const std::string& location, const std::string& snapshot_id,
                                  TableInfo& result, int64_t owner_id = 0) = 0;
  virtual WriteResult CreatePartitionSpec([[maybe_unused]] const PartitionSpecInfo& spec) {
    throw MetadataError("metadata: partition specifications are not implemented by this backend");
  }
  virtual bool GetPartitionSpec([[maybe_unused]] int64_t table_id,
                                [[maybe_unused]] PartitionSpecInfo& result) {
    throw MetadataError("metadata: partition specifications are not implemented by this backend");
  }
  virtual WriteResult AddPartition([[maybe_unused]] const PartitionInfo& partition) {
    throw MetadataError("metadata: partition records are not implemented by this backend");
  }
  virtual bool GetPartition([[maybe_unused]] int64_t table_id,
                            [[maybe_unused]] const std::string& name,
                            [[maybe_unused]] PartitionInfo& result) {
    throw MetadataError("metadata: partition records are not implemented by this backend");
  }
  virtual std::vector<PartitionInfo> ListPartitions([[maybe_unused]] int64_t table_id) {
    throw MetadataError("metadata: partition records are not implemented by this backend");
  }
  virtual WriteResult UpdatePartitionVersion([[maybe_unused]] int64_t table_id,
                                             [[maybe_unused]] const std::string& name,
                                             [[maybe_unused]] int64_t dataset_version,
                                             [[maybe_unused]] int64_t row_count,
                                             [[maybe_unused]] int64_t fragment_count,
                                             [[maybe_unused]] int64_t expected_version) {
    throw MetadataError("metadata: partition records are not implemented by this backend");
  }
  virtual WriteResult UpdateTableCatalogFragments(int64_t table_id,
                                                  const std::string& fragments_json,
                                                  int64_t fragments_version,
                                                  int64_t expected_fragments_version) = 0;

  virtual WriteResult ReplaceTable(int64_t schema_id, const std::string& name,
                                   const std::string& location, const std::string& snapshot_id,
                                   TableInfo& result, int64_t owner_id = 0) = 0;
  virtual WriteResult DropTable(int64_t schema_id, const std::string& name) = 0;
  virtual TableUpdateResult RestoreTable(int64_t schema_id, const std::string& name,
                                         const std::optional<std::string>& new_name,
                                         TableInfo& result) = 0;
  virtual WriteResult BeginPurgeTable(int64_t schema_id, const std::string& name) = 0;
  virtual WriteResult PurgeTable(int64_t schema_id, const std::string& name) = 0;
  virtual TableUpdateResult RenameTable(int64_t table_id, const std::string& new_name,
                                        int64_t expected_version) = 0;
  virtual TableUpdateResult SwapTables(int64_t first_id, int64_t second_id, int64_t first_version,
                                       int64_t second_version) = 0;
  virtual TableUpdateResult MoveTable(int64_t table_id, int64_t new_schema_id,
                                      const std::string& new_location,
                                      int64_t expected_version) = 0;
  virtual WriteResult UpdateTableSnapshot(int64_t table_id, const std::string& snapshot_id,
                                          int64_t expected_version) = 0;
  virtual WriteResult UpdateTableFragments(int64_t table_id, int64_t dataset_version,
                                           const std::string& fragments_json,
                                           int64_t expected_version) = 0;
  virtual TableUpdateResult SetStatisticsRetention(int64_t table_id, int64_t retention,
                                                   int64_t expected_version) = 0;

  virtual WriteResult CreateRole(RoleInfo& role) = 0;
  virtual bool GetRole(const std::string& name, RoleInfo& result) = 0;
  virtual bool GetRoleById(int64_t id, RoleInfo& result) = 0;
  virtual std::vector<RoleInfo> ListRoles() = 0;
  virtual WriteResult AlterRole(const std::string& name, const RoleUpdate& update,
                                RoleInfo& result) = 0;
  virtual WriteResult RenameRole(const std::string& name, const std::string& new_name,
                                 RoleInfo& result) = 0;
  virtual WriteResult DropRole(const std::string& name) = 0;
  virtual WriteResult ReassignOwned(int64_t old_role_id, int64_t new_role_id) = 0;
  virtual WriteResult DropOwned(int64_t role_id) = 0;
  virtual WriteResult GrantRole(int64_t role_id, int64_t member_id, int64_t grantor_id,
                                RoleMemberInfo& result) = 0;
  virtual WriteResult RevokeRole(int64_t role_id, int64_t member_id) = 0;
  virtual std::vector<RoleMemberInfo> ListRoleMembers() = 0;
  virtual std::vector<RoleMemberInfo> ListRoleMembersForMember(int64_t member_id) = 0;
  virtual WriteResult GrantPrivilege(const PrivilegeInfo& privilege) = 0;
  virtual WriteResult RevokePrivilege(std::string_view object_type, int64_t object_id,
                                      int64_t role_id, std::string_view privilege) = 0;
  virtual std::vector<PrivilegeInfo> ListPrivileges(std::string_view object_type,
                                                    int64_t object_id) = 0;
  virtual std::vector<PrivilegeInfo> ListPrivilegesForRole(int64_t role_id) = 0;
  virtual WriteResult SetOwner(std::string_view object_type, int64_t object_id,
                               int64_t owner_id) = 0;
  virtual int64_t ClaimUnownedObjects(int64_t owner_id) = 0;
  virtual WriteResult DeletePrivilegesForObject(std::string_view object_type,
                                                int64_t object_id) = 0;

  virtual void UpsertStatistics(const StatisticsInfo& statistics,
                                int64_t retention = kStatisticsRetentionPerTable) = 0;
  virtual std::vector<StatisticsInfo> ListStatistics(int64_t table_id) = 0;

  virtual WriteResult CreateIndex(const IndexInfo& index, IndexInfo& result) = 0;
  virtual bool GetIndex(const std::string& name, IndexInfo& result) = 0;
  virtual bool GetIndexById(int64_t index_id, IndexInfo& result) = 0;
  virtual bool GetIndexAtSnapshot(const std::string& name, int64_t snapshot_tsn,
                                  IndexInfo& result) = 0;
  virtual bool GetIndexByIdAtSnapshot(int64_t index_id, int64_t snapshot_tsn,
                                      IndexInfo& result) = 0;
  virtual std::vector<IndexInfo> ListIndexes(int64_t table_id) = 0;
  virtual std::vector<IndexInfo> ListIndexesAtSnapshot(int64_t table_id, int64_t snapshot_tsn) = 0;
  virtual std::vector<IndexInfo> ListIndexesForTable(int64_t table_id, bool include_deleted) = 0;
  virtual std::vector<IndexInfo> ListDroppedIndexes(int64_t table_id) = 0;
  virtual std::vector<IndexInfo> ListIndexes() = 0;
  virtual std::vector<IndexInfo> ListAllIndexesAtSnapshot(int64_t snapshot_tsn) = 0;
  virtual std::vector<IndexInfo> ListIndexes(bool include_deleted) = 0;
  virtual WriteResult DropIndex(int64_t index_id, int64_t expected_version) = 0;
  virtual WriteResult UpdateIndex(int64_t index_id, int64_t rows_indexed, int64_t size_bytes,
                                  const std::string& details_json, int64_t expected_version) = 0;
  virtual WriteResult UpdateIndexMetadata(int64_t index_id, int64_t rows_indexed,
                                          int64_t size_bytes, const std::string& details_json,
                                          int64_t dataset_version, const std::string& metadata_json,
                                          const std::string& covered_fragments_json,
                                          const std::string& uncovered_fragments_json,
                                          int64_t expected_version) = 0;

  virtual bool GetFunction(const std::string& name, FunctionInfo& result) = 0;
  virtual std::vector<FunctionInfo> ListFunctions() = 0;
  virtual WriteResult UpsertFunction(const FunctionInfo& function) = 0;
  virtual WriteResult SetFunctionDisabled(const std::string& name, bool disabled) = 0;
  virtual WriteResult SetFunctionRestoreError(const std::string& name,
                                              const std::string& error) = 0;

  virtual bool VisibleDatasetVersion(int64_t table_id, int64_t snapshot_tsn, int64_t& version) = 0;
  virtual void PrepareTransaction(const std::string& txid, int64_t snapshot_tsn,
                                  const std::vector<TransactionParticipant>& participants) = 0;
  virtual int64_t CommitPreparedTransaction(
      const std::string& txid, const std::vector<TransactionParticipant>& participants,
      const std::vector<DdlOperation>& ddl_operations = {}) = 0;
  virtual int64_t CommitImplicitTransaction(const std::string& txid, int64_t snapshot_tsn,
                                            const std::vector<TransactionParticipant>& participants,
                                            const std::vector<DdlOperation>& ddl_operations = {}) {
    for (const auto& participant : participants) {
      PrepareTableWrite(txid, snapshot_tsn, participant);
    }
    return CommitPreparedTransaction(txid, participants, ddl_operations);
  }
  virtual void AbortPreparedTransaction(const std::string& txid) = 0;
  virtual int64_t GcWatermark(int64_t retention_seconds) = 0;
  virtual bool LatestVisibleCommitTsn(int64_t table_id, int64_t& commit_tsn) = 0;
  virtual int64_t CurrentCommitTsn() = 0;
  virtual bool LookupCatalogSchema(int64_t catalog_id, const std::string& name,
                                   int64_t snapshot_tsn, SchemaInfo& result) = 0;
  virtual bool LookupCatalogTable(int64_t schema_id, const std::string& name, int64_t snapshot_tsn,
                                  TableInfo& result) = 0;
  virtual void ListCatalogSchemas(int64_t catalog_id, int64_t snapshot_tsn,
                                  std::vector<SchemaInfo>& out) = 0;
  virtual void ListCatalogTables(int64_t schema_id, int64_t snapshot_tsn,
                                 std::vector<TableInfo>& out) = 0;
  virtual void PrepareTableWrite(const std::string& txid, int64_t snapshot_tsn,
                                 const TransactionParticipant& participant) = 0;
  virtual void UpdateTableWriteVersion(const std::string& txid, int64_t table_id,
                                       int64_t new_version) = 0;
  virtual void UpdateParticipantMemWalArtifacts(const std::string& txid, int64_t table_id,
                                                const std::string& artifacts) = 0;
  virtual void SetParticipantWriteMode(const std::string& txid, int64_t table_id,
                                       const std::string& write_mode) = 0;
  virtual void ListTransactionMemWalArtifacts(
      const std::string& txid, std::vector<std::pair<std::string, std::string>>& out) = 0;
  virtual void RecordDatasetBaseline(int64_t table_id, int64_t dataset_version,
                                     const std::string& path) = 0;
  virtual int64_t AllocateTableId() = 0;
  virtual int64_t AllocateSchemaId() = 0;
  virtual void EnsureTransaction(const std::string& txid, int64_t snapshot_tsn) = 0;
  virtual void VisibleMemWalTransactions(int64_t table_id, int64_t snapshot_tsn,
                                         std::vector<std::string>& out) = 0;
  virtual void VisibleMemWalRanges(int64_t table_id, int64_t snapshot_tsn,
                                   std::vector<std::string>& out) = 0;
  virtual void ListVisibleVersionHistory(int64_t table_id, std::vector<VisibleVersionRow>& out) = 0;
  virtual void ListLedgerTablePaths(std::vector<std::pair<int64_t, std::string>>& out) = 0;
  virtual void RecordGcTask(const std::string& kind, int64_t table_id, const std::string& path,
                            int64_t dataset_version, const std::string& payload = "") = 0;
  virtual void ClaimGcTasks(const std::string& owner, int64_t limit, int64_t ttl_seconds,
                            std::vector<GcTask>& out) = 0;
  virtual void DeleteGcTask(int64_t task_id, const std::string& owner) = 0;
  virtual void FailGcTask(int64_t task_id, const std::string& owner) = 0;
  virtual void DeleteVisibilityBefore(int64_t table_id, int64_t before_commit_tsn,
                                      bool include_memwal) = 0;
  virtual void DeleteVisibilityThrough(int64_t table_id, int64_t through_commit_tsn,
                                       bool include_memwal) = 0;
  virtual void ListStaleTransactions(int64_t before_unix_seconds,
                                     std::vector<std::string>& out) = 0;
  virtual bool SnapshotAtTime(int64_t unix_seconds, int64_t& snapshot_tsn) = 0;
};

struct ResolvedTableEntry {
  CatalogInfo catalog;
  SchemaInfo schema;
  TableInfo table;
};

bool ResolveCatalogTable(MetadataStore& store, const std::string& catalog_name,
                         const std::string& schema_name, const std::string& table_name,
                         ResolvedTableEntry& result);

bool ResolveTableById(MetadataStore& store, int64_t table_id, ResolvedTableEntry& result);

std::unique_ptr<MetadataStore> CreateMetadataStore(const MetadataConfig& config);

std::string_view NameOf(MetadataBackend value);
std::string_view NameOf(CatalogStorage value);
std::string_view NameOf(CatalogOwnership value);

std::optional<MetadataBackend> ParseMetadataBackend(std::string_view text);
std::optional<CatalogStorage> ParseCatalogStorage(std::string_view text);
std::optional<CatalogOwnership> ParseCatalogOwnership(std::string_view text);

std::string AcceptableNames(MetadataBackend value);
std::string AcceptableNames(CatalogStorage value);
std::string AcceptableNames(CatalogOwnership value);

}
