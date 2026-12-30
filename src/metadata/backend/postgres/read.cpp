#include <cstdint>
#include <utility>
#include <vector>
#include "../../detail/metadata_postgres_store.hpp"
#include "format.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "sql_catalog.hpp"
#include "sql_index.hpp"
#include "sql_metadata.hpp"
#include "sql_transaction.hpp"

using namespace ::hyleon::metadata::detail;

namespace hyleon::metadata {

std::vector<CatalogInfo> PostgresMetadataStore::ListCatalogs() {
  const auto lease = Acquire();
  auto result = Query(detail::kListCatalogs, {});
  return ReadCatalogRows(result);
}

std::vector<CatalogInfo> PostgresMetadataStore::ListAllCatalogs() {
  const auto lease = Acquire();
  auto result = Query(detail::kListAllCatalogs, {});
  return ReadCatalogRows(result);
}

CatalogTree PostgresMetadataStore::ListCatalogTrees(bool include_dropped_catalogs,
                                                    bool include_dropped_tables) {
  const auto lease = Acquire();
  CatalogTree tree;
  {
    auto result =
        Query(include_dropped_catalogs ? detail::kListAllCatalogs : detail::kListCatalogs, {});
    tree.catalogs = ReadCatalogRows(result);
  }
  if (tree.catalogs.empty()) {
    return tree;
  }
  std::vector<int64_t> catalog_ids;
  catalog_ids.reserve(tree.catalogs.size());
  for (const auto& catalog : tree.catalogs) {
    catalog_ids.push_back(catalog.id);
  }
  {
    auto result = Query(detail::kListLiveSchemasOfCatalogs, {CatalogIdArray(catalog_ids)});
    tree.schemas = ReadSchemaRows(result);
  }
  {
    auto result = Query(include_dropped_tables ? detail::kListDroppedTablesOfCatalogs
                                               : detail::kListLiveTablesOfCatalogs,
                        {CatalogIdArray(catalog_ids)});
    tree.tables = ReadTableRows(result);
  }
  return tree;
}

bool PostgresMetadataStore::GetCatalogById(int64_t catalog_id, CatalogInfo& catalog) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetCatalogById, {Number(catalog_id)});
  return ReadSingleCatalogRow(result, catalog);
}

bool PostgresMetadataStore::GetDeletedCatalog(const std::string& name, CatalogInfo& catalog) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetDeletedCatalog, {Text(name)});
  return ReadSingleCatalogRow(result, catalog);
}

bool PostgresMetadataStore::GetSchemaById(int64_t schema_id, SchemaInfo& schema) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetSchemaById, {Number(schema_id)});
  return ReadSingleSchemaRow(result, schema);
}

std::vector<SchemaInfo> PostgresMetadataStore::ListSchemas(int64_t catalog_id) {
  const auto lease = Acquire();
  auto result = Query(detail::kListSchemas, {Number(catalog_id)});
  return ReadSchemaRows(result);
}

std::vector<SchemaInfo> PostgresMetadataStore::ListDroppedSchemas(int64_t catalog_id) {
  const auto lease = Acquire();
  auto result = Query(detail::kListDroppedSchemas, {Number(catalog_id)});
  return ReadSchemaRows(result);
}

bool PostgresMetadataStore::GetDeletedSchema(int64_t catalog_id, const std::string& name,
                                             SchemaInfo& schema) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetDeletedSchema, {Number(catalog_id), Text(name)});
  return ReadSingleSchemaRow(result, schema);
}

bool PostgresMetadataStore::GetDeletedTable(int64_t schema_id, const std::string& name,
                                            TableInfo& table) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetDeletedTable, {Number(schema_id), Text(name)});
  return ReadSingleTableRow(result, table);
}

bool PostgresMetadataStore::GetTableById(int64_t table_id, TableInfo& table) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetTableById, {Number(table_id)});
  return ReadSingleTableRow(result, table);
}

std::vector<TableInfo> PostgresMetadataStore::ListTables(int64_t schema_id) {
  const auto lease = Acquire();
  auto result = Query(detail::kListTables, {Number(schema_id)});
  return ReadTableRows(result);
}

std::vector<TableInfo> PostgresMetadataStore::ListDroppedTables(int64_t schema_id) {
  const auto lease = Acquire();
  auto result = Query(detail::kListDroppedTables, {Number(schema_id)});
  return ReadTableRows(result);
}

bool PostgresMetadataStore::GetPartitionSpec(int64_t table_id, PartitionSpecInfo& spec) {
  const auto lease = Acquire();
  auto rows = Query(detail::kGetPartitionSpec, {Number(table_id)});
  return ReadSinglePartitionSpecRow(rows, spec);
}

std::vector<PartitionInfo> PostgresMetadataStore::ListPartitions(int64_t table_id) {
  const auto lease = Acquire();
  auto rows = Query(detail::kListPartitions, {Number(table_id)});
  return ReadPartitionRows(rows);
}

