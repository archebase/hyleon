#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "../detail/metadata_duckdb_store.hpp"
#include "../detail/read_helpers.hpp"
#include "format.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "sql_catalog.hpp"
#include "sql_index.hpp"
#include "sql_metadata.hpp"
#include "sql_transaction.hpp"

using namespace ::hyleon::metadata;

namespace hyleon::metadata {

std::vector<CatalogInfo> DuckdbMetadataStore::ListCatalogs() {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListCatalogs);
  Require(statement, "list catalogs");
  return ReadCatalogRows(statement);
}

std::vector<CatalogInfo> DuckdbMetadataStore::ListAllCatalogs() {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListAllCatalogs);
  Require(statement, "list all catalogs");
  return ReadCatalogRows(statement);
}

CatalogTree DuckdbMetadataStore::ListCatalogTrees(bool include_dropped_catalogs,
                                                  bool include_dropped_tables) {
  const auto lease = Acquire();
  CatalogTree tree;
  {
    DuckStatement statement(Slot(), include_dropped_catalogs ? kListAllCatalogs : kListCatalogs);
    Require(statement, include_dropped_catalogs ? "list all catalogs" : "list catalogs");
    tree.catalogs = ReadCatalogRows(statement);
  }
  if (tree.catalogs.empty()) {
    return tree;
  }
  const std::vector<int64_t> catalog_ids = CatalogIds(tree);
  {
    DuckStatement statement(Slot(), kListLiveSchemasOfCatalogs);
    statement.BindInt64List(1, catalog_ids);
    Require(statement, "list schemas");
    tree.schemas = ReadSchemaRows(statement);
  }
  {
    DuckStatement statement(
        Slot(), include_dropped_tables ? kListDroppedTablesOfCatalogs : kListLiveTablesOfCatalogs);
    statement.BindInt64List(1, catalog_ids);
    Require(statement, include_dropped_tables ? "list dropped tables" : "list tables");
    tree.tables = ReadTableRows(statement);
  }
  return tree;
}

bool DuckdbMetadataStore::GetCatalogById(int64_t catalog_id, CatalogInfo& catalog) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetCatalogById);
  statement.BindInt64(1, catalog_id);
  Require(statement, "read catalog by id");
  return ReadSingleCatalogRow(statement, catalog);
}

bool DuckdbMetadataStore::GetDeletedCatalog(const std::string& name, CatalogInfo& catalog) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetDeletedCatalog);
  statement.BindText(1, name);
  Require(statement, "read dropped catalog");
  return ReadSingleCatalogRow(statement, catalog);
}

bool DuckdbMetadataStore::GetSchemaById(int64_t schema_id, SchemaInfo& schema) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetSchemaById);
  statement.BindInt64(1, schema_id);
  Require(statement, "read schema by id");
  return ReadSingleSchemaRow(statement, schema);
}

std::vector<SchemaInfo> DuckdbMetadataStore::ListSchemas(int64_t catalog_id) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListSchemas);
  statement.BindInt64(1, catalog_id);
  Require(statement, "list schemas");
  return ReadSchemaRows(statement);
}

std::vector<SchemaInfo> DuckdbMetadataStore::ListDroppedSchemas(int64_t catalog_id) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListDroppedSchemas);
  statement.BindInt64(1, catalog_id);
  Require(statement, "list dropped schemas");
  return ReadSchemaRows(statement);
}

bool DuckdbMetadataStore::GetDeletedSchema(int64_t catalog_id, const std::string& name,
                                           SchemaInfo& schema) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetDeletedSchema);
  statement.BindInt64(1, catalog_id);
  statement.BindText(2, name);
  Require(statement, "read dropped schema");
  return ReadSingleSchemaRow(statement, schema);
}

bool DuckdbMetadataStore::GetDeletedTable(int64_t schema_id, const std::string& name,
                                          TableInfo& table) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetDeletedTable);
  statement.BindInt64(1, schema_id);
  statement.BindText(2, name);
  Require(statement, "read dropped table");
  return ReadSingleTableRow(statement, table);
}

bool DuckdbMetadataStore::GetTableById(int64_t table_id, TableInfo& table) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetTableById);
  statement.BindInt64(1, table_id);
  Require(statement, "read table by id");
  return ReadSingleTableRow(statement, table);
}

