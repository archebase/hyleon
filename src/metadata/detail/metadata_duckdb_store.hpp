#pragma once

#include "delegates.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "metadata_shared.hpp"

#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/exception.hpp>
#include <duckdb/common/shared_ptr_ipp.hpp>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/common/unique_ptr.hpp>
#include <duckdb/common/vector.hpp>
#include <duckdb/main/client_context.hpp>
#include <duckdb/main/config.hpp>
#include <duckdb/main/database.hpp>
#include <duckdb/main/db_instance_cache.hpp>
#include <duckdb/main/prepared_statement.hpp>
#include <duckdb/main/query_result.hpp>
#include <duckdb/main/result_format.hpp>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyleon::metadata {

class DuckConnection;

struct ConnectionSlot {
  [[nodiscard]] DuckConnection& Get() const {
    return *handle;
  }
  std::unique_ptr<DuckConnection> handle;
};

class DuckStatement {
public:
  DuckStatement(ConnectionSlot& owner, const char* statement_text);

  DuckStatement(const DuckStatement&) = delete;
  DuckStatement& operator=(const DuckStatement&) = delete;
  DuckStatement(DuckStatement&&) = default;
  DuckStatement& operator=(DuckStatement&&) = delete;
  ~DuckStatement();

  void BindText(int64_t index, const std::string& value);
  void BindInt64(int64_t index, int64_t value);
  void BindBoolean(int64_t index, bool value);
  void BindInt64List(int64_t index, const std::vector<int64_t>& values);

  bool Run();
  [[nodiscard]] int64_t Rows() const;
  std::string TextAt(int64_t row, int64_t column);
  int64_t Int64At(int64_t row, int64_t column, std::string_view where = "a read result");
  bool BooleanAt(int64_t row, int64_t column, std::string_view where = "a read result");
  bool ChangedRow(std::string_view statement = "the statement");
  bool IsDuplicate();
  std::string Error();
  ::hyleon::common::failure::FailureReport ErrorReport();

private:
  void Prepare();
  void Bind(int64_t index, duckdb::Value value);
  duckdb::Value ValueAt(int64_t row, int64_t column);

  DuckConnection* owner_;
  std::string statement_text_;
  duckdb::vector<duckdb::Value> values_;
  duckdb::unique_ptr<duckdb::QueryResult> result_;
};

class DuckConnection {
public:
  explicit DuckConnection(duckdb::DuckDB& database)
      : handle_(std::make_unique<duckdb::Connection>(database)) {}

  DuckConnection(DuckConnection&& other) noexcept = default;
  DuckConnection& operator=(DuckConnection&& other) noexcept = default;
  ~DuckConnection() = default;

  DuckConnection(const DuckConnection&) = delete;
  DuckConnection& operator=(const DuckConnection&) = delete;

  duckdb::Connection& Raw() {
    return *handle_;
  }

  duckdb::unique_ptr<duckdb::PreparedStatement>& PreparedFor(const std::string& statement_text) {
    const auto found = prepared_.find(statement_text);
    if (found != prepared_.end()) {
      return found->second;
    }
    NoteStatementPrepared();
    auto handle = handle_->Prepare(statement_text);
    auto& slot = prepared_[statement_text];
    slot = std::move(handle);
    return slot;
  }

  bool& Executed(const std::string& statement_text) {
    return executed_[statement_text];
  }

  void Replace(std::unique_ptr<duckdb::Connection> rebuilt) {
    prepared_.clear();
    executed_.clear();
    handle_ = std::move(rebuilt);
  }

private:
  std::unique_ptr<duckdb::Connection> handle_;
  std::map<std::string, duckdb::unique_ptr<duckdb::PreparedStatement>> prepared_;
  std::map<std::string, bool> executed_;
};

class DuckdbMetadataStore final : public MetadataStoreDelegates<DuckdbMetadataStore> {
public:
  explicit DuckdbMetadataStore(const MetadataConfig& config);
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
  bool GetPartitionSpec(int64_t table_id, PartitionSpecInfo& result) override;
  std::vector<PartitionInfo> ListPartitions(int64_t table_id) override;
  bool GetPartition(int64_t table_id, const std::string& name, PartitionInfo& result) override;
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
  class ScopedConnection {
  public:
    ScopedConnection(DuckdbMetadataStore* store, ConnectionSlot* slot)
        : store_(store), slot_(slot) {}
    ScopedConnection(const ScopedConnection&) = delete;
    ScopedConnection& operator=(const ScopedConnection&) = delete;
    ScopedConnection(ScopedConnection&& other) noexcept : store_(other.store_), slot_(other.slot_) {
      other.slot_ = nullptr;
    }
    ScopedConnection& operator=(ScopedConnection&&) = delete;
    ~ScopedConnection() {
      if (slot_ != nullptr) {
        DuckdbMetadataStore::Binding::Clear(store_);
        store_->Release();
      }
    }

