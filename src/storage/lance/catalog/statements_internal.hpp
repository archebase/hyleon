#pragma once

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "hyleon/metadata/metadata_store.hpp"

namespace duckdb::hyleon::storage::lance::catalog {

enum class HyleonCatalogStmtKind : uint8_t {
  CreateDatabase = 1,
  DropDatabase = 2,
  CreateTableLocation = 3,
  SetTableSchema = 4,
  SetTableLocation = 5,
  SwapTables = 6,
  PurgeTable = 7,
  RestoreTable = 8,
  PurgeSchema = 9,
  PurgeDatabase = 10,
  RestoreSchema = 11,
  RestoreDatabase = 12,
  SetStatisticsRetention = 13,
  AddPartition = 14,
  EnableMemWal = 15
};

struct HyleonCatalogParseData final : public ParserExtensionParseData {
  explicit HyleonCatalogParseData(HyleonCatalogStmtKind kind_p) : kind(kind_p) {}

  HyleonCatalogStmtKind kind;
  bool if_not_exists = false;
  bool if_exists = false;
  bool read_only = false;
  string name;
  string uri;
  string catalog;
  string schema;
  string table;
  string location;
  string target_catalog;
  string target_schema;
  string target_table;
  string endpoint;
  string new_name;
  int64_t retention = 0;
  string partition_name;
  int64_t partition_lower = 0;
  int64_t partition_upper = 0;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override {
    auto out = make_uniq<HyleonCatalogParseData>(kind);
    out->if_not_exists = if_not_exists;
    out->if_exists = if_exists;
    out->read_only = read_only;
    out->name = name;
    out->uri = uri;
    out->catalog = catalog;
    out->schema = schema;
    out->table = table;
    out->location = location;
    out->target_catalog = target_catalog;
    out->target_schema = target_schema;
    out->target_table = target_table;
    out->endpoint = endpoint;
    out->new_name = new_name;
    out->retention = retention;
    out->partition_name = partition_name;
    out->partition_lower = partition_lower;
    out->partition_upper = partition_upper;
    return out;
  }