std::vector<TableInfo> DuckdbMetadataStore::ListTables(int64_t schema_id) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListTables);
  statement.BindInt64(1, schema_id);
  Require(statement, "list tables");
  return ReadTableRows(statement);
}

std::vector<TableInfo> DuckdbMetadataStore::ListDroppedTables(int64_t schema_id) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListDroppedTables);
  statement.BindInt64(1, schema_id);
  Require(statement, "list dropped tables");
  return ReadTableRows(statement);
}

bool DuckdbMetadataStore::GetPartitionSpec(int64_t table_id, PartitionSpecInfo& result) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetPartitionSpec);
  statement.BindInt64(1, table_id);
  Require(statement, "read partition specification");
  return ReadSinglePartitionSpecRow(statement, result);
}

std::vector<PartitionInfo> DuckdbMetadataStore::ListPartitions(int64_t table_id) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListPartitions);
  statement.BindInt64(1, table_id);
  Require(statement, "list partitions");
  return ReadPartitionRows(statement);
}

bool DuckdbMetadataStore::GetPartition(int64_t table_id, const std::string& name,
                                       PartitionInfo& result) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetPartition);
  statement.BindInt64(1, table_id);
  statement.BindText(2, name);
  Require(statement, "read partition");
  return ReadSinglePartitionRow(statement, result);
}

std::vector<StatisticsInfo> DuckdbMetadataStore::ListStatistics(int64_t table_id) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListStatistics);
  statement.BindInt64(1, table_id);
  Require(statement, "list statistics");
  return ReadStatisticsRows(statement);
}

bool DuckdbMetadataStore::GetIndexById(int64_t index_id, IndexInfo& index) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetIndexById);
  statement.BindInt64(1, index_id);
  Require(statement, "read index by id");
  return ReadSingleIndexRow(statement, index);
}

bool DuckdbMetadataStore::GetIndexAtSnapshot(const std::string& name, int64_t snapshot_tsn,
                                             IndexInfo& index) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetIndexAtSnapshot);
  statement.BindText(1, name);
  statement.BindInt64(2, snapshot_tsn);
  Require(statement, "read index at snapshot");
  return ReadSingleIndexRow(statement, index);
}

bool DuckdbMetadataStore::GetIndexByIdAtSnapshot(int64_t index_id, int64_t snapshot_tsn,
                                                 IndexInfo& index) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kGetIndexByIdAtSnapshot);
  statement.BindInt64(1, index_id);
  statement.BindInt64(2, snapshot_tsn);
  Require(statement, "read index by id at snapshot");
  return ReadSingleIndexRow(statement, index);
}

std::vector<IndexInfo> DuckdbMetadataStore::ListIndexes(int64_t table_id) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListIndexes);
  statement.BindInt64(1, table_id);
  Require(statement, "list indexes");
  return ReadIndexRows(statement);
}

std::vector<IndexInfo> DuckdbMetadataStore::ListIndexesAtSnapshot(int64_t table_id,
                                                                  int64_t snapshot_tsn) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListIndexesAtSnapshot);
  statement.BindInt64(1, table_id);
  statement.BindInt64(2, snapshot_tsn);
  Require(statement, "list indexes at snapshot");
  return ReadIndexRows(statement);
}

std::vector<IndexInfo> DuckdbMetadataStore::ListIndexesForTable(int64_t table_id,
                                                                bool include_deleted) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(),
                          include_deleted ? kListIndexesForTableIncludingDeleted : kListIndexes);
  statement.BindInt64(1, table_id);
  Require(statement, include_deleted ? "list indexes including deleted" : "list indexes");
  return ReadIndexRows(statement);
}

std::vector<IndexInfo> DuckdbMetadataStore::ListDroppedIndexes(int64_t table_id) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListDroppedIndexes);
  statement.BindInt64(1, table_id);
  Require(statement, "list dropped indexes");
  return ReadIndexRows(statement);
}

std::vector<IndexInfo> DuckdbMetadataStore::ListIndexes() {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListAllIndexes);
  Require(statement, "list indexes");
  return ReadIndexRows(statement);
}

std::vector<IndexInfo> DuckdbMetadataStore::ListAllIndexesAtSnapshot(int64_t snapshot_tsn) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListAllIndexesAtSnapshot);
  statement.BindInt64(1, snapshot_tsn);
  Require(statement, "list indexes at snapshot");
  return ReadIndexRows(statement);
}

