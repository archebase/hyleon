#pragma once

#include "delegates.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/metadata/metadata_store.hpp"

#include <libpq-fe.h>
#include <postgres_ext.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyleon::metadata {

using ParamList = std::vector<std::optional<std::string>>;

inline constexpr const char* kUniqueViolationSqlState = "23505";

std::string PostgresIntegerArray(const std::vector<int64_t>& values);

std::optional<std::string> Text(const std::string& value);

std::optional<std::string> Number(int64_t value);

std::optional<std::string> Boolean(bool value);

class PgResult {
public:
  PgResult(PGresult* result) : result_(result) {}
  PgResult(const PgResult&) = delete;
  PgResult& operator=(const PgResult&) = delete;
  PgResult(PgResult&& other) noexcept : result_(other.result_) {
    other.result_ = nullptr;
  }
  PgResult& operator=(PgResult&&) = delete;

  ~PgResult() {
    if (result_ != nullptr) {
      PQclear(result_);
    }
  }

  [[nodiscard]] int Rows() const {
    if (result_ == nullptr) {
      return 0;
    }
    return PQntuples(result_);
  }

  [[nodiscard]] std::string TextAt(int64_t row, int column) const {
    if (result_ == nullptr) {
      return {};
    }
    const auto row_index = static_cast<int>(row);
    if (PQgetisnull(result_, row_index, column) != 0) {
      return {};
    }
    return {PQgetvalue(result_, row_index, column)};
  }

  [[nodiscard]] int64_t Int64At(int64_t row, int column,
                                std::string_view where = "a read result") const {
    const auto value = TextAt(row, column);
    return value.empty() ? 0 : ParseMetadataInteger(value, where);
  }

  [[nodiscard]] bool BooleanAt(int64_t row, int column,
                               std::string_view where = "a read result") const {
    const auto value = TextAt(row, column);
    if (value == "t" || value == "true") {
      return true;
    }
    if (value == "f" || value == "false") {
      return false;
    }
    if (value.empty()) {
      return false;
    }
    throw MetadataError("metadata: " + std::string(where) + " holds '" + value +
                        "', which is not a boolean");
  }

  [[nodiscard]] bool ChangedRow(std::string_view statement = "the statement") const {
    if (result_ == nullptr) {
      return false;
    }
    const char* const tuples = PQcmdTuples(result_);
    if (tuples == nullptr || *tuples == '\0') {
      return false;
    }
    return ParseMetadataInteger(tuples, "the changed row count of " + std::string(statement)) > 0;
  }

  [[nodiscard]] bool IsDuplicate() const {
    if (result_ == nullptr) {
      return false;
    }
    const char* const state = PQresultErrorField(result_, PG_DIAG_SQLSTATE);
    if (state != nullptr && std::string(state) == kUniqueViolationSqlState) {
      return true;
    }
    const char* const message = PQresultErrorMessage(result_);
    return message != nullptr && IsUniqueConstraintViolation(message);
  }

  [[nodiscard]] std::string Error() const {
    if (result_ == nullptr) {
      return "the statement returned no result handle";
    }
    const char* const message = PQresultErrorMessage(result_);
    return message == nullptr ? "unknown error" : PgErrorText(message);
  }

private:
  PGresult* result_ = nullptr;
};