bool PostgresMetadataStore::GetPartition(int64_t table_id, const std::string& name,
                                         PartitionInfo& partition) {
  const auto lease = Acquire();
  auto rows = Query(detail::kGetPartition, {Number(table_id), Text(name)});
  return ReadSinglePartitionRow(rows, partition);
}

std::vector<StatisticsInfo> PostgresMetadataStore::ListStatistics(int64_t table_id) {
  const auto lease = Acquire();
  auto result = Query(detail::kListStatistics, {Number(table_id)});
  return ReadStatisticsRows(result);
}

bool PostgresMetadataStore::GetIndexById(int64_t index_id, IndexInfo& index) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetIndexById, {Number(index_id)});
  return ReadSingleIndexRow(result, index);
}

bool PostgresMetadataStore::GetIndexAtSnapshot(const std::string& name, int64_t snapshot_tsn,
                                               IndexInfo& index) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetIndexAtSnapshot, {Text(name), Number(snapshot_tsn)});
  return ReadSingleIndexRow(result, index);
}

bool PostgresMetadataStore::GetIndexByIdAtSnapshot(int64_t index_id, int64_t snapshot_tsn,
                                                   IndexInfo& index) {
  const auto lease = Acquire();
  auto result = Query(detail::kGetIndexByIdAtSnapshot, {Number(index_id), Number(snapshot_tsn)});
  return ReadSingleIndexRow(result, index);
}

std::vector<IndexInfo> PostgresMetadataStore::ListIndexes(int64_t table_id) {
  const auto lease = Acquire();
  auto result = Query(detail::kListIndexes, {Number(table_id)});
  return ReadIndexRows(result);
}

std::vector<IndexInfo> PostgresMetadataStore::ListIndexesAtSnapshot(int64_t table_id,
                                                                    int64_t snapshot_tsn) {
  const auto lease = Acquire();
  auto result = Query(detail::kListIndexesAtSnapshot, {Number(table_id), Number(snapshot_tsn)});
  return ReadIndexRows(result);
}

std::vector<IndexInfo> PostgresMetadataStore::ListIndexesForTable(int64_t table_id,
                                                                  bool include_deleted) {
  const auto lease = Acquire();
  auto result =
      Query(include_deleted ? detail::kListIndexesForTableIncludingDeleted : detail::kListIndexes,
            {Number(table_id)});
  return ReadIndexRows(result);
}

std::vector<IndexInfo> PostgresMetadataStore::ListDroppedIndexes(int64_t table_id) {
  const auto lease = Acquire();
  auto result = Query(detail::kListDroppedIndexes, {Number(table_id)});
  return ReadIndexRows(result);
}

std::vector<IndexInfo> PostgresMetadataStore::ListIndexes() {
  const auto lease = Acquire();
  auto result = Query(detail::kListAllIndexes, {});
  return ReadIndexRows(result);
}

std::vector<IndexInfo> PostgresMetadataStore::ListAllIndexesAtSnapshot(int64_t snapshot_tsn) {
  const auto lease = Acquire();
  auto result = Query(detail::kListAllIndexesAtSnapshot, {Number(snapshot_tsn)});
  return ReadIndexRows(result);
}

std::vector<IndexInfo> PostgresMetadataStore::ListIndexes(bool include_deleted) {
  const auto lease = Acquire();
  auto result = Query(
      include_deleted ? detail::kListAllIndexesIncludingDeleted : detail::kListAllIndexes, {});
  return ReadIndexRows(result);
}

std::vector<FunctionInfo> PostgresMetadataStore::ListFunctions() {
  const auto lease = Acquire();
  auto result = Query(detail::kListFunctions, {});
  return ReadFunctionRows(result);
}

bool PostgresMetadataStore::VisibleDatasetVersion(int64_t table_id, int64_t snapshot_tsn,
                                                  int64_t& version) {
  const auto lease = Acquire();
  auto result = Query(detail::kTransactionVisibleVersion, {Number(table_id), Number(snapshot_tsn)});
  if (result.Rows() == 0) {
    return false;
  }
  version = result.Int64At(0, 0, "the visible dataset version");
  return true;
}

MetadataBackend PostgresMetadataStore::Backend() const {
  return MetadataBackend::Postgres;
}

bool PostgresMetadataStore::LookupCatalogSchema(int64_t catalog_id, const std::string& name,
                                                int64_t snapshot_tsn, SchemaInfo& result) {
  const auto lease = Acquire();
  auto rows = Query(detail::kObjectVersionLookupSchema,
                    {Number(catalog_id), Text(name), Number(snapshot_tsn)});
  return ReadSingleSchemaVersionRow(rows, result);
}

bool PostgresMetadataStore::LookupCatalogTable(int64_t schema_id, const std::string& name,
                                               int64_t snapshot_tsn, TableInfo& result) {
  const auto lease = Acquire();
  auto rows = Query(detail::kObjectVersionLookupTable,
                    {Number(schema_id), Text(name), Number(snapshot_tsn)});
  return ReadSingleTableVersionRow(rows, result);
}

