#pragma once

#include "transaction_lifecycle.hpp"
#include "write_catalog.hpp"
#include "write_core.hpp"
#include "write_index.hpp"
#include "write_privileges.hpp"
#include "write_roles.hpp"
#include "write_table.hpp"
#include "write_transaction.hpp"

namespace hyleon::metadata {

template <class Derived>
struct MetadataStoreDelegates : public MetadataStore {
  using Writes = MetadataWrites<Derived>;
  using Lifecycle = TransactionLifecycle<Derived>;

  void BeginSessionTransaction() override {
    backend().BeginSessionTransaction();
  }

  void CommitSessionTransaction() override {
    backend().CommitSessionTransaction();
  }

  void RollbackSessionTransaction() override {
    backend().RollbackSessionTransaction();
  }

  WriteResult CreateCatalog(const std::string& name, const std::string& location,
                            CatalogStorage storage, CatalogOwnership ownership,
                            const std::string& endpoint, CatalogInfo& catalog,
                            int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::CreateCatalog(backend(), name, location, storage, ownership, endpoint, catalog,
                                 owner_id);
  }

  WriteResult DropCatalog(const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::DropCatalog(backend(), name);
  }

  WriteResult RestoreCatalog(const std::string& name, const std::optional<std::string>& new_name,
                             CatalogInfo& catalog) override {
    const auto lease = backend().Acquire();
    return Writes::RestoreCatalog(backend(), name, new_name, catalog);
  }

  WriteResult BeginPurgeCatalog(const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::BeginPurgeCatalog(backend(), name);
  }

  WriteResult PurgeCatalog(const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::PurgeCatalog(backend(), name);
  }

  WriteResult CreateSchema(int64_t catalog_id, const std::string& name, const std::string& location,
                           SchemaInfo& schema, int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::CreateSchema(backend(), catalog_id, name, location, schema, owner_id);
  }

  WriteResult DropSchema(int64_t catalog_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::DropSchema(backend(), catalog_id, name);
  }

  WriteResult RestoreSchema(int64_t catalog_id, const std::string& name,
                            const std::optional<std::string>& new_name,
                            SchemaInfo& schema) override {
    const auto lease = backend().Acquire();
    return Writes::RestoreSchema(backend(), catalog_id, name, new_name, schema);
  }

  WriteResult BeginPurgeSchema(int64_t catalog_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::BeginPurgeSchema(backend(), catalog_id, name);
  }

  WriteResult PurgeSchema(int64_t catalog_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::PurgeSchema(backend(), catalog_id, name);
  }

  WriteResult CreatePartitionSpec(const PartitionSpecInfo& spec) override {
    const auto lease = backend().Acquire();
    return Writes::CreatePartitionSpec(backend(), spec);
  }

  WriteResult AddPartition(const PartitionInfo& partition) override {
    const auto lease = backend().Acquire();
    return Writes::AddPartition(backend(), partition);
  }

  WriteResult UpdatePartitionVersion(int64_t table_id, const std::string& name,
                                     int64_t dataset_version, int64_t row_count,
                                     int64_t fragment_count, int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdatePartitionVersion(backend(), table_id, name, dataset_version, row_count,
                                          fragment_count, expected_version);
  }

  WriteResult CreateTable(int64_t schema_id, const std::string& name, const std::string& location,
                          const std::string& snapshot_id, TableInfo& table,
                          int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::CreateTable(backend(), schema_id, name, location, snapshot_id, table, owner_id);
  }

  WriteResult ReplaceTable(int64_t schema_id, const std::string& name, const std::string& location,
                           const std::string& snapshot_id, TableInfo& table,
                           int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::ReplaceTable(backend(), schema_id, name, location, snapshot_id, table, owner_id);
  }

  WriteResult DropTable(int64_t schema_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::DropTable(backend(), schema_id, name);
  }

  WriteResult BeginPurgeTable(int64_t schema_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::BeginPurgeTable(backend(), schema_id, name);
  }

  WriteResult PurgeTable(int64_t schema_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::PurgeTable(backend(), schema_id, name);
  }

  TableUpdateResult RestoreTable(int64_t schema_id, const std::string& name,
                                 const std::optional<std::string>& new_name,
                                 TableInfo& table) override {
    const auto lease = backend().Acquire();
    return Writes::RestoreTable(backend(), schema_id, name, new_name, table);
  }

  TableUpdateResult RenameTable(int64_t table_id, const std::string& new_name,
                                int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::RenameTable(backend(), table_id, new_name, expected_version);
  }

  TableUpdateResult MoveTable(int64_t table_id, int64_t new_schema_id,
                              const std::string& new_location, int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::MoveTable(backend(), table_id, new_schema_id, new_location, expected_version);
  }

