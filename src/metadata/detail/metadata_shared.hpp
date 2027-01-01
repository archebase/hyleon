#pragma once

#include "hyleon/metadata/metadata_store.hpp"

#include <cstdint>

#define HYLEON_METADATA_STORE_COMMON_PUBLIC_DECLARATIONS                                           \
  void BeginSessionTransaction() override;                                                         \
  void CommitSessionTransaction() override;                                                        \
  void RollbackSessionTransaction() override;                                                      \
  [[nodiscard]] bool InSessionTransaction() const;                                                 \
  int64_t Initialize() override;                                                                   \
  std::vector<CatalogInfo> ListCatalogs() override;                                                \
  std::vector<CatalogInfo> ListAllCatalogs() override;                                             \
  CatalogTree ListCatalogTrees(bool include_dropped_catalogs, bool include_dropped_tables)         \
      override;                                                                                    \
  bool GetCatalogById(int64_t catalog_id, CatalogInfo& catalog) override;                          \
  bool GetDeletedCatalog(const std::string& name, CatalogInfo& catalog) override;                  \
  bool GetSchemaById(int64_t schema_id, SchemaInfo& schema) override;                              \
  std::vector<SchemaInfo> ListSchemas(int64_t catalog_id) override;                                \
  std::vector<SchemaInfo> ListDroppedSchemas(int64_t catalog_id) override;                         \
  bool GetDeletedSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema) override; \
  bool GetDeletedTable(int64_t schema_id, const std::string& name, TableInfo& table) override;     \
  bool GetTableById(int64_t table_id, TableInfo& table) override;                                  \
  std::vector<TableInfo> ListTables(int64_t schema_id) override;                                   \
  std::vector<TableInfo> ListDroppedTables(int64_t schema_id) override;                            \
  bool GetPartitionSpec(int64_t table_id, PartitionSpecInfo& result) override;                     \
  std::vector<PartitionInfo> ListPartitions(int64_t table_id) override;                            \
  bool GetPartition(int64_t table_id, const std::string& name, PartitionInfo& result) override;    \
  std::vector<StatisticsInfo> ListStatistics(int64_t table_id) override;                           \
  bool GetIndexById(int64_t index_id, IndexInfo& index) override;                                  \
  bool GetIndexAtSnapshot(const std::string& name, int64_t snapshot_tsn, IndexInfo& index)         \
      override;                                                                                    \
  bool GetIndexByIdAtSnapshot(int64_t index_id, int64_t snapshot_tsn, IndexInfo& index) override;  \
  std::vector<IndexInfo> ListIndexes(int64_t table_id) override;                                   \
  std::vector<IndexInfo> ListIndexesAtSnapshot(int64_t table_id, int64_t snapshot_tsn) override;   \
  std::vector<IndexInfo> ListIndexesForTable(int64_t table_id, bool include_deleted) override;     \
  std::vector<IndexInfo> ListDroppedIndexes(int64_t table_id) override;                            \
  std::vector<IndexInfo> ListIndexes() override;                                                   \
  std::vector<IndexInfo> ListAllIndexesAtSnapshot(int64_t snapshot_tsn) override;                  \
  std::vector<IndexInfo> ListIndexes(bool include_deleted) override;                               \
  std::vector<FunctionInfo> ListFunctions() override;                                              \
  WriteResult CreateRole(RoleInfo& role) override;                                                 \
  bool GetRole(const std::string& name, RoleInfo& result) override;                                \
  bool GetRoleById(int64_t id, RoleInfo& result) override;                                         \
  std::vector<RoleInfo> ListRoles() override;                                                      \
  WriteResult AlterRole(const std::string& name, const RoleUpdate& update, RoleInfo& result)       \
      override;                                                                                    \
  WriteResult RenameRole(const std::string& name, const std::string& new_name, RoleInfo& result)   \
      override;                                                                                    \
  WriteResult DropRole(const std::string& name) override;                                          \
  WriteResult ReassignOwned(int64_t old_role_id, int64_t new_role_id) override;                    \
  WriteResult DropOwned(int64_t role_id) override;                                                 \
  WriteResult GrantRole(int64_t role_id, int64_t member_id, int64_t grantor_id,                    \
                        RoleMemberInfo& result) override;                                          \
  WriteResult RevokeRole(int64_t role_id, int64_t member_id) override;                             \
  std::vector<RoleMemberInfo> ListRoleMembers() override;                                          \
  std::vector<RoleMemberInfo> ListRoleMembersForMember(int64_t member_id) override;                \
  WriteResult GrantPrivilege(const PrivilegeInfo& privilege) override;                             \
  WriteResult RevokePrivilege(std::string_view object_type, int64_t object_id, int64_t role_id,    \
                              std::string_view privilege) override;                                \
  std::vector<PrivilegeInfo> ListPrivileges(std::string_view object_type, int64_t object_id)       \
      override;                                                                                    \
  std::vector<PrivilegeInfo> ListPrivilegesForRole(int64_t role_id) override;                      \
  WriteResult SetOwner(std::string_view object_type, int64_t object_id, int64_t owner_id)          \
      override;                                                                                    \
  int64_t ClaimUnownedObjects(int64_t owner_id) override;                                          \
  WriteResult DeletePrivilegesForObject(std::string_view object_type, int64_t object_id) override;