    [[nodiscard]] DuckConnection& Get() const {
      return slot_->Get();
    }

  private:
    DuckdbMetadataStore* store_ = nullptr;
    ConnectionSlot* slot_ = nullptr;
  };

  [[nodiscard]] ConnectionSlot& Slot() const {
    ConnectionSlot* const slot = Binding::Slot(this);
    if (slot == nullptr) {
      throw MetadataError("metadata: a metadata statement ran without a borrowed connection");
    }
    return *slot;
  }

  ScopedConnection Acquire() {
    std::unique_lock<std::mutex> lock(pool_mutex_);
    pool_available_.wait(lock, [this] { return !leased_; });
    leased_ = true;
    lock.unlock();
    Binding::Set(this, &slot_);
    return {this, &slot_};
  }

  void Release() {
    std::lock_guard<std::mutex> const guard(pool_mutex_);
    leased_ = false;
    pool_available_.notify_one();
  }

  bool VisibleDatasetVersion(int64_t table_id, int64_t snapshot_tsn, int64_t& version) override;
  [[nodiscard]] MetadataBackend Backend() const override;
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
  void ListTransactionMemWalArtifacts(
      const std::string& txid, std::vector<std::pair<std::string, std::string>>& out) override;
  void SetParticipantWriteMode(const std::string& txid, int64_t table_id,
                               const std::string& write_mode) override;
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
  bool ReadCatalog(const std::string& name, CatalogInfo& catalog);
  bool ReadSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema);
  bool ReadTable(int64_t schema_id, const std::string& name, TableInfo& table);
  bool ReadTableById(int64_t table_id, TableInfo& table);
  bool RenameRow(int64_t table_id, const std::string& name, int64_t expected_version);
  bool ColumnPresent(const char* table, const char* column);
  bool ReadIndex(const std::string& name, IndexInfo& index);
  bool ReadFunction(const std::string& name, FunctionInfo& result);
  static void Require(DuckStatement& statement, std::string_view operation);
  DuckStatement Read(const char* statement, const MetadataParams& params,
                     std::string_view operation);
  MetadataWriteOutcome ExecuteWrite(std::string_view operation, const char* statement,
                                    const MetadataParams& params);
  bool ReadExists(const char* probe, const MetadataParams& params,
                  std::string_view operation = "check whether a row is present");
  static void BindParams(DuckStatement& statement, const MetadataParams& params);
  static const char* TransactionBeginStatement();
  [[nodiscard]] bool TransactionOpen() const;
  duckdb::Connection& Conn();
  bool RebuildConnection(std::string& failure);
  ::hyleon::common::failure::FailureReport CleanupTransaction();
  ::hyleon::common::failure::FailureReport RollbackTransaction();
  bool TryExecute(const std::string& statement_text, std::string& failure);
  bool TryExecuteCommit(std::string& failure);
  void Execute(const std::string& statement_text);
  int64_t CountRows(const char* statement_text);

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

  friend struct hyleon::metadata::MetadataStoreDelegates<DuckdbMetadataStore>;

  struct Bound {
    const DuckdbMetadataStore* store = nullptr;
    ConnectionSlot* slot = nullptr;
  };

  struct Binding {
    static Bound& ThreadBound() {
      thread_local Bound holder;
      return holder;
    }

    static void Set(DuckdbMetadataStore* store, ConnectionSlot* slot) {
      Bound& holder = ThreadBound();
      holder.store = store;
      holder.slot = slot;
    }

    static ConnectionSlot* Slot(const DuckdbMetadataStore* store) {
      const Bound& holder = ThreadBound();
      return holder.store == store ? holder.slot : nullptr;
    }

    static void Clear(DuckdbMetadataStore* store) {
      Bound& holder = ThreadBound();
      if (holder.store == store) {
        holder.store = nullptr;
        holder.slot = nullptr;
      }
    }
  };

  std::mutex pool_mutex_;
  std::condition_variable pool_available_;
  ConnectionSlot slot_;
  bool leased_ = false;
  bool session_transaction_ = false;
  duckdb::shared_ptr<duckdb::DuckDB> database_;
  std::string broken_reason_;
};

}