class PostgresMetadataStore final : public MetadataStoreDelegates<PostgresMetadataStore> {
public:
  explicit PostgresMetadataStore(const MetadataConfig& config);
  ~PostgresMetadataStore() override;
  void BeginSessionTransaction() override;
  void CommitSessionTransaction() override;
  void RollbackSessionTransaction() override;
  [[nodiscard]] bool InSessionTransaction() const;
  int64_t Initialize() override;
  std::vector<CatalogInfo> ListCatalogs() override;
  std::vector<CatalogInfo> ListAllCatalogs() override;
  CatalogTree ListCatalogTrees(bool include_dropped_catalogs, bool include_dropped_tables) override;
  bool GetCatalogById(int64_t catalog_id, CatalogInfo& catalog) override;
  bool GetDeletedCatalog(const std::string& name, CatalogInfo& catalog) override;
  bool GetSchemaById(int64_t schema_id, SchemaInfo& schema) override;
  std::vector<SchemaInfo> ListSchemas(int64_t catalog_id) override;
  std::vector<SchemaInfo> ListDroppedSchemas(int64_t catalog_id) override;
  bool GetDeletedSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema) override;
  bool GetDeletedTable(int64_t schema_id, const std::string& name, TableInfo& table) override;
  bool GetTableById(int64_t table_id, TableInfo& table) override;
  std::vector<TableInfo> ListTables(int64_t schema_id) override;
  std::vector<TableInfo> ListDroppedTables(int64_t schema_id) override;
  bool GetPartitionSpec(int64_t table_id, PartitionSpecInfo& spec) override;
  std::vector<PartitionInfo> ListPartitions(int64_t table_id) override;
  bool GetPartition(int64_t table_id, const std::string& name, PartitionInfo& partition) override;
  std::vector<StatisticsInfo> ListStatistics(int64_t table_id) override;
  bool GetIndexById(int64_t index_id, IndexInfo& index) override;
  bool GetIndexAtSnapshot(const std::string& name, int64_t snapshot_tsn, IndexInfo& index) override;
  bool GetIndexByIdAtSnapshot(int64_t index_id, int64_t snapshot_tsn, IndexInfo& index) override;
  std::vector<IndexInfo> ListIndexes(int64_t table_id) override;
  std::vector<IndexInfo> ListIndexesAtSnapshot(int64_t table_id, int64_t snapshot_tsn) override;
  std::vector<IndexInfo> ListIndexesForTable(int64_t table_id, bool include_deleted) override;
  std::vector<IndexInfo> ListDroppedIndexes(int64_t table_id) override;
  std::vector<IndexInfo> ListIndexes() override;
  std::vector<IndexInfo> ListAllIndexesAtSnapshot(int64_t snapshot_tsn) override;
  std::vector<IndexInfo> ListIndexes(bool include_deleted) override;
  std::vector<FunctionInfo> ListFunctions() override;
  WriteResult CreateRole(RoleInfo& role) override;
  bool GetRole(const std::string& name, RoleInfo& result) override;
  bool GetRoleById(int64_t id, RoleInfo& result) override;
  std::vector<RoleInfo> ListRoles() override;
  WriteResult AlterRole(const std::string& name, const RoleUpdate& update,
                        RoleInfo& result) override;
  WriteResult RenameRole(const std::string& name, const std::string& new_name,
                         RoleInfo& result) override;
  WriteResult DropRole(const std::string& name) override;
  WriteResult ReassignOwned(int64_t old_role_id, int64_t new_role_id) override;
  WriteResult DropOwned(int64_t role_id) override;
  WriteResult GrantRole(int64_t role_id, int64_t member_id, int64_t grantor_id,
                        RoleMemberInfo& result) override;
  WriteResult RevokeRole(int64_t role_id, int64_t member_id) override;
  std::vector<RoleMemberInfo> ListRoleMembers() override;
  std::vector<RoleMemberInfo> ListRoleMembersForMember(int64_t member_id) override;
  WriteResult GrantPrivilege(const PrivilegeInfo& privilege) override;
  WriteResult RevokePrivilege(std::string_view object_type, int64_t object_id, int64_t role_id,
                              std::string_view privilege) override;
  std::vector<PrivilegeInfo> ListPrivileges(std::string_view object_type,
                                            int64_t object_id) override;
  std::vector<PrivilegeInfo> ListPrivilegesForRole(int64_t role_id) override;
  WriteResult SetOwner(std::string_view object_type, int64_t object_id, int64_t owner_id) override;
  int64_t ClaimUnownedObjects(int64_t owner_id) override;
  WriteResult DeletePrivilegesForObject(std::string_view object_type, int64_t object_id) override;