  WriteResult UpdateTableSnapshot(int64_t table_id, const std::string& snapshot_id,
                                  int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateTableSnapshot(backend(), table_id, snapshot_id, expected_version);
  }

  WriteResult UpdateTableFragments(int64_t table_id, int64_t dataset_version,
                                   const std::string& fragments_json,
                                   int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateTableFragments(backend(), table_id, dataset_version, fragments_json,
                                        expected_version);
  }

  WriteResult UpdateTableCatalogFragments(int64_t table_id, const std::string& fragments_json,
                                          int64_t fragments_version,
                                          int64_t expected_fragments_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateTableCatalogFragments(backend(), table_id, fragments_json,
                                               fragments_version, expected_fragments_version);
  }

  TableUpdateResult SetStatisticsRetention(int64_t table_id, int64_t retention,
                                           int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::SetStatisticsRetention(backend(), table_id, retention, expected_version);
  }

  void UpsertStatistics(const StatisticsInfo& statistics, int64_t retention) override {
    const auto lease = backend().Acquire();
    Writes::UpsertStatistics(backend(), statistics, retention);
  }

  WriteResult CreateIndex(const IndexInfo& index, IndexInfo& result) override {
    const auto lease = backend().Acquire();
    return Writes::CreateIndex(backend(), index, result);
  }

  WriteResult DropIndex(int64_t index_id, int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::DropIndex(backend(), index_id, expected_version);
  }

  WriteResult UpdateIndex(int64_t index_id, int64_t rows_indexed, int64_t size_bytes,
                          const std::string& details_json, int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateIndex(backend(), index_id, rows_indexed, size_bytes, details_json,
                               expected_version);
  }

  WriteResult UpdateIndexMetadata(int64_t index_id, int64_t rows_indexed, int64_t size_bytes,
                                  const std::string& details_json, int64_t dataset_version,
                                  const std::string& metadata_json,
                                  const std::string& covered_fragments_json,
                                  const std::string& uncovered_fragments_json,
                                  int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateIndexMetadata(backend(), index_id, rows_indexed, size_bytes, details_json,
                                       dataset_version, metadata_json, covered_fragments_json,
                                       uncovered_fragments_json, expected_version);
  }

  WriteResult UpsertFunction(const FunctionInfo& function) override {
    const auto lease = backend().Acquire();
    return Writes::UpsertFunction(backend(), function);
  }

  WriteResult SetFunctionRestoreError(const std::string& name, const std::string& error) override {
    const auto lease = backend().Acquire();
    return Writes::SetFunctionRestoreError(backend(), name, error);
  }

  WriteResult SetFunctionDisabled(const std::string& name, bool disabled) override {
    const auto lease = backend().Acquire();
    return Writes::SetFunctionDisabled(backend(), name, disabled);
  }

  void PrepareTransaction(const std::string& txid, int64_t snapshot_tsn,
                          const std::vector<TransactionParticipant>& participants) override {
    const auto lease = backend().Acquire();
    Lifecycle::Prepare(backend(), txid, snapshot_tsn, participants);
  }

  int64_t CommitPreparedTransaction(const std::string& txid,
                                    const std::vector<TransactionParticipant>& participants,
                                    const std::vector<DdlOperation>& ddl_operations) override {
    const auto lease = backend().Acquire();
    return Lifecycle::CommitPrepared(backend(), txid, participants, ddl_operations);
  }

  int64_t CommitImplicitTransaction(const std::string& txid, int64_t snapshot_tsn,
                                    const std::vector<TransactionParticipant>& participants,
                                    const std::vector<DdlOperation>& ddl_operations) override {
    const auto lease = backend().Acquire();
    return Lifecycle::CommitImplicit(backend(), txid, snapshot_tsn, participants, ddl_operations);
  }

  void AbortPreparedTransaction(const std::string& txid) override {
    const auto lease = backend().Acquire();
    Lifecycle::Abort(backend(), txid);
  }

  void RecordDatasetBaseline(int64_t table_id, int64_t dataset_version,
                             const std::string& path) override {
    const auto lease = backend().Acquire();
    Writes::InsertBaselineVisibility(backend(), "record dataset baseline", table_id,
                                     dataset_version, path, "baseline");
  }

  int64_t GcWatermark(int64_t retention_seconds) override {
    const auto lease = backend().Acquire();
    return Lifecycle::GcWatermark(backend(), retention_seconds);
  }

  bool LatestVisibleCommitTsn(int64_t table_id, int64_t& commit_tsn) override {
    const auto lease = backend().Acquire();
    return Lifecycle::LatestVisibleCommitTsn(backend(), table_id, commit_tsn);
  }

  int64_t CurrentCommitTsn() override {
    const auto lease = backend().Acquire();
    return Lifecycle::CurrentCommitTsn(backend());
  }