#define HYLEON_METADATA_STORE_COMMON_PRIVATE_DECLARATIONS                                          \
  bool VisibleDatasetVersion(int64_t table_id, int64_t snapshot_tsn, int64_t& version) override;   \
  bool HasActiveWriter(int64_t table_id, const std::string& except_txid) override;                 \
  bool HasActiveWriterInCatalog(const std::string& catalog_name) override;                         \
  [[nodiscard]] MetadataBackend Backend() const override;                                          \
  int64_t NextCommitTsn();                                                                         \
  bool LookupCatalogSchema(int64_t catalog_id, const std::string& name, int64_t snapshot_tsn,      \
                           SchemaInfo& result) override;                                           \
  bool LookupCatalogTable(int64_t schema_id, const std::string& name, int64_t snapshot_tsn,        \
                          TableInfo& result) override;                                             \
  void ListCatalogSchemas(int64_t catalog_id, int64_t snapshot_tsn, std::vector<SchemaInfo>& out)  \
      override;                                                                                    \
  void ListCatalogTables(int64_t schema_id, int64_t snapshot_tsn, std::vector<TableInfo>& out)     \
      override;                                                                                    \
  void PrepareTableWrite(const std::string& txid, int64_t snapshot_tsn,                            \
                         const TransactionParticipant& participant) override;                      \
  void SetParticipantWriteMode(const std::string& txid, int64_t table_id,                          \
                               const std::string& write_mode) override;                            \
  void ListTransactionMemWalArtifacts(                                                             \
      const std::string& txid, std::vector<std::pair<std::string, std::string>>& out) override;    \
  int64_t AllocateTableId() override;                                                              \
  int64_t AllocateSchemaId() override;                                                             \
  void VisibleMemWalTransactions(int64_t table_id, int64_t snapshot_tsn,                           \
                                 std::vector<std::string>& out) override;                          \
  void VisibleMemWalRanges(int64_t table_id, int64_t snapshot_tsn, std::vector<std::string>& out)  \
      override;                                                                                    \
  void ListVisibleVersionHistory(int64_t table_id, std::vector<VisibleVersionRow>& out) override;  \
  void ListLedgerTablePaths(std::vector<std::pair<int64_t, std::string>>& out) override;           \
  void ClaimGcTasks(const std::string& owner, int64_t limit, int64_t ttl_seconds,                  \
                    std::vector<GcTask>& out) override;                                            \
  void ListStaleTransactions(int64_t before_unix_seconds, std::vector<std::string>& out) override; \
  bool SnapshotAtTime(int64_t unix_seconds, int64_t& snapshot_tsn) override;

namespace hyleon::metadata {

class MetadataStatementCountsBucket {
public:
  void AddStatements(int64_t count);
  void AddPrepares(int64_t count);
  void AddReuse(int64_t count);
  void Clear();
  [[nodiscard]] MetadataStatementCounts Read() const;

private:
  int64_t statements_ = 0;
  int64_t prepares_ = 0;
  int64_t reuse_ = 0;
};

void NoteStatementPrepared();
void NoteStatementExecuted(bool reused);

}