void PostgresMetadataStore::ListCatalogSchemas(int64_t catalog_id, int64_t snapshot_tsn,
                                               std::vector<SchemaInfo>& out) {
  const auto lease = Acquire();
  auto rows = Query(detail::kObjectVersionListSchemas, {Number(catalog_id), Number(snapshot_tsn)});
  for (auto& schema : ReadSchemaVersionRows(rows)) {
    out.push_back(std::move(schema));
  }
}

void PostgresMetadataStore::ListCatalogTables(int64_t schema_id, int64_t snapshot_tsn,
                                              std::vector<TableInfo>& out) {
  const auto lease = Acquire();
  auto rows = Query(detail::kObjectVersionListTables, {Number(schema_id), Number(snapshot_tsn)});
  for (auto& table : ReadTableVersionRows(rows)) {
    out.push_back(std::move(table));
  }
}

void PostgresMetadataStore::ListTransactionMemWalArtifacts(
    const std::string& txid, std::vector<std::pair<std::string, std::string>>& out) {
  const auto lease = Acquire();
  auto rows = Query(detail::kTransactionSelectParticipantMemWalRanges, {Text(txid)});
  for (auto& artifact : ReadTextPairRows(rows)) {
    out.push_back(std::move(artifact));
  }
}

void PostgresMetadataStore::VisibleMemWalTransactions(int64_t table_id, int64_t snapshot_tsn,
                                                      std::vector<std::string>& out) {
  const auto lease = Acquire();
  auto rows =
      Query(detail::kTransactionSelectMemWalVisible, {Number(table_id), Number(snapshot_tsn)});
  for (auto& txid : ReadTextRows(rows)) {
    out.push_back(std::move(txid));
  }
}

void PostgresMetadataStore::VisibleMemWalRanges(int64_t table_id, int64_t snapshot_tsn,
                                                std::vector<std::string>& out) {
  const auto lease = Acquire();
  auto rows =
      Query(detail::kTransactionSelectMemWalRanges, {Number(table_id), Number(snapshot_tsn)});
  for (auto& range_entry : ReadTextRows(rows)) {
    out.push_back(std::move(range_entry));
  }
}

void PostgresMetadataStore::ListVisibleVersionHistory(int64_t table_id,
                                                      std::vector<VisibleVersionRow>& out) {
  const auto lease = Acquire();
  auto rows = Query(detail::kTransactionListVisibleHistory, {Number(table_id)});
  for (auto& entry : ReadVisibleVersionRows(rows)) {
    out.push_back(std::move(entry));
  }
}

void PostgresMetadataStore::ListLedgerTablePaths(
    std::vector<std::pair<int64_t, std::string>>& out) {
  const auto lease = Acquire();
  auto rows = Query(detail::kTransactionListLedgerTables, {});
  for (auto& entry : ReadLedgerTablePathRows(rows)) {
    out.push_back(std::move(entry));
  }
}

void PostgresMetadataStore::ListStaleTransactions(int64_t before_unix_seconds,
                                                  std::vector<std::string>& out) {
  const auto lease = Acquire();
  auto rows = Query(detail::kTransactionListStaleTransactions,
                    {Text(Iso8601FromUnixSeconds(before_unix_seconds))});
  for (auto& txid : ReadTextRows(rows)) {
    out.push_back(std::move(txid));
  }
}

bool PostgresMetadataStore::SnapshotAtTime(int64_t unix_seconds, int64_t& snapshot_tsn) {
  const auto lease = Acquire();
  auto rows = Query(detail::kTransactionRetentionFloor, {Number(unix_seconds)});
  snapshot_tsn = rows.Rows() == 0 ? 0 : rows.Int64At(0, 0, "the snapshot tsn at time");
  return true;
}

bool PostgresMetadataStore::ReadCatalog(const std::string& name, CatalogInfo& catalog) {
  auto result = Query(detail::kGetCatalog, {Text(name)});
  return ReadSingleCatalogRow(result, catalog);
}

bool PostgresMetadataStore::ReadSchema(int64_t catalog_id, const std::string& name,
                                       SchemaInfo& schema) {
  auto result = Query(detail::kGetSchema, {Number(catalog_id), Text(name)});
  return ReadSingleSchemaRow(result, schema);
}

bool PostgresMetadataStore::ReadTable(int64_t schema_id, const std::string& name,
                                      TableInfo& table) {
  auto result = Query(detail::kGetTable, {Number(schema_id), Text(name)});
  return ReadSingleTableRow(result, table);
}

bool PostgresMetadataStore::ReadTableById(int64_t table_id, TableInfo& table) {
  auto result = Query(detail::kGetTableById, {Number(table_id)});
  return ReadSingleTableRow(result, table);
}

bool PostgresMetadataStore::ReadIndex(const std::string& name, IndexInfo& index) {
  auto result = Query(detail::kGetIndex, {Text(name)});
  return ReadSingleIndexRow(result, index);
}

bool PostgresMetadataStore::ReadFunction(const std::string& name, FunctionInfo& result) {
  auto statement = Query(detail::kGetFunction, {Text(name)});
  return ReadSingleFunctionRow(statement, result);
}

}