std::vector<IndexInfo> DuckdbMetadataStore::ListIndexes(bool include_deleted) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(),
                          include_deleted ? kListAllIndexesIncludingDeleted : kListAllIndexes);
  Require(statement, include_deleted ? "list indexes including deleted" : "list indexes");
  return ReadIndexRows(statement);
}

std::vector<FunctionInfo> DuckdbMetadataStore::ListFunctions() {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kListFunctions);
  Require(statement, "list functions");
  return ReadFunctionRows(statement);
}

bool DuckdbMetadataStore::VisibleDatasetVersion(int64_t table_id, int64_t snapshot_tsn,
                                                int64_t& version) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionVisibleVersion);
  statement.BindInt64(1, table_id);
  statement.BindInt64(2, snapshot_tsn);
  Require(statement, "read the visible dataset version");
  if (statement.Rows() == 0) {
    return false;
  }
  version = statement.Int64At(0, 0, "the visible dataset version");
  return true;
}

MetadataBackend DuckdbMetadataStore::Backend() const {
  return MetadataBackend::Duckdb;
}

bool DuckdbMetadataStore::LookupCatalogSchema(int64_t catalog_id, const std::string& name,
                                              int64_t snapshot_tsn, SchemaInfo& result) {
  const auto lease = Acquire();
  DuckStatement rows(Slot(), kObjectVersionLookupSchema);
  rows.BindInt64(1, catalog_id);
  rows.BindText(2, name);
  rows.BindInt64(3, snapshot_tsn);
  Require(rows, "lookup catalog schema");
  const bool found = ReadSingleSchemaVersionRow(rows, result);
  return found;
}

bool DuckdbMetadataStore::LookupCatalogTable(int64_t schema_id, const std::string& name,
                                             int64_t snapshot_tsn, TableInfo& result) {
  const auto lease = Acquire();
  DuckStatement rows(Slot(), kObjectVersionLookupTable);
  rows.BindInt64(1, schema_id);
  rows.BindText(2, name);
  rows.BindInt64(3, snapshot_tsn);
  Require(rows, "lookup catalog table");
  const bool found = ReadSingleTableVersionRow(rows, result);
  return found;
}

void DuckdbMetadataStore::ListCatalogSchemas(int64_t catalog_id, int64_t snapshot_tsn,
                                             std::vector<SchemaInfo>& out) {
  const auto lease = Acquire();
  DuckStatement rows(Slot(), kObjectVersionListSchemas);
  rows.BindInt64(1, catalog_id);
  rows.BindInt64(2, snapshot_tsn);
  Require(rows, "list catalog schemas");
  for (auto& schema : ReadSchemaVersionRows(rows)) {
    out.push_back(std::move(schema));
  }
}

void DuckdbMetadataStore::ListCatalogTables(int64_t schema_id, int64_t snapshot_tsn,
                                            std::vector<TableInfo>& out) {
  const auto lease = Acquire();
  DuckStatement rows(Slot(), kObjectVersionListTables);
  rows.BindInt64(1, schema_id);
  rows.BindInt64(2, snapshot_tsn);
  Require(rows, "list catalog tables");
  for (auto& table : ReadTableVersionRows(rows)) {
    out.push_back(std::move(table));
  }
}

void DuckdbMetadataStore::ListTransactionMemWalArtifacts(
    const std::string& txid, std::vector<std::pair<std::string, std::string>>& out) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionSelectParticipantMemWalRanges);
  statement.BindText(1, txid);
  Require(statement, "list transaction memwal artifacts");
  for (auto& artifact : ReadTextPairRows(statement)) {
    out.push_back(std::move(artifact));
  }
}

void DuckdbMetadataStore::VisibleMemWalTransactions(int64_t table_id, int64_t snapshot_tsn,
                                                    std::vector<std::string>& out) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionSelectMemWalVisible);
  statement.BindInt64(1, table_id);
  statement.BindInt64(2, snapshot_tsn);
  Require(statement, "list visible memwal transactions");
  for (auto& txid : ReadTextRows(statement)) {
    out.push_back(std::move(txid));
  }
}