  void EnsureTransaction(const std::string& txid, int64_t snapshot_tsn) override {
    const auto lease = backend().Acquire();
    Lifecycle::Ensure(backend(), txid, snapshot_tsn);
  }

  bool GetCatalog(const std::string& name, CatalogInfo& catalog) override {
    const auto lease = backend().Acquire();
    return backend().ReadCatalog(name, catalog);
  }

  bool GetSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema) override {
    const auto lease = backend().Acquire();
    return backend().ReadSchema(catalog_id, name, schema);
  }

  bool GetTable(int64_t schema_id, const std::string& name, TableInfo& table) override {
    const auto lease = backend().Acquire();
    return backend().ReadTable(schema_id, name, table);
  }

  bool GetIndex(const std::string& name, IndexInfo& index) override {
    const auto lease = backend().Acquire();
    return backend().ReadIndex(name, index);
  }

  bool GetFunction(const std::string& name, FunctionInfo& result) override {
    const auto lease = backend().Acquire();
    return backend().ReadFunction(name, result);
  }

  TableUpdateResult SwapTables(int64_t first_id, int64_t second_id, int64_t first_version,
                               int64_t second_version) override {
    const auto lease = backend().Acquire();
    return SwapTablesOf(backend(), first_id, second_id, first_version, second_version);
  }

  void UpdateTableWriteVersion(const std::string& txid, int64_t table_id,
                               int64_t new_version) override {
    const auto lease = backend().Acquire();
    const auto now = NowIso8601();
    (void)backend().ExecuteWrite(
        "update participant version", detail::kTransactionMarkParticipant,
        {ParamNumber(new_version), ParamText(txid), ParamNumber(table_id)});
    (void)backend().ExecuteWrite("touch transaction", detail::kTransactionTouch,
                                 {ParamText(now), ParamText(txid)});
  }

  void UpdateParticipantMemWalArtifacts(const std::string& txid, int64_t table_id,
                                        const std::string& artifacts) override {
    const auto lease = backend().Acquire();
    const auto now = NowIso8601();
    (void)backend().ExecuteWrite("update participant memwal ranges",
                                 detail::kTransactionUpdateParticipantMemWalRanges,
                                 {ParamText(artifacts), ParamText(txid), ParamNumber(table_id)});
    (void)backend().ExecuteWrite("touch transaction", detail::kTransactionTouch,
                                 {ParamText(now), ParamText(txid)});
  }

  void RecordGcTask(const std::string& kind, int64_t table_id, const std::string& path,
                    int64_t dataset_version, const std::string& payload) override {
    const auto lease = backend().Acquire();
    (void)backend().ExecuteWrite(
        "record gc task", detail::kTransactionRecordGcTask,
        {ParamText(kind), ParamNumber(table_id), ParamText(path), ParamNumber(dataset_version),
         ParamText(payload), ParamText(NowIso8601())});
  }

  void DeleteGcTask(int64_t task_id, const std::string& owner) override {
    const auto lease = backend().Acquire();
    (void)backend().ExecuteWrite("delete gc task", detail::kTransactionDeleteGcTask,
                                 {ParamNumber(task_id), ParamText(owner)});
  }

  void FailGcTask(int64_t task_id, const std::string& owner) override {
    const auto lease = backend().Acquire();
    (void)backend().ExecuteWrite("fail gc task", detail::kTransactionFailGcTask,
                                 {ParamText(NowIso8601()), ParamNumber(task_id), ParamText(owner)});
  }

  void DeleteVisibilityBefore(int64_t table_id, int64_t before_commit_tsn,
                              bool include_memwal) override {
    const auto lease = backend().Acquire();
    const char* const statement = include_memwal
                                      ? detail::kTransactionDeleteVisibilityBefore
                                      : detail::kTransactionDeleteEmptyMemWalVisibilityBefore;
    (void)backend().ExecuteWrite(
        include_memwal ? "delete visibility history" : "delete empty memwal visibility history",
        statement, {ParamNumber(table_id), ParamNumber(before_commit_tsn)});
  }

  void DeleteVisibilityThrough(int64_t table_id, int64_t through_commit_tsn,
                               bool include_memwal) override {
    const auto lease = backend().Acquire();
    const char* const statement = include_memwal
                                      ? detail::kTransactionDeleteVisibilityThrough
                                      : detail::kTransactionDeleteEmptyMemWalVisibilityThrough;
    (void)backend().ExecuteWrite(
        include_memwal ? "delete visibility history through cutoff"
                       : "delete empty memwal visibility history through cutoff",
        statement, {ParamNumber(table_id), ParamNumber(through_commit_tsn)});
  }

private:
  Derived& backend() {
    return static_cast<Derived&>(*this);
  }
};

}