private:
  struct ConnectionSlot {
    PGconn* handle = nullptr;
    bool leased = false;
  };

  struct ActiveConnection {
    PostgresMetadataStore* store = nullptr;
    ConnectionSlot* slot = nullptr;
  };

  static ActiveConnection& Active() {
    static thread_local ActiveConnection active;
    return active;
  }

  class ScopedConnection {
  public:
    ScopedConnection(PostgresMetadataStore* store, ConnectionSlot* slot)
        : store_(store), slot_(slot) {
      auto& active = Active();
      previous_store_ = active.store;
      previous_slot_ = active.slot;
      active.store = store;
      active.slot = slot;
    }
    ScopedConnection(const ScopedConnection&) = delete;
    ScopedConnection& operator=(const ScopedConnection&) = delete;
    ScopedConnection(ScopedConnection&& other) noexcept
        : store_(other.store_),
          slot_(other.slot_),
          previous_store_(other.previous_store_),
          previous_slot_(other.previous_slot_) {
      other.slot_ = nullptr;
    }
    ScopedConnection& operator=(ScopedConnection&&) = delete;
    ~ScopedConnection() {
      if (slot_ != nullptr) {
        auto& active = Active();
        active.store = previous_store_;
        active.slot = previous_slot_;
        store_->Return(slot_);
      }
    }

    [[nodiscard]] PGconn* Get() const {
      return slot_->handle;
    }

    [[nodiscard]] ConnectionSlot* Slot() const {
      return slot_;
    }

  private:
    PostgresMetadataStore* store_ = nullptr;
    ConnectionSlot* slot_ = nullptr;
    PostgresMetadataStore* previous_store_ = nullptr;
    ConnectionSlot* previous_slot_ = nullptr;
  };

  bool VisibleDatasetVersion(int64_t table_id, int64_t snapshot_tsn, int64_t& version) override;
  MetadataBackend Backend() const override;
  int64_t NextCommitTsn();
  bool LookupCatalogSchema(int64_t catalog_id, const std::string& name, int64_t snapshot_tsn,
                           SchemaInfo& result) override;
  bool LookupCatalogTable(int64_t schema_id, const std::string& name, int64_t snapshot_tsn,
                          TableInfo& result) override;
  void ListCatalogSchemas(int64_t catalog_id, int64_t snapshot_tsn,
                          std::vector<SchemaInfo>& out) override;
  void ListCatalogTables(int64_t schema_id, int64_t snapshot_tsn,
                         std::vector<TableInfo>& out) override;
  void PrepareTableWrite(const std::string& txid, int64_t snapshot_tsn,
                         const TransactionParticipant& participant) override;
  void SetParticipantWriteMode(const std::string& txid, int64_t table_id,
                               const std::string& write_mode) override;
  void ListTransactionMemWalArtifacts(
      const std::string& txid, std::vector<std::pair<std::string, std::string>>& out) override;
  int64_t AllocateTableId() override;
  int64_t AllocateSchemaId() override;
  void VisibleMemWalTransactions(int64_t table_id, int64_t snapshot_tsn,
                                 std::vector<std::string>& out) override;
  void VisibleMemWalRanges(int64_t table_id, int64_t snapshot_tsn,
                           std::vector<std::string>& out) override;
  void ListVisibleVersionHistory(int64_t table_id, std::vector<VisibleVersionRow>& out) override;
  void ListLedgerTablePaths(std::vector<std::pair<int64_t, std::string>>& out) override;
  void ClaimGcTasks(const std::string& owner, int64_t limit, int64_t ttl_seconds,
                    std::vector<GcTask>& out) override;
  void ListStaleTransactions(int64_t before_unix_seconds, std::vector<std::string>& out) override;
  bool SnapshotAtTime(int64_t unix_seconds, int64_t& snapshot_tsn) override;
  PgResult Read(const char* statement, const MetadataParams& params, std::string_view operation);
  MetadataWriteOutcome ExecuteWrite(std::string_view operation, const char* statement,
                                    const MetadataParams& params);
  bool ReadExists(const char* probe, const MetadataParams& params,
                  std::string_view operation = "check whether a row is present");
  static std::optional<std::string> CatalogIdArray(const std::vector<int64_t>& catalog_ids);
  static ParamList Params(const MetadataParams& params);
  static const char* TransactionBeginStatement();
  static std::string StatementFailurePrefix(std::string_view operation);
  [[nodiscard]] PGconn* Conn();
  [[nodiscard]] MetadataTransactionState TransactionState();
  [[nodiscard]] std::string PgErrorMessage();
  [[nodiscard]] static std::string PgSqlState(PGresult* result);
  [[nodiscard]] static ::hyleon::common::FailureReport PgFailure(std::string_view sqlstate,
                                                                 const std::string& detail);
  ::hyleon::common::FailureReport CleanupTransaction();
  ::hyleon::common::FailureReport RollbackTransaction();
  bool TryExecute(const std::string& sql, std::string& failure);
  bool TryExecuteCommit(std::string& failure);
  bool ReadCatalog(const std::string& name, CatalogInfo& catalog);
  bool ReadSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema);
  bool ReadTable(int64_t schema_id, const std::string& name, TableInfo& table);
  bool ReadTableById(int64_t table_id, TableInfo& table);
  bool RenameRow(int64_t table_id, const std::string& name, int64_t expected_version);
  PgResult Run(const std::string& sql, const ParamList* parameters, bool allow_duplicate,
               std::string_view operation = {});
  bool ColumnPresent(const char* table, const char* column);
  bool ReadIndex(const std::string& name, IndexInfo& index);
  bool ReadFunction(const std::string& name, FunctionInfo& result);
  PgResult Query(const std::string& sql, const ParamList& parameters);
  void Execute(const std::string& sql);
  int64_t CountRow(const std::string& sql);
  static PGconn* ConnectFirst(const std::string& dsn);
  ScopedConnection Acquire();
  void Return(ConnectionSlot* slot);
  [[nodiscard]] std::string BrokenReason() const;
  void SetBrokenReason(const std::string& reason);

  template <class Backend>
  friend TableUpdateResult hyleon::metadata::SwapTablesOf(Backend& backend, int64_t first_id,
                                                          int64_t second_id, int64_t first_version,
                                                          int64_t second_version);

  template <class Backend, class Body>
  friend void hyleon::metadata::RunMetadataTransaction(Backend& backend, Body&& body);

  template <class Backend>
  friend struct hyleon::metadata::MetadataWrites;

  template <class Backend>
  friend struct hyleon::metadata::TransactionLifecycle;

  friend struct hyleon::metadata::MetadataStoreDelegates<PostgresMetadataStore>;

  std::mutex pool_mutex_;
  std::condition_variable pool_available_;
  std::vector<std::unique_ptr<ConnectionSlot>> connections_;
  std::string dsn_;
  mutable std::mutex broken_mutex_;
  std::string broken_reason_;
  bool session_transaction_ = false;
};

}