  [[nodiscard]] string ToString() const override {
    switch (kind) {
      case HyleonCatalogStmtKind::CreateDatabase:
        return "CREATE DATABASE " + name;
      case HyleonCatalogStmtKind::DropDatabase:
        return "DROP DATABASE " + name;
      case HyleonCatalogStmtKind::CreateTableLocation:
        return "CREATE TABLE " + schema + "." + table + " LOCATION '" + location + "'";
      case HyleonCatalogStmtKind::SetTableSchema:
        return "ALTER TABLE " + schema + "." + table + " SET SCHEMA " + target_schema;
      case HyleonCatalogStmtKind::SetTableLocation:
        return "ALTER TABLE " + schema + "." + table + " SET LOCATION '" + location + "'";
      case HyleonCatalogStmtKind::SwapTables:
        return "ALTER TABLE " + schema + "." + table + " SWAP WITH " + target_schema + "." +
               target_table;
      case HyleonCatalogStmtKind::PurgeTable:
        return "PURGE TABLE " + schema + "." + table;
      case HyleonCatalogStmtKind::RestoreTable:
        return "RESTORE TABLE " + schema + "." + table +
               (new_name.empty() ? string() : " AS " + new_name);
      case HyleonCatalogStmtKind::PurgeSchema:
        return "PURGE SCHEMA " + (catalog.empty() ? string() : catalog + ".") + schema;
      case HyleonCatalogStmtKind::PurgeDatabase:
        return "PURGE DATABASE " + name;
      case HyleonCatalogStmtKind::RestoreSchema:
        return "RESTORE SCHEMA " + (catalog.empty() ? string() : catalog + ".") + schema +
               (new_name.empty() ? string() : " AS " + new_name);
      case HyleonCatalogStmtKind::RestoreDatabase:
        return "RESTORE DATABASE " + name + (new_name.empty() ? string() : " AS " + new_name);
      case HyleonCatalogStmtKind::SetStatisticsRetention:
        return "ALTER TABLE " + schema + "." + table +
               " SET (statistics_retention = " + std::to_string(retention) + ")";
      case HyleonCatalogStmtKind::AddPartition:
        return "ALTER TABLE " + schema + "." + table + " ADD PARTITION " + partition_name;
      case HyleonCatalogStmtKind::EnableMemWal:
        return "ALTER TABLE " + schema + "." + table + " ENABLE MEM_WAL";
      default:
        return "HYLEON CATALOG";
    }
  }
};

struct HyleonCatalogStatementState : public GlobalTableFunctionState {
  bool finished = false;
};

template <class BIND_DATA>
const BIND_DATA* BeginCatalogStatement(ClientContext& context, TableFunctionInput& data,
                                       DataChunk& output) {
  auto& state = data.global_state->Cast<HyleonCatalogStatementState>();
  if (state.finished) {
    output.SetChildCardinality(0);
    return nullptr;
  }
  const auto* bind_data = &data.bind_data->Cast<BIND_DATA>();
  CheckLanceStatementIsAutoCommit(context);
  state.finished = true;
  return bind_data;
}

template <class BIND_DATA>
unique_ptr<FunctionData> FinishCatalogStatementBind(unique_ptr<BIND_DATA> bind_data,
                                                    vector<LogicalType>& return_types,
                                                    vector<Identifier>& names) {
  return_types = {LogicalType::BOOLEAN};
  names = {Identifier("ok")};
  return bind_data;
}

struct SubtreeTableRow {
  ::hyleon::metadata::TableInfo table;
  string schema_name;
  string schema_location;
};

unique_ptr<GlobalTableFunctionState> HyleonCatalogStatementInit(ClientContext& context,
                                                                TableFunctionInitInput& input);

LanceRegistryCatalog RequireRegistryCatalog(ClientContext& context, const string& name,
                                            LanceCatalogCapability needed);
string ResolvedCatalogName(ClientContext& context, const string& name);
LanceRegistryCatalog ResolveStatementCatalog(ClientContext& context, const string& name,
                                             LanceCatalogCapability needed);
LanceRegistryCatalog ResolveLifecycleCatalog(ClientContext& context, const string& name);
::hyleon::metadata::SchemaInfo RequireRegistrySchema(const LanceRegistryCatalog& catalog,
                                                     const string& name);

std::vector<::hyleon::metadata::SchemaInfo> AllSchemasOf(::hyleon::metadata::MetadataStore& store,
                                                         int64_t catalog_id);
std::vector<SubtreeTableRow> CatalogTableRows(::hyleon::metadata::MetadataStore& store,
                                              int64_t catalog_id);
std::vector<SubtreeTableRow> SchemaTableRows(::hyleon::metadata::MetadataStore& store,
                                             int64_t schema_id, const string& schema_name,
                                             const string& schema_location);
string SubtreeDatasetPath(const string& catalog_location, const SubtreeTableRow& row);
void EnsurePurgeDatasetsAreNotRoots(::hyleon::metadata::MetadataStore& store,
                                    const string& catalog_location,
                                    const std::vector<SubtreeTableRow>& rows,
                                    const string& object_phrase, const string& object_name);
std::set<int64_t> EnsureOtherObjectsDoNotNameDatasets(::hyleon::metadata::MetadataStore& store,
                                                      const std::string& object_phrase,
                                                      const string& object_name,
                                                      const string& catalog_location,
                                                      const std::vector<SubtreeTableRow>& rows);
std::set<std::string> DatasetPathsOutside(::hyleon::metadata::MetadataStore& store,
                                          const std::set<int64_t>& target_ids);
void EnsureSubtreeDatasetsReadable(ClientContext& context, const string& catalog_location,
                                   const std::vector<SubtreeTableRow>& rows,
                                   const string& object_phrase, const string& object_name);
void EnsureNotPartiallyPurged(const string& purge_started_at, const string& object_phrase,
                              const string& object_name, const string& purge_started);
bool DatasetPathExists(ClientContext& context, const string& path);
void RemoveSubtreeDatasets(ClientContext& context, const string& catalog_location,
                           const std::vector<SubtreeTableRow>& rows);

void AssignCatalogTableName(const QualifiedName& name, string& catalog, string& schema,
                            string& table);
void AssignCatalogSchemaName(const QualifiedName& name, string& catalog, string& schema);
void RequireNameParts(const QualifiedName& name, size_t max_parts, const char* statement);
Value CatalogOptionValue(unique_ptr<ParsedExpression>& expression);
void ApplyCreateDatabaseOptions(case_insensitive_map_t<unique_ptr<ParsedExpression>>& options,
                                HyleonCatalogParseData& data);
int64_t PartitionBoundOf(const ParsedExpression& bound);

TableFunction HyleonInternalAddPartitionTableFunction();
TableFunction HyleonInternalRegisterTableTableFunction();
TableFunction HyleonInternalRestoreTableTableFunction();
TableFunction HyleonInternalSetTableLocationTableFunction();
TableFunction HyleonInternalSwapTablesTableFunction();
TableFunction HyleonInternalSetTableSchemaTableFunction();
TableFunction HyleonInternalPurgeTableTableFunction();
TableFunction HyleonInternalEnableMemWalTableFunction();
TableFunction HyleonInternalSetStatisticsRetentionTableFunction();
TableFunction HyleonInternalCreateDatabaseTableFunction();
TableFunction HyleonInternalDropDatabaseTableFunction();
TableFunction HyleonInternalRestoreDatabaseTableFunction();
TableFunction HyleonInternalPurgeDatabaseTableFunction();
TableFunction HyleonInternalRestoreSchemaTableFunction();
TableFunction HyleonInternalPurgeSchemaTableFunction();

}  // namespace duckdb::hyleon::storage::lance::catalog