void DuckdbMetadataStore::VisibleMemWalRanges(int64_t table_id, int64_t snapshot_tsn,
                                              std::vector<std::string>& out) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionSelectMemWalRanges);
  statement.BindInt64(1, table_id);
  statement.BindInt64(2, snapshot_tsn);
  Require(statement, "list visible memwal ranges");
  for (auto& range_entry : ReadTextRows(statement)) {
    out.push_back(std::move(range_entry));
  }
}

void DuckdbMetadataStore::ListVisibleVersionHistory(int64_t table_id,
                                                    std::vector<VisibleVersionRow>& out) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionListVisibleHistory);
  statement.BindInt64(1, table_id);
  Require(statement, "list visible version history");
  for (auto& entry : ReadVisibleVersionRows(statement)) {
    out.push_back(std::move(entry));
  }
}

void DuckdbMetadataStore::ListLedgerTablePaths(std::vector<std::pair<int64_t, std::string>>& out) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionListLedgerTables);
  Require(statement, "list ledger tables");
  for (auto& entry : ReadLedgerTablePathRows(statement)) {
    out.push_back(std::move(entry));
  }
}

void DuckdbMetadataStore::ListStaleTransactions(int64_t before_unix_seconds,
                                                std::vector<std::string>& out) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionListStaleTransactions);
  statement.BindText(1, Iso8601FromUnixSeconds(before_unix_seconds));
  Require(statement, "list stale transactions");
  for (auto& txid : ReadTextRows(statement)) {
    out.push_back(std::move(txid));
  }
}

bool DuckdbMetadataStore::SnapshotAtTime(int64_t unix_seconds, int64_t& snapshot_tsn) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionRetentionFloor);
  statement.BindInt64(1, unix_seconds);
  Require(statement, "read the snapshot tsn at time");
  snapshot_tsn = statement.Rows() == 0 ? 0 : statement.Int64At(0, 0, "the snapshot tsn at time");
  return true;
}

bool DuckdbMetadataStore::ReadCatalog(const std::string& name, CatalogInfo& catalog) {
  DuckStatement statement(Slot(), kGetCatalog);
  statement.BindText(1, name);
  Require(statement, "read catalog");
  return ReadSingleCatalogRow(statement, catalog);
}

bool DuckdbMetadataStore::ReadSchema(int64_t catalog_id, const std::string& name,
                                     SchemaInfo& schema) {
  DuckStatement statement(Slot(), kGetSchema);
  statement.BindInt64(1, catalog_id);
  statement.BindText(2, name);
  Require(statement, "read schema");
  return ReadSingleSchemaRow(statement, schema);
}

bool DuckdbMetadataStore::ReadTable(int64_t schema_id, const std::string& name, TableInfo& table) {
  DuckStatement statement(Slot(), kGetTable);
  statement.BindInt64(1, schema_id);
  statement.BindText(2, name);
  Require(statement, "read table");
  return ReadSingleTableRow(statement, table);
}

bool DuckdbMetadataStore::ReadTableById(int64_t table_id, TableInfo& table) {
  DuckStatement statement(Slot(), kGetTableById);
  statement.BindInt64(1, table_id);
  Require(statement, "read table by id");
  return ReadSingleTableRow(statement, table);
}

bool DuckdbMetadataStore::HasActiveWriter(int64_t table_id, const std::string& except_txid) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionActiveParticipant);
  statement.BindInt64(1, table_id);
  statement.BindText(2, except_txid);
  Require(statement, "check active writer");
  return statement.Rows() > 0;
}

bool DuckdbMetadataStore::HasActiveWriterInCatalog(const std::string& catalog_name) {
  const auto lease = Acquire();
  DuckStatement statement(Slot(), kTransactionActiveParticipantInCatalog);
  statement.BindText(1, catalog_name);
  Require(statement, "check active catalog writer");
  return statement.Rows() > 0;
}

bool DuckdbMetadataStore::ReadIndex(const std::string& name, IndexInfo& index) {
  DuckStatement statement(Slot(), kGetIndex);
  statement.BindText(1, name);
  Require(statement, "read index");
  return ReadSingleIndexRow(statement, index);
}

bool DuckdbMetadataStore::ReadFunction(const std::string& name, FunctionInfo& result) {
  DuckStatement statement(Slot(), kGetFunction);
  statement.BindText(1, name);
  Require(statement, "read function");
  return ReadSingleFunctionRow(statement, result);
}

}
