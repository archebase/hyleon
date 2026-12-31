#pragma once

#include "failure.hpp"
#include "format.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "sql_catalog.hpp"
#include "sql_index.hpp"
#include "sql_metadata.hpp"
#include "sql_roles.hpp"
#include "sql_transaction.hpp"
#include "transaction.hpp"

namespace hyleon::metadata {

enum class MetadataWriteOutcome : std::uint8_t { Changed, Unchanged, Duplicate };

inline TableUpdateResult TableUpdateResultOf(MetadataWriteOutcome outcome) {
  switch (outcome) {
    case MetadataWriteOutcome::Duplicate:
      return TableUpdateResult::NameTaken;
    case MetadataWriteOutcome::Changed:
      return TableUpdateResult::Updated;
    case MetadataWriteOutcome::Unchanged:
      return TableUpdateResult::VersionConflict;
  }
  return TableUpdateResult::VersionConflict;
}

inline WriteResult WriteResultOf(MetadataWriteOutcome outcome) {
  if (outcome == MetadataWriteOutcome::Duplicate) {
    return WriteResult::Duplicate;
  }
  if (outcome == MetadataWriteOutcome::Changed) {
    return WriteResult::Changed;
  }
  return WriteResult::Unchanged;
}
template <class Backend>
struct MetadataWrites {
  static void RequireNoRow(Backend& backend, const char* probe, const MetadataParams& params,
                           std::string_view operation);
  static void RequireRow(Backend& backend, const char* probe, const MetadataParams& params,
                         std::string_view operation);
  static WriteResult ClassifyZeroRows(Backend& backend, const char* probe,
                                      const MetadataParams& params);
  static WriteResult ClassifyNothingWritten(Backend& backend, const char* live_probe,
                                            const char* tombstone_probe,
                                            const MetadataParams& params);
  static WriteResult ClassifyWrite(Backend& backend, MetadataWriteOutcome outcome,
                                   std::string_view what, const char* probe,
                                   const MetadataParams& params);
  static WriteResult ClassifyWriteOrAbsent(Backend& backend, MetadataWriteOutcome outcome,
                                           std::string_view what, const char* live_probe,
                                           const char* tombstone_probe,
                                           const MetadataParams& params);
  static void RecordSchemaVersion(Backend& backend, int64_t catalog_id, const std::string& name,
                                  int64_t tsn);
  static void RecordTableVersion(Backend& backend, int64_t schema_id, const std::string& name,
                                 int64_t tsn);
  static void CloseSchemaVersions(Backend& backend, int64_t catalog_id, const std::string& name,
                                  int64_t tsn);
  static void CloseTableVersions(Backend& backend, int64_t schema_id, const std::string& name,
                                 int64_t tsn);
  static void RecordIndexVersion(Backend& backend, int64_t index_id, int64_t tsn);
  static void CloseIndexVersion(Backend& backend, int64_t index_id, int64_t tsn);
  static void CloseIndexVersionByName(Backend& backend, const std::string& name, int64_t tsn);
  static void CloseIndexVersionsForTable(Backend& backend, int64_t table_id, int64_t tsn);
  static void CloseIndexVersionsForTableName(Backend& backend, int64_t schema_id,
                                             const std::string& name, int64_t tsn);
  static void CloseIndexVersionsForSchema(Backend& backend, int64_t catalog_id,
                                          const std::string& name, int64_t tsn);
  static void CloseIndexVersionsForCatalog(Backend& backend, const std::string& name, int64_t tsn);
  static void RecordIndexVersionsForTable(Backend& backend, int64_t table_id, int64_t tsn);
  static void RecordIndexVersionsForTableName(Backend& backend, int64_t schema_id,
                                              const std::string& name, int64_t tsn);
  static void RecordIndexVersionsForSchema(Backend& backend, int64_t catalog_id,
                                           const std::string& name, int64_t tsn);
  static void RecordIndexVersionsForCatalog(Backend& backend, const std::string& name, int64_t tsn);
  static WriteResult CreateCatalog(Backend& backend, const std::string& name,
                                   const std::string& location, CatalogStorage storage,
                                   CatalogOwnership ownership, const std::string& endpoint,
                                   CatalogInfo& catalog, int64_t owner_id);
  static WriteResult DropCatalog(Backend& backend, const std::string& name);
  static WriteResult RestoreCatalog(Backend& backend, const std::string& name,
                                    const std::optional<std::string>& new_name,
                                    CatalogInfo& catalog);
  static WriteResult BeginPurgeCatalog(Backend& backend, const std::string& name);
  static WriteResult PurgeCatalog(Backend& backend, const std::string& name);
  static WriteResult CreateSchema(Backend& backend, int64_t catalog_id, const std::string& name,
                                  const std::string& location, SchemaInfo& schema,
                                  int64_t owner_id);
  static WriteResult DropSchema(Backend& backend, int64_t catalog_id, const std::string& name);
  static WriteResult RestoreSchema(Backend& backend, int64_t catalog_id, const std::string& name,
                                   const std::optional<std::string>& new_name, SchemaInfo& schema);
  static WriteResult BeginPurgeSchema(Backend& backend, int64_t catalog_id,
                                      const std::string& name);
  static WriteResult PurgeSchema(Backend& backend, int64_t catalog_id, const std::string& name);
  static WriteResult CreateTable(Backend& backend, int64_t schema_id, const std::string& name,
                                 const std::string& location, const std::string& snapshot_id,
                                 TableInfo& table, int64_t owner_id);
  static WriteResult ReplaceTable(Backend& backend, int64_t schema_id, const std::string& name,
                                  const std::string& location, const std::string& snapshot_id,
                                  TableInfo& table, int64_t owner_id);
  static WriteResult DropTable(Backend& backend, int64_t schema_id, const std::string& name);
  static WriteResult BeginPurgeTable(Backend& backend, int64_t schema_id, const std::string& name);
  static WriteResult PurgeTable(Backend& backend, int64_t schema_id, const std::string& name);
  static TableUpdateResult RestoreTable(Backend& backend, int64_t schema_id,
                                        const std::string& name,
                                        const std::optional<std::string>& new_name,
                                        TableInfo& table);
  static TableUpdateResult RenameTable(Backend& backend, int64_t table_id,
                                       const std::string& new_name, int64_t expected_version);
  static TableUpdateResult MoveTable(Backend& backend, int64_t table_id, int64_t new_schema_id,
                                     const std::string& new_location, int64_t expected_version);
  static WriteResult UpdateTableSnapshot(Backend& backend, int64_t table_id,
                                         const std::string& snapshot_id, int64_t expected_version);
  static WriteResult UpdateTableFragments(Backend& backend, int64_t table_id,
                                          int64_t dataset_version,
                                          const std::string& fragments_json,
                                          int64_t expected_version);
  static WriteResult UpdateTableCatalogFragments(Backend& backend, int64_t table_id,
                                                 const std::string& fragments_json,
                                                 int64_t fragments_version,
                                                 int64_t expected_fragments_version);
  static TableUpdateResult SetStatisticsRetention(Backend& backend, int64_t table_id,
                                                  int64_t retention, int64_t expected_version);
  static void UpsertStatistics(Backend& backend, const StatisticsInfo& statistics,
                               int64_t retention);
  static WriteResult CreateIndex(Backend& backend, const IndexInfo& index, IndexInfo& result);
  static WriteResult DropIndex(Backend& backend, int64_t index_id, int64_t expected_version);
  static WriteResult UpdateIndex(Backend& backend, int64_t index_id, int64_t rows_indexed,
                                 int64_t size_bytes, const std::string& details_json,
                                 int64_t expected_version);
  static WriteResult UpdateIndexMetadata(Backend& backend, int64_t index_id, int64_t rows_indexed,
                                         int64_t size_bytes, const std::string& details_json,
                                         int64_t dataset_version, const std::string& metadata_json,
                                         const std::string& covered_fragments_json,
                                         const std::string& uncovered_fragments_json,
                                         int64_t expected_version);
  static WriteResult UpsertFunction(Backend& backend, const FunctionInfo& function);
  static WriteResult SetFunctionRestoreError(Backend& backend, const std::string& name,
                                             const std::string& error);
  static WriteResult SetFunctionDisabled(Backend& backend, const std::string& name, bool disabled);
  static void RequirePrivilegeObjectType(std::string_view object_type);
  static bool ReadRoleByName(Backend& backend, const std::string& name, RoleInfo& role);
  static bool ReadRoleById(Backend& backend, int64_t id, RoleInfo& role);
  static bool ReadRoleMember(Backend& backend, int64_t role_id, int64_t member_id,
                             RoleMemberInfo& member);
  static WriteResult CreateRole(Backend& backend, RoleInfo& role);
  static bool GetRole(Backend& backend, const std::string& name, RoleInfo& role);
  static bool GetRoleById(Backend& backend, int64_t id, RoleInfo& role);
  static std::vector<RoleInfo> ListRoles(Backend& backend);
  static WriteResult AlterRole(Backend& backend, const std::string& name, const RoleUpdate& update,
                               RoleInfo& role);
  static WriteResult DropRole(Backend& backend, const std::string& name);
  static WriteResult RenameRole(Backend& backend, const std::string& name,
                                const std::string& new_name, RoleInfo& role);
  static WriteResult ReassignOwned(Backend& backend, int64_t old_role_id, int64_t new_role_id);
  static WriteResult DropOwned(Backend& backend, int64_t role_id);
  static WriteResult GrantRole(Backend& backend, int64_t role_id, int64_t member_id,
                               int64_t grantor_id, RoleMemberInfo& result);
  static WriteResult RevokeRole(Backend& backend, int64_t role_id, int64_t member_id);
  static std::vector<RoleMemberInfo> ListRoleMembers(Backend& backend);
  static std::vector<RoleMemberInfo> ListRoleMembersForMember(Backend& backend, int64_t member_id);
  static WriteResult GrantPrivilege(Backend& backend, const PrivilegeInfo& privilege);
  static WriteResult RevokePrivilege(Backend& backend, std::string_view object_type,
                                     int64_t object_id, int64_t role_id,
                                     std::string_view privilege);
  static std::vector<PrivilegeInfo> ListPrivileges(Backend& backend, std::string_view object_type,
                                                   int64_t object_id);
  static std::vector<PrivilegeInfo> ListPrivilegesForRole(Backend& backend, int64_t role_id);
  static WriteResult SetOwner(Backend& backend, std::string_view object_type, int64_t object_id,
                              int64_t owner_id);
  static int64_t ClaimUnownedObjects(Backend& backend, int64_t owner_id);
  static WriteResult DeletePrivilegesForObject(Backend& backend, std::string_view object_type,
                                               int64_t object_id);
  static WriteResult CreatePartitionSpec(Backend& backend, const PartitionSpecInfo& spec);
  static WriteResult AddPartition(Backend& backend, const PartitionInfo& partition);
  static WriteResult UpdatePartitionVersion(Backend& backend, int64_t table_id,
                                            const std::string& name, int64_t dataset_version,
                                            int64_t row_count, int64_t fragment_count,
                                            int64_t expected_version);
  static void InsertBaselineVisibility(Backend& backend, const char* operation, int64_t table_id,
                                       int64_t dataset_version, const std::string& path,
                                       const std::string& transaction_id);
  static void InsertTransactionParticipant(Backend& backend, const std::string& transaction_id,
                                           const TransactionParticipant& participant);
  static void AdmitBaseWrite(Backend& backend, int64_t table_id, const std::string& transaction_id);
};

template <class Backend>
void MetadataWrites<Backend>::RequireNoRow(Backend& backend, const char* probe,
                                           const MetadataParams& params,
                                           std::string_view operation) {
  if (backend.ReadExists(probe, params, operation)) {
    throw MetadataTransactionConflict();
  }
}

template <class Backend>
void MetadataWrites<Backend>::AdmitBaseWrite(Backend& backend, int64_t table_id,
                                             const std::string& transaction_id) {
  backend.LockTableForBaseWrite(table_id);
  RequireNoRow(backend, kTransactionActiveBaseParticipant,
               {ParamNumber(table_id), ParamText(transaction_id)}, "check active base participant");
}

template <class Backend>
void MetadataWrites<Backend>::RequireRow(Backend& backend, const char* probe,
                                         const MetadataParams& params, std::string_view operation) {
  if (!backend.ReadExists(probe, params, operation)) {
    throw MetadataTransactionConflict();
  }
}

template <class Backend>
WriteResult MetadataWrites<Backend>::ClassifyZeroRows(Backend& backend, const char* probe,
                                                      const MetadataParams& params) {
  return backend.ReadExists(probe, params) ? WriteResult::Unchanged : WriteResult::NotFound;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::ClassifyNothingWritten(Backend& backend,
                                                            const char* live_probe,
                                                            const char* tombstone_probe,
                                                            const MetadataParams& params) {
  if (backend.ReadExists(live_probe, params)) {
    return WriteResult::Duplicate;
  }
  if (backend.ReadExists(tombstone_probe, params)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::NotFound;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::ClassifyWrite(Backend& backend, MetadataWriteOutcome outcome,
                                                   std::string_view what, const char* probe,
                                                   const MetadataParams& params) {
  switch (outcome) {
    case MetadataWriteOutcome::Duplicate:
      throw UnexpectedConstraintViolation(what);
    case MetadataWriteOutcome::Changed:
      return WriteResult::Changed;
    case MetadataWriteOutcome::Unchanged:
      return ClassifyZeroRows(backend, probe, params);
  }
  return WriteResult::Unchanged;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::ClassifyWriteOrAbsent(
    Backend& backend, MetadataWriteOutcome outcome, std::string_view what, const char* live_probe,
    const char* tombstone_probe, const MetadataParams& params) {
  switch (outcome) {
    case MetadataWriteOutcome::Duplicate:
      throw UnexpectedConstraintViolation(what);
    case MetadataWriteOutcome::Changed:
      return WriteResult::Changed;
    case MetadataWriteOutcome::Unchanged:
      return ClassifyNothingWritten(backend, live_probe, tombstone_probe, params);
  }
  return WriteResult::Unchanged;
}

template <class Backend>
void MetadataWrites<Backend>::RecordSchemaVersion(Backend& backend, int64_t catalog_id,
                                                  const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("record schema version", kObjectVersionInsertSchemaByName,
                             {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::RecordTableVersion(Backend& backend, int64_t schema_id,
                                                 const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("record table version", kObjectVersionInsertTableByName,
                             {ParamNumber(tsn), ParamNumber(schema_id), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::CloseSchemaVersions(Backend& backend, int64_t catalog_id,
                                                  const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("close schema version", kObjectVersionCloseSchemaByName,
                             {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
  (void)backend.ExecuteWrite("close schema table versions", kObjectVersionCloseSchemaTablesByName,
                             {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::CloseTableVersions(Backend& backend, int64_t schema_id,
                                                 const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("close table version", kObjectVersionCloseTableByName,
                             {ParamNumber(tsn), ParamNumber(schema_id), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::RecordIndexVersion(Backend& backend, int64_t index_id, int64_t tsn) {
  (void)backend.ExecuteWrite("record index version", kInsertIndexVersionById,
                             {ParamNumber(tsn), ParamNumber(index_id)});
}

template <class Backend>
void MetadataWrites<Backend>::CloseIndexVersion(Backend& backend, int64_t index_id, int64_t tsn) {
  (void)backend.ExecuteWrite("close index version", kCloseIndexVersionById,
                             {ParamNumber(tsn), ParamNumber(index_id)});
}

template <class Backend>
void MetadataWrites<Backend>::CloseIndexVersionByName(Backend& backend, const std::string& name,
                                                      int64_t tsn) {
  (void)backend.ExecuteWrite("close index version by name", kCloseIndexVersionByName,
                             {ParamNumber(tsn), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::CloseIndexVersionsForTable(Backend& backend, int64_t table_id,
                                                         int64_t tsn) {
  (void)backend.ExecuteWrite("close table index versions", kCloseIndexVersionsForTable,
                             {ParamNumber(tsn), ParamNumber(table_id)});
}

template <class Backend>
void MetadataWrites<Backend>::CloseIndexVersionsForTableName(Backend& backend, int64_t schema_id,
                                                             const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("close table index versions by name", kCloseIndexVersionsForTableName,
                             {ParamNumber(tsn), ParamNumber(schema_id), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::CloseIndexVersionsForSchema(Backend& backend, int64_t catalog_id,
                                                          const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("close schema index versions", kCloseIndexVersionsForSchema,
                             {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::CloseIndexVersionsForCatalog(Backend& backend,
                                                           const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("close catalog index versions", kCloseIndexVersionsForCatalog,
                             {ParamNumber(tsn), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::RecordIndexVersionsForTable(Backend& backend, int64_t table_id,
                                                          int64_t tsn) {
  (void)backend.ExecuteWrite("record table index versions", kInsertIndexVersionsForTable,
                             {ParamNumber(tsn), ParamNumber(table_id)});
}

template <class Backend>
void MetadataWrites<Backend>::RecordIndexVersionsForTableName(Backend& backend, int64_t schema_id,
                                                              const std::string& name,
                                                              int64_t tsn) {
  (void)backend.ExecuteWrite("record table index versions by name",
                             kInsertIndexVersionsForTableName,
                             {ParamNumber(tsn), ParamNumber(schema_id), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::RecordIndexVersionsForSchema(Backend& backend, int64_t catalog_id,
                                                           const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("record schema index versions", kInsertIndexVersionsForSchema,
                             {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
}

template <class Backend>
void MetadataWrites<Backend>::RecordIndexVersionsForCatalog(Backend& backend,
                                                            const std::string& name, int64_t tsn) {
  (void)backend.ExecuteWrite("record catalog index versions", kInsertIndexVersionsForCatalog,
                             {ParamNumber(tsn), ParamText(name)});
}

}
