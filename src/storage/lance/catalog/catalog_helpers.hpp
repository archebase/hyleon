#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "catalog_state.hpp"
#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "hyleon/metadata/metadata_store.hpp"

namespace duckdb::hyleon::storage::lance::catalog {

class LanceSchemaEntry;

string FindLanceNamespaceOption(const AttachInfo& info, std::string_view name);
string LanceNamespaceHeaders(const AttachInfo& info);
string RestTablePrefix(const string& namespace_id, const string& delimiter);
string RestTablePrefixedId(const string& prefix, const string& leaf_id);
LanceNamespaceTarget ResolveRestNamespaceTarget(ClientContext& context,
                                                const LanceRestNamespaceConfig& ns);
LanceRestTableId ResolveRestTableId(ClientContext& context, const LanceRestNamespaceConfig& ns,
                                    const LanceNamespaceTarget& target, const string& leaf_id);
LanceRestNamespaceCreateOutcome CreateRestNamespaceTable(
    const LanceRestNamespaceConfig& ns, const string& leaf_id, string table_id,
    const std::function<bool(const string&, LanceNamespaceTableDescription&)>& try_create);
vector<string> ListDirectoryNamespaceTables(const LanceDirectoryNamespaceConfig& ns);
vector<string> ListRestNamespaceTables(const string& endpoint, const string& namespace_id,
                                       const string& bearer_token, const string& api_key,
                                       const string& delimiter, const string& headers_tsv);
bool DirectoryNamespaceTableExists(const LanceDirectoryNamespaceConfig& ns,
                                   const string& table_name);
LanceDatasetPresence DirectoryNamespaceDatasetPresence(optional_ptr<ClientContext> context,
                                                       const LanceDirectoryNamespaceConfig& ns,
                                                       const string& table_name, string& out_error);
void DropDirectoryNamespaceTable(const LanceDirectoryNamespaceConfig& ns, const string& table_name);
bool LanceReplacementReusesDataset(ClientContext& context, const string& path);
void RemoveDirectoryNamespaceTable(ClientContext& context, const LanceDirectoryNamespaceConfig& ns,
                                   const LanceNamespaceTableDataset& dataset);

bool DropMaterializedEntry(CatalogSet& set, CatalogTransaction transaction, const Identifier& name,
                           bool cascade, bool drop_internal,
                           optional_ptr<CatalogEntry> replaced_entry);
void InvalidateMaterializedTableEntry(ClientContext& context, SchemaCatalogEntry& schema,
                                      const Identifier& table_name);
void ClearAllPendingCatalogEntries(transaction_t txid);
void ApplyPendingCatalogDrops(ClientContext& context, transaction_t txid);
void ApplyPendingCatalogAlters(ClientContext& context, transaction_t txid);
void ApplyPendingCatalogRenames(ClientContext& context, transaction_t txid);
void ApplyPendingSchemaDrops(ClientContext& context, transaction_t txid);

string CreateTableModeFromConflict(OnCreateConflict on_conflict);
string CreateTableOptionValue(const ParsedExpression& expression, const char* option_name);
optional_ptr<const ParsedExpression> FindCreateTableOption(const CreateTableInfo& create_info,
                                                           const char* option_name);
string ReadCreateTableStringOption(const CreateTableInfo& create_info, const char* option_name);
string GetCreateTableDataStorageVersionOption(const CreateTableInfo& create_info);
void CaptureDirectoryNamespaceNames(optional_ptr<ClientContext> context,
                                    LanceDirectoryNamespaceConfig& ns);
shared_ptr<LanceDirectoryNamespaceConfig> MakeSchemaDirectoryNamespace(
    const shared_ptr<LanceDirectoryNamespaceConfig>& parent, const string& schema_name);
bool EnableMemWalForCreateTable(const CreateTableInfo& create_info, bool rest_namespace);
void CleanupFailedMemWalDataset(ClientContext& context, const LanceCreateTableSetup& setup);
void InitializeCreatedMemWal(ClientContext& context, const LanceCreateTableSetup& setup,
                             LanceDatasetHandle& dataset,
                             const vector<string>& primary_key_columns);
void PersistCreateTableDefaultsAndConstraints(ClientContext& context, CreateTableInfo& create_info,
                                              const LanceCreateTableSetup& setup,
                                              bool enable_mem_wal);
CopyInfo BuildLanceCreateTableAsCopyInfo(const LanceCreateTableAsTarget& target,
                                         const CreateTableInfo& create_info,
                                         const string& data_storage_version);
void LanceRenameTable(ClientContext& context, LanceSchemaEntry& schema_entry, AlterInfo& info);
void CheckLanceCatalogWritable(Catalog& catalog, const string& operation);

}  // namespace duckdb::hyleon::storage::lance::catalog
