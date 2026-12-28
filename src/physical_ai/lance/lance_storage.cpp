#include "duckdb/storage/storage_extension.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <functional>
#include <random>
#include <string_view>
#include <type_traits>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/copy_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_generator.hpp"
#include "duckdb/catalog/default/default_schemas.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/enums/access_mode.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/exception_format_value.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/operator/persistent/physical_batch_copy_to_file.hpp"
#include "duckdb/execution/operator/persistent/physical_copy_to_file.hpp"
#include "duckdb/execution/operator/scan/physical_empty_result.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/transaction.hpp"

#include "../auth/access_control.hpp"
#include "duckdb/planner/binder.hpp"
#include "exception_runner.hpp"
#include "json_support.hpp"
#include "lance_arrow_compat.hpp"
#include "lance_catalog_registry.hpp"
#include "lance_column_stats.hpp"
#include "lance_common.hpp"
#include "lance_dataset_cache.hpp"
#include "lance_dataset_name.hpp"
#include "lance_delete.hpp"
#include "lance_ffi.hpp"
#include "lance_index_incremental.hpp"
#include "lance_insert.hpp"
#include "lance_location_relative.hpp"
#include "lance_merge.hpp"
#include "lance_metadata_store.hpp"
#include "lance_session_state.hpp"
#include "lance_table_entry.hpp"
#include "lance_update.hpp"
#include "lance_write.hpp"
#include "lance_writer_sink.hpp"
#include "metadata/metadata_store.hpp"
#include "metadata/metadata_write_policy.hpp"
#include "pending_transaction_entries.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/uri.hpp"
#include "session_option.hpp"
#include "storage_path.hpp"
#include "string_util.hpp"
#include "test/lance_namespace_create_test_support.hpp"

#include <cstdint>
#include <cstring>

#include <cstdlib>
#include <string>
#include <system_error>
#include <utility>

namespace duckdb {

transaction_t TransactionId(const Transaction& transaction) {
  return transaction.Cast<DuckTransaction>().GetTransactionId();
}

transaction_t TransactionId(ClientContext& context, Catalog& catalog) {
  return TransactionId(Transaction::Get(context, catalog));
}

struct LanceDirectoryNamespaceConfig {
  string root;
  vector<string> option_keys;
  vector<string> option_values;
  bool names_captured = false;
  vector<string> captured_names;
};

struct LanceRestNamespaceConfig {
  LanceNamespaceEndpointOptions endpoint_options;
  string namespace_id;
};

namespace {

string FindLanceNamespaceOption(const AttachInfo& info, std::string_view name) {
  for (const auto& kv : info.options) {
    if (hyleon::pgwire::EqualFold(kv.first, name) && !kv.second.IsNull()) {
      return kv.second.DefaultCastAs(LogicalType::VARCHAR).GetValue<string>();
    }
  }
  return "";
}

string LanceNamespaceHeaders(const AttachInfo& info) {
  string headers_tsv;
  for (auto& part : StringUtil::Split(FindLanceNamespaceOption(info, "header"), ';')) {
    part = physical_ai::TrimSpaceCopy(part);
    auto eq_pos = part.find('=');
    if (eq_pos == string::npos || eq_pos == 0) {
      continue;
    }
    if (!headers_tsv.empty()) {
      headers_tsv += "\n";
    }
    headers_tsv += part.substr(0, eq_pos);
    headers_tsv += "\t";
    headers_tsv += part.substr(eq_pos + 1);
  }
  return headers_tsv;
}

string RestTablePrefix(const string& namespace_id, const string& delimiter) {
  if (namespace_id.empty()) {
    return "";
  }
  return namespace_id + (delimiter.empty() ? "$" : delimiter);
}

string RestTablePrefixedId(const string& prefix, const string& leaf_id) {
  if (prefix.empty() || StringUtil::StartsWith(leaf_id, prefix)) {
    return "";
  }
  return prefix + leaf_id;
}

}
namespace {

LanceNamespaceTarget ResolveRestNamespaceTarget(ClientContext& context,
                                                const LanceRestNamespaceConfig& ns) {
  return ResolveLanceNamespaceTarget(context, ns.endpoint_options);
}

}
struct LanceRestTableId {
  string table_id;
  bool exists = false;
};

namespace {

LanceRestTableId ResolveRestTableId(ClientContext& context, const LanceRestNamespaceConfig& ns,
                                    const LanceNamespaceTarget& target, const string& leaf_id) {
  auto prefixed_id =
      RestTablePrefixedId(RestTablePrefix(ns.namespace_id, ns.endpoint_options.delimiter), leaf_id);

  vector<string> discovered;
  string list_error;
  if (!TryLanceNamespaceListTables(context, target, ns.namespace_id, discovered, list_error)) {
    throw IOException("Failed to list tables from Lance namespace: " + LanceErrorText(list_error));
  }

  LanceRestTableId result;
  result.table_id = prefixed_id.empty() ? leaf_id : prefixed_id;
  for (auto& table : discovered) {
    if (!prefixed_id.empty() && hyleon::pgwire::EqualFold(table, prefixed_id)) {
      result.table_id = prefixed_id;
      result.exists = true;
      break;
    }
    if (hyleon::pgwire::EqualFold(table, leaf_id)) {
      result.table_id = leaf_id;
      result.exists = true;
      break;
    }
  }
  return result;
}

struct LanceRestNamespaceCreateOutcome {
  string table_id;
  LanceNamespaceTableDescription description;
};

LanceRestNamespaceCreateOutcome CreateRestNamespaceTable(
    const LanceRestNamespaceConfig& ns, const string& leaf_id, string table_id,
    const std::function<bool(const string&, LanceNamespaceTableDescription&)>& try_create) {
  LanceNamespaceTableDescription description;
  if (!try_create(table_id, description)) {
    auto prefixed_id = RestTablePrefixedId(
        RestTablePrefix(ns.namespace_id, ns.endpoint_options.delimiter), leaf_id);
    if (prefixed_id.empty() || table_id != prefixed_id) {
      ThrowLanceNamespaceCreateTable(description);
    }
    description = {};
    if (!try_create(leaf_id, description)) {
      ThrowLanceNamespaceCreateTable(description);
    }
    table_id = leaf_id;
  }
  if (description.location.empty()) {
    ThrowLanceNamespaceCreateTable(description);
  }
  return LanceRestNamespaceCreateOutcome{std::move(table_id), std::move(description)};
}

vector<string> ListDirectoryNamespaceTables(const LanceDirectoryNamespaceConfig& ns) {
  LanceStorageOptionPointers option_pointers(ns.option_keys, ns.option_values);

  const auto* ptr = lance_dir_namespace_list_tables(
      ns.root.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count());
  if (ptr == nullptr) {
    throw IOException("Failed to list tables from Lance directory namespace: " + ns.root +
                      LanceFormatErrorSuffix());
  }
  return LanceSplitFfiLines(ptr);
}

vector<string> ListRestNamespaceTables(const string& endpoint, const string& namespace_id,
                                       const string& bearer_token, const string& api_key,
                                       const string& delimiter, const string& headers_tsv) {
  LanceNamespaceAuthPointers const auth_pointers(bearer_token, api_key, delimiter, headers_tsv);

  const auto* ptr = lance_namespace_list_tables(
      endpoint.c_str(), namespace_id.c_str(), auth_pointers.BearerToken(), auth_pointers.ApiKey(),
      auth_pointers.Delimiter(), auth_pointers.HeadersTsv());
  if (ptr == nullptr) {
    throw IOException("Failed to list tables from Lance namespace: " +
                      physical_ai::JoinUrlPath(endpoint, namespace_id) + LanceFormatErrorSuffix());
  }
  return LanceSplitFfiLines(ptr);
}

bool DirectoryNamespaceTableExists(const LanceDirectoryNamespaceConfig& ns,
                                   const string& table_name) {
  auto tables = ListDirectoryNamespaceTables(ns);
  return std::ranges::any_of(tables, [&table_name](const std::string& table) {
    return hyleon::pgwire::EqualFold(table, table_name);
  });
}

LanceDatasetPresence DirectoryNamespaceDatasetPresence(optional_ptr<ClientContext> context,
                                                       const LanceDirectoryNamespaceConfig& ns,
                                                       const string& table_name,
                                                       string& out_error) {
  string dataset_uri;
  auto dataset = context
                     ? LanceOpenDatasetInDirNamespace(*context, ns.root, table_name, ns.option_keys,
                                                      ns.option_values, dataset_uri)
                     : LanceOpenDatasetInDirNamespaceWithoutSession(
                           ns.root, table_name, ns.option_keys, ns.option_values, dataset_uri);
  if (dataset) {
    return LanceDatasetPresence::READABLE;
  }
  const auto error = LanceConsumeLastError();
  out_error = LanceErrorText(error);
  if (error.code == LANCE_ERROR_DATASET_NOT_FOUND) {
    return LanceDatasetPresence::MISSING;
  }
  return LanceDatasetPresence::UNREADABLE;
}

void DropDirectoryNamespaceTable(const LanceDirectoryNamespaceConfig& ns,
                                 const string& table_name) {
  LanceStorageOptionPointers option_pointers(ns.option_keys, ns.option_values);

  auto rc =
      lance_dir_namespace_drop_table(ns.root.c_str(), table_name.c_str(), option_pointers.Keys(),
                                     option_pointers.Values(), option_pointers.Count());
  if (rc != 0) {
    throw IOException("Failed to drop Lance dataset: " +
                      physical_ai::JoinStoragePath(ns.root, LanceDatasetDirectoryName(table_name)) +
                      LanceFormatErrorSuffix());
  }
}

}
struct LanceNamespaceTableDataset {
  string table_name;
  string dataset_path;
};

namespace {

bool LanceReplacementReusesDataset(ClientContext& context, const string& path) {
  return !LanceStorageLocationMarkedForDeletion(context, path) &&
         LanceRegistryDatasetReadable(context, path);
}

void RemoveDirectoryNamespaceTable(ClientContext& context, const LanceDirectoryNamespaceConfig& ns,
                                   const LanceNamespaceTableDataset& dataset) {
  LanceInvalidateColumnStatsForPath(dataset.dataset_path);
  if (!hyleon::pgwire::UriHasScheme(dataset.dataset_path)) {
    RemoveLanceDatasetAt(context, dataset.dataset_path);
    return;
  }
  DropDirectoryNamespaceTable(ns, dataset.table_name);
}

bool DropMaterializedEntry(CatalogSet& set, CatalogTransaction transaction, const Identifier& name,
                           bool cascade, bool allow_drop_internal,
                           optional_ptr<CatalogEntry> replaced_entry) {
  if (!set.DropEntry(transaction, name, cascade, allow_drop_internal)) {
    return false;
  }
  if (replaced_entry) {
    set.CleanupEntry(*replaced_entry);
  }
  return true;
}

struct PendingCatalogDrop {
  SchemaCatalogEntry* schema = nullptr;
  Catalog* catalog = nullptr;
  int64_t schema_id = 0;
  string name;
};

struct PendingCatalogAlter {
  SchemaCatalogEntry* schema = nullptr;
  Catalog* catalog = nullptr;
  int64_t schema_id = 0;
  string name;
  unique_ptr<CatalogEntry> entry;
};

struct PendingCatalogRename {
  SchemaCatalogEntry* schema = nullptr;
  Catalog* catalog = nullptr;
  int64_t schema_id = 0;
  string old_name;
  string new_name;
  unique_ptr<CatalogEntry> entry;
};

struct PendingSchemaDrop {
  Catalog* catalog = nullptr;
  string name;
};

struct PendingCatalogCreate {
  int64_t schema_id = 0;
  string name;
  CatalogEntry* entry = nullptr;
};

struct PendingSchemaCreate {
  string name;
  SchemaCatalogEntry* entry = nullptr;
};

struct PendingCatalogLookup {
  int64_t schema_id = 0;
  const string* name = nullptr;
  bool by_new_name = false;
};

struct PendingSchemaLookup {
  const string* name = nullptr;
};

inline PendingCatalogLookup LookupCatalogName(int64_t schema_id, const string& name,
                                              bool by_new_name = false) {
  return {schema_id, &name, by_new_name};
}

inline PendingSchemaLookup LookupSchemaName(const string& name) {
  return {&name};
}

template <class ENTRY>
bool PendingEntryMatches(const ENTRY& entry, const PendingCatalogLookup& lookup) {
  if (entry.schema_id != lookup.schema_id) {
    return false;
  }
  if (lookup.name == nullptr) {
    return true;
  }
  if constexpr (std::is_same_v<ENTRY, PendingCatalogRename>) {
    return (lookup.by_new_name ? entry.new_name : entry.old_name) == *lookup.name;
  } else {
    return entry.name == *lookup.name;
  }
}

template <class ENTRY>
bool PendingEntryMatches(const ENTRY& entry, const PendingSchemaLookup& lookup) {
  return lookup.name == nullptr || entry.name == *lookup.name;
}

CatalogEntry* PendingEntryRawPointer(const PendingCatalogAlter& entry) {
  return entry.entry.get();
}

CatalogEntry* PendingEntryRawPointer(const PendingCatalogRename& entry) {
  return entry.entry.get();
}

CatalogEntry* PendingEntryRawPointer(const PendingCatalogCreate& entry) {
  return entry.entry;
}

SchemaCatalogEntry* PendingEntryRawPointer(const PendingSchemaCreate& entry) {
  return entry.entry;
}

template <class ENTRY>
PendingTransactionEntries<ENTRY>& PendingEntries() {
  static PendingTransactionEntries<ENTRY> state;
  return state;
}

template <class ENTRY>
void RecordPendingEntry(transaction_t txid, ENTRY entry) {
  PendingEntries<ENTRY>().Record(txid, std::move(entry));
}

template <class ENTRY>
vector<ENTRY> TakePendingEntries(transaction_t txid) {
  return PendingEntries<ENTRY>().Take(txid);
}

template <class ENTRY>
void ClearPendingEntries(transaction_t txid) {
  PendingEntries<ENTRY>().Clear(txid);
}

template <class ENTRY, class LOOKUP>
bool AnyPendingEntry(transaction_t txid, const LOOKUP& lookup) {
  return PendingEntries<ENTRY>().AnyOf(
      txid, [&](const ENTRY& entry) { return PendingEntryMatches(entry, lookup); });
}

template <class ENTRY, class LOOKUP>
auto FindPendingEntry(transaction_t txid, const LOOKUP& lookup) {
  using EntryPointer = decltype(PendingEntryRawPointer(std::declval<const ENTRY&>()));
  return PendingEntries<ENTRY>().Visit(txid, [&](const vector<ENTRY>& entries) -> EntryPointer {
    for (const auto& entry : entries) {
      if (PendingEntryMatches(entry, lookup)) {
        return PendingEntryRawPointer(entry);
      }
    }
    return nullptr;
  });
}

template <class ENTRY, class LOOKUP>
vector<decltype(PendingEntryRawPointer(std::declval<const ENTRY&>()))> ListPendingEntries(
    transaction_t txid, const LOOKUP& lookup) {
  using EntryPointer = decltype(PendingEntryRawPointer(std::declval<const ENTRY&>()));
  return PendingEntries<ENTRY>().Visit(txid, [&](const vector<ENTRY>& entries) {
    vector<EntryPointer> out;
    for (const auto& entry : entries) {
      if (PendingEntryMatches(entry, lookup)) {
        out.push_back(PendingEntryRawPointer(entry));
      }
    }
    return out;
  });
}

void ClearAllPendingCatalogEntries(transaction_t txid) {
  ClearPendingEntries<PendingCatalogDrop>(txid);
  ClearPendingEntries<PendingCatalogAlter>(txid);
  ClearPendingEntries<PendingCatalogRename>(txid);
  ClearPendingEntries<PendingCatalogCreate>(txid);
  ClearPendingEntries<PendingSchemaDrop>(txid);
  ClearPendingEntries<PendingSchemaCreate>(txid);
}

}
void InvalidateMaterializedTableEntry(ClientContext& context, SchemaCatalogEntry& schema,
                                      const Identifier& table_name) {
  (void)context;
  auto* duck_schema = dynamic_cast<DuckSchemaEntry*>(&schema);
  if (duck_schema == nullptr) {
    return;
  }
  auto& set = duck_schema->GetCatalogSet(CatalogType::TABLE_ENTRY);
  auto transaction = CatalogTransaction(schema.catalog.GetDatabase(), SYSTEM_TRANSACTION_TIMESTAMP,
                                        VisibilityBound::IncludingUncommitted());
  auto existing_entry = set.GetEntry(transaction, table_name);
  if (!existing_entry) {
    return;
  }
  DropMaterializedEntry(set, transaction, table_name, false, true, existing_entry);
}

class LanceDirectoryDefaultGenerator : public DefaultGenerator {
public:
  LanceDirectoryDefaultGenerator(Catalog& catalog, SchemaCatalogEntry& schema,
                                 shared_ptr<LanceDirectoryNamespaceConfig> ns)
      : DefaultGenerator(catalog), schema(schema), ns(std::move(ns)) {}

  [[nodiscard]] bool IsCapturedNames() const {
    return ns && ns->names_captured;
  }
  [[nodiscard]] bool HoldsName(const string& name) const {
    return std::ranges::any_of(ns->captured_names, [&name](const std::string& held) {
      return hyleon::pgwire::EqualFold(held, name);
    });
  }

  [[nodiscard]] bool LockDuringCreate() const override {
    return true;
  }

  unique_ptr<CatalogEntry> CreateDefaultEntry(ClientContext& context,
                                              const Identifier& entry_name) override {
    if (!ns) {
      throw InternalException("Lance directory namespace config is missing");
    }
    if (!IsSafeLanceDatasetName(entry_name.GetIdentifierName())) {
      return nullptr;
    }
    if (IsCapturedNames() && !HoldsName(entry_name.GetIdentifierName())) {
      return nullptr;
    }

    string dataset_uri;
    auto dataset = LanceOpenDatasetInDirNamespace(context, ns->root, entry_name.GetIdentifierName(),
                                                  ns->option_keys, ns->option_values, dataset_uri);
    if (dataset_uri.empty()) {
      dataset_uri = physical_ai::JoinStoragePath(
          ns->root, LanceDatasetDirectoryName(entry_name.GetIdentifierName()));
    }
    if (!dataset) {
      const auto error = LanceConsumeLastError();
      if (error.code == LANCE_ERROR_DATASET_NOT_FOUND) {
        return nullptr;
      }
      CreateTableInfo unreadable_info(schema, Identifier(entry_name));
      unreadable_info.internal = true;
      unreadable_info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
      auto entry = make_uniq<LanceTableEntry>(
          catalog, schema, unreadable_info,
          MakeDirectoryDatasetConfig(entry_name, std::move(dataset_uri)));
      entry->SetUnreadableDataset(LanceErrorText(error));
      return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(entry));
    }

    CreateTableInfo info(schema, Identifier(entry_name));
    info.internal = true;
    info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
    vector<string> coerced;
    LancePopulateColumnsFromDataset(context, dataset.Handle(), info.columns, &info.constraints,
                                    &coerced);

    auto entry = make_uniq<LanceTableEntry>(
        catalog, schema, info, MakeDirectoryDatasetConfig(entry_name, std::move(dataset_uri)));
    entry->SetCoercedColumnNames(std::move(coerced));
    return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(entry));
  }

  vector<Identifier> GetDefaultEntries() override {
    if (!ns) {
      return {};
    }
    if (IsCapturedNames()) {
      vector<Identifier> listed;
      listed.reserve(ns->captured_names.size());
      for (auto& name : ns->captured_names) {
        listed.emplace_back(name);
      }
      return listed;
    }
    vector<Identifier> entries;
    for (auto& name : ListDirectoryNamespaceTables(*ns)) {
      string presence_error;
      if (DirectoryNamespaceDatasetPresence(nullptr, *ns, name, presence_error) !=
          LanceDatasetPresence::MISSING) {
        entries.emplace_back(std::move(name));
      }
    }
    return entries;
  }

private:
  LanceNamespaceTableConfig MakeDirectoryDatasetConfig(const Identifier& entry_name,
                                                       string dataset_uri) {
    LanceNamespaceTableConfig cfg;
    cfg.kind = LanceNamespaceKind::Directory;
    cfg.root = ns->root;
    cfg.table_id = entry_name.GetIdentifierName();
    cfg.option_keys = ns->option_keys;
    cfg.option_values = ns->option_values;
    cfg.display_uri = std::move(dataset_uri);
    return cfg;
  }

  SchemaCatalogEntry& schema;
  shared_ptr<LanceDirectoryNamespaceConfig> ns;
};

class LanceRegistryDefaultGenerator : public DefaultGenerator {
public:
  LanceRegistryDefaultGenerator(Catalog& catalog, SchemaCatalogEntry& schema,
                                shared_ptr<LanceRegistryCatalog> registry, int64_t schema_id)
      : DefaultGenerator(catalog),
        schema(schema),
        registry(std::move(registry)),
        schema_id(schema_id) {}

  [[nodiscard]] bool LockDuringCreate() const override {
    return true;
  }

  unique_ptr<CatalogEntry> CreateDefaultEntry(ClientContext& context,
                                              const Identifier& entry_name) override {
    if (!registry) {
      throw InternalException("Lance registry catalog is missing");
    }
    hyleon::metadata::TableInfo row;
    if (!LanceRegistryLookupTable(*registry, schema_id, entry_name.GetIdentifierName(), row)) {
      return nullptr;
    }
    const auto path = LanceResolveRegistryLocation(registry->location, row.location);

    auto dataset = LanceOpenPathDataset(context, path);
    if (!dataset) {
      CreateTableInfo unreadable_info(schema, Identifier(entry_name));
      unreadable_info.internal = true;
      unreadable_info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
      auto entry =
          make_uniq<LanceTableEntry>(catalog, schema, unreadable_info, dataset.DisplayUri());
      entry->SetDisplayUri(path);
      entry->SetUnreadableDataset(LanceErrorText(LanceConsumeLastError()));
      return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(entry));
    }

    CreateTableInfo info(schema, Identifier(entry_name));
    info.internal = true;
    info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
    if (registry->store != nullptr) {
      hyleon::metadata::PartitionSpecInfo spec;
      if (registry->store->GetPartitionSpec(row.id, spec)) {
        info.partition_keys.push_back(
            make_uniq<ColumnRefExpression>(Identifier(spec.partition_column)));
      }
    }
    vector<string> coerced;
    LancePopulateColumnsFromDataset(context, dataset.Handle(), info.columns, &info.constraints,
                                    &coerced);

    auto entry = make_uniq<LanceTableEntry>(catalog, schema, info, dataset.DisplayUri());
    entry->SetDisplayUri(path);
    entry->SetPartitionMetadata(registry->store, row.id);
    entry->SetRegistryMetadata(registry->store, row.id);
    entry->SetCoercedColumnNames(std::move(coerced));
    LanceApplyTableCommentMetadata(dataset.Handle(), *entry);
    return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(entry));
  }

  vector<Identifier> GetDefaultEntries() override {
    if (!registry) {
      return {};
    }
    vector<Identifier> entries;
    for (auto& row : LanceRegistryListTables(*registry, schema_id)) {
      entries.emplace_back(row.name);
    }
    return entries;
  }

private:
  SchemaCatalogEntry& schema;
  shared_ptr<LanceRegistryCatalog> registry;
  int64_t schema_id;
};

namespace {

void PopulateLanceTableColumnsFromJsonSchema(ClientContext& context, const string& schema_json,
                                             ColumnList& out_columns,
                                             vector<string>* out_coerced_columns = nullptr) {
  OwnedArrowSchema schema_root;
  if (lance_json_arrow_schema_to_c(schema_json.c_str(), &schema_root.arrow_schema) != 0) {
    throw IOException(
        "Failed to convert JSON Arrow schema to C Data "
        "Interface" +
        LanceFormatErrorSuffix());
  }
  LancePopulateColumnsFromArrowSchema(context, schema_root.arrow_schema, out_columns,
                                      out_coerced_columns);
}

}
class LanceRestNamespaceDefaultGenerator : public DefaultGenerator {
public:
  LanceRestNamespaceDefaultGenerator(Catalog& catalog, SchemaCatalogEntry& schema,
                                     LanceNamespaceEndpointOptions endpoint_options,
                                     string namespace_id, string bearer_token, string api_key,
                                     string unavailable_reason)
      : DefaultGenerator(catalog),
        schema(schema),
        endpoint_options(std::move(endpoint_options)),
        namespace_id(std::move(namespace_id)),
        bearer_token(std::move(bearer_token)),
        api_key(std::move(api_key)),
        unavailable_reason(std::move(unavailable_reason)) {}

  unique_ptr<CatalogEntry> CreateDefaultEntry(ClientContext& context,
                                              const Identifier& entry_name) override {
    if (!unavailable_reason.empty()) {
      throw PermissionException("%s", unavailable_reason);
    }
    auto target = ResolveLanceNamespaceTarget(context, endpoint_options);
    if (target.bearer_token.empty() && target.api_key.empty() &&
        (!bearer_token.empty() || !api_key.empty())) {
      target.bearer_token = bearer_token;
      target.api_key = api_key;
    }

    vector<string> candidates = {entry_name.GetIdentifierName()};
    auto prefixed_id = RestTablePrefixedId(
        RestTablePrefix(namespace_id, endpoint_options.delimiter), entry_name.GetIdentifierName());
    if (!prefixed_id.empty()) {
      candidates.push_back(prefixed_id);
    }

    string unresolved_error;
    for (auto& table_id : candidates) {
      string schema_json;
      if (!TryDescribeTableWithSchema(table_id, target.bearer_token, target.api_key, schema_json)) {
        const auto error = LanceConsumeLastError();
        if (error.code != LANCE_ERROR_DATASET_NOT_FOUND && unresolved_error.empty()) {
          unresolved_error = LanceErrorText(error);
        }
        continue;
      }
      CreateTableInfo info(schema, Identifier(entry_name));
      info.internal = true;
      info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
      vector<string> coerced;
      PopulateLanceTableColumnsFromJsonSchema(context, schema_json, info.columns, &coerced);
      return MakeNamespaceEntry(table_id, std::move(info), std::move(coerced));
    }

    for (auto& table_id : candidates) {
      string table_uri;
      auto dataset = LanceOpenDatasetInNamespace(context, target, table_id, table_uri);
      if (!dataset) {
        const auto error = LanceConsumeLastError();
        if (error.code != LANCE_ERROR_DATASET_NOT_FOUND && unresolved_error.empty()) {
          unresolved_error = LanceErrorText(error);
        }
        continue;
      }
      CreateTableInfo info(schema, Identifier(entry_name));
      info.internal = true;
      info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
      vector<string> coerced;
      LancePopulateColumnsFromDataset(context, dataset.Handle(), info.columns, &info.constraints,
                                      &coerced);
      return MakeNamespaceEntry(table_id, std::move(info), std::move(coerced));
    }

    if (!unresolved_error.empty()) {
      throw IOException("Failed to read Lance table \"" + entry_name.GetIdentifierName() +
                        "\" in the namespace at \"" + endpoint_options.endpoint +
                        "\": " + unresolved_error);
    }
    return nullptr;
  }

  vector<Identifier> GetDefaultEntries() override {
    if (!unavailable_reason.empty()) {
      throw PermissionException("%s", unavailable_reason);
    }
    auto tables =
        ListRestNamespaceTables(endpoint_options.endpoint, namespace_id, bearer_token, api_key,
                                endpoint_options.delimiter, endpoint_options.headers_tsv);
    if (namespace_id.empty()) {
      vector<Identifier> result;
      result.reserve(tables.size());
      for (auto& table : tables) {
        result.emplace_back(std::move(table));
      }
      return result;
    }
    auto prefix = RestTablePrefix(namespace_id, endpoint_options.delimiter);
    for (auto& t : tables) {
      if (StringUtil::StartsWith(t, prefix)) {
        t = t.substr(prefix.size());
      }
    }
    vector<Identifier> result;
    result.reserve(tables.size());
    for (auto& table : tables) {
      result.emplace_back(std::move(table));
    }
    return result;
  }

private:
  unique_ptr<CatalogEntry> MakeNamespaceEntry(const string& table_id, CreateTableInfo info,
                                              vector<string> coerced_columns) {
    LanceNamespaceTableConfig cfg;
    cfg.kind = LanceNamespaceKind::Rest;
    cfg.endpoint_options = endpoint_options;
    cfg.table_id = table_id;
    auto entry = make_uniq<LanceTableEntry>(catalog, schema, info, std::move(cfg));
    entry->SetCoercedColumnNames(std::move(coerced_columns));
    return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(entry));
  }

  bool TryDescribeTableWithSchema(const string& table_id, const string& resolved_bearer,
                                  const string& resolved_api_key, string& out_schema_json) const {
    LanceNamespaceAuthPointers const auth_pointers(resolved_bearer, resolved_api_key,
                                                   endpoint_options.delimiter,
                                                   endpoint_options.headers_tsv);
    char* schema_ptr = nullptr;

    auto rc = lance_namespace_describe_table_with_schema(
        endpoint_options.endpoint.c_str(), table_id.c_str(), auth_pointers.BearerToken(),
        auth_pointers.ApiKey(), auth_pointers.Delimiter(), auth_pointers.HeadersTsv(), &schema_ptr);
    if (rc != 0 || (schema_ptr == nullptr)) {
      return false;
    }
    out_schema_json = LanceTakeFfiString(schema_ptr);
    return !out_schema_json.empty();
  }

  SchemaCatalogEntry& schema;
  LanceNamespaceEndpointOptions endpoint_options;
  string namespace_id;
  string bearer_token;
  string api_key;
  string unavailable_reason;
};

namespace {

string CreateTableModeFromConflict(OnCreateConflict on_conflict) {
  switch (on_conflict) {
    case OnCreateConflict::ERROR_ON_CONFLICT:
    case OnCreateConflict::IGNORE_ON_CONFLICT:
      return "create";
    case OnCreateConflict::REPLACE_ON_CONFLICT:
    case OnCreateConflict::ALTER_ON_CONFLICT:
      return "overwrite";
    default:
      break;
  }
  return "overwrite";
}

string CreateTableOptionValue(const ParsedExpression& expression, const char* option_name) {
  if (expression.GetExpressionClass() != ExpressionClass::CONSTANT) {
    throw BinderException("%s option must be a constant string", option_name);
  }
  const auto& constant = expression.Cast<ConstantExpression>();
  const auto literal = constant.GetLiteral().ToValue();
  if (literal.IsNull()) {
    throw BinderException("%s option cannot be NULL", option_name);
  }
  auto value = literal.DefaultCastAs(LogicalType::VARCHAR).GetValue<string>();
  value = physical_ai::TrimSpaceCopy(std::move(value));
  if (value.empty()) {
    throw BinderException("%s option cannot be empty", option_name);
  }
  return value;
}

optional_ptr<const ParsedExpression> FindCreateTableOption(const CreateTableInfo& create_info,
                                                           const char* option_name) {
  const auto it = create_info.options.find(option_name);
  if (it == create_info.options.end()) {
    return nullptr;
  }
  if (!it->second) {
    throw BinderException("%s option cannot be NULL", option_name);
  }
  return *it->second;
}

string ReadCreateTableStringOption(const CreateTableInfo& create_info, const char* option_name) {
  const auto option = FindCreateTableOption(create_info, option_name);
  if (!option) {
    return "";
  }
  return CreateTableOptionValue(*option, option_name);
}

string GetCreateTableDataStorageVersionOption(const CreateTableInfo& create_info) {
  return ReadCreateTableStringOption(create_info, "data_storage_version");
}

void CaptureDirectoryNamespaceNames(optional_ptr<ClientContext> context,
                                    LanceDirectoryNamespaceConfig& ns) {
  ns.names_captured = true;
  ns.captured_names.clear();
  for (auto& name : ListDirectoryNamespaceTables(ns)) {
    string presence_error;
    if (DirectoryNamespaceDatasetPresence(context, ns, name, presence_error) !=
        LanceDatasetPresence::MISSING) {
      ns.captured_names.push_back(std::move(name));
    }
  }
}

shared_ptr<LanceDirectoryNamespaceConfig> MakeSchemaDirectoryNamespace(
    const shared_ptr<LanceDirectoryNamespaceConfig>& parent, const string& schema_name) {
  auto ns = make_shared_ptr<LanceDirectoryNamespaceConfig>();
  ns->root = physical_ai::JoinStoragePath(parent->root, schema_name);
  ns->option_keys = parent->option_keys;
  ns->option_values = parent->option_values;
  return ns;
}

}
struct LanceCreateTableSetup {
  string dataset_path;
  vector<string> option_keys;
  vector<string> option_values;
  bool replaced_dataset = false;
  string registry_table_name;
  string registry_location;
  bool registry_replaces_row = false;
};

struct LanceCreateTableAsTarget {
  string registry_location;
  string dataset_path;
  bool prune_replaced_versions = false;
  bool registry_row_exists = false;
  bool registry_backed = false;
};

enum class LanceCreateTableAsOutcome : std::uint8_t { CONTINUE, RETURN_EMPTY };

class LanceCatalog;
class LanceSchemaEntry;

void LanceRenameTable(ClientContext& context, LanceSchemaEntry& schema_entry, AlterInfo& info);

namespace {

bool EnableMemWalForCreateTable(const CreateTableInfo& create_info, bool rest_namespace) {
  return !rest_namespace && create_info.partition_keys.empty();
}

void CleanupFailedMemWalDataset(ClientContext& context, const LanceCreateTableSetup& setup) {
  try {
    RemoveLanceDatasetAt(context, setup.dataset_path);
    LanceInvalidateColumnStatsForPath(setup.dataset_path);
  } catch (const std::exception& error) {
    DUCKDB_LOG_WARNING(context,
                       "hyleon: failed to clean up the dataset whose MemWAL "
                       "initialization failed "
                       "at %s: %s",
                       setup.dataset_path, error.what());
  }
}

void InitializeCreatedMemWal(ClientContext& context, const LanceCreateTableSetup& setup,
                             LanceDatasetHandle& dataset,
                             const vector<string>& primary_key_columns) {
  try {
    LanceInitializeMemWalForNewTable(dataset.Handle(), primary_key_columns);
  } catch (...) {
    if (!setup.replaced_dataset) {
      dataset = LanceDatasetHandle();
      CleanupFailedMemWalDataset(context, setup);
    }
    throw;
  }
}

void PersistCreateTableDefaultsAndConstraints(ClientContext& context, CreateTableInfo& create_info,
                                              const LanceCreateTableSetup& setup,
                                              bool enable_mem_wal) {
  if (create_info.columns.LogicalColumnCount() > 0 || !create_info.constraints.empty()) {
    auto dataset = LanceOpenResolvedDataset(context, setup.dataset_path, setup.option_keys,
                                            setup.option_values);
    if (!dataset) {
      throw IOException(
          LanceSuccessText("Failed to reopen the Lance dataset to store the "
                           "table defaults and constraints: " +
                               setup.dataset_path,
                           LanceErrorText(LanceConsumeLastError())));
    }
    for (const auto& col : create_info.columns.Logical()) {
      if (!col.HasDefaultValue()) {
        continue;
      }
      auto default_expr = col.DefaultValue().ToString();
      auto rc = lance_dataset_update_field_metadata(dataset.Handle(), col.Name().c_str(),
                                                    LANCE_FIELD_DEFAULT_EXPR_METADATA_KEY,
                                                    default_expr.c_str());
      if (rc != 0) {
        auto message = "Failed to store the default expression for column " + col.Name() +
                       " in the Lance dataset: " + setup.dataset_path;
        dataset = LanceDatasetHandle();
        throw IOException(message + LanceFormatErrorSuffix());
      }
    }
    LancePersistConstraints(dataset.Handle(), create_info.constraints);
    const auto primary_key_columns = LancePrimaryKeyColumns(create_info.constraints);
    if (enable_mem_wal) {
      InitializeCreatedMemWal(context, setup, dataset, primary_key_columns);
    } else if (primary_key_columns.size() > 1) {
      InitializeCreatedMemWal(context, setup, dataset, primary_key_columns);
      if (lance_dataset_mem_wal_detach(dataset.Handle()) != 0) {
        if (!setup.replaced_dataset) {
          dataset = LanceDatasetHandle();
          CleanupFailedMemWalDataset(context, setup);
        }
        throw IOException("Failed to store the primary key metadata in the Lance dataset" +
                          LanceFormatErrorSuffix());
      }
    }
  }
}

CopyInfo BuildLanceCreateTableAsCopyInfo(const LanceCreateTableAsTarget& target,
                                         const CreateTableInfo& create_info,
                                         const string& data_storage_version) {
  auto mode = target.registry_backed ? string("overwrite")
                                     : CreateTableModeFromConflict(create_info.on_conflict);
  CopyInfo copy_info;
  copy_info.is_from = false;
  copy_info.format = "lance";
  copy_info.file_path = target.dataset_path;
  copy_info.options["mode"] = {Value(mode)};
  if (!data_storage_version.empty()) {
    copy_info.options["data_storage_version"] = {Value(data_storage_version)};
  }
  return copy_info;
}

}
class LanceSchemaEntry final : public DuckSchemaEntry {
public:
  LanceSchemaEntry(Catalog& catalog, CreateSchemaInfo& info,
                   shared_ptr<LanceDirectoryNamespaceConfig> directory_ns,
                   shared_ptr<LanceRestNamespaceConfig> rest_ns)
      : DuckSchemaEntry(catalog, info),
        directory_ns(std::move(directory_ns)),
        rest_ns(std::move(rest_ns)) {}

  unique_ptr<CreateInfo> GetInfo() const override {
    auto info = DuckSchemaEntry::GetInfo();
    if (name.GetIdentifierName() == LANCE_DEFAULT_SCHEMA) {
      info->Cast<CreateSchemaInfo>().on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
    }
    return info;
  }

  void SetRegistry(shared_ptr<LanceRegistryCatalog> registry, hyleon::metadata::SchemaInfo schema) {
    registry_catalog = std::move(registry);
    registry_schema = std::move(schema);
  }

  bool IsRegistryBacked() const {
    return registry_catalog != nullptr;
  }
  const shared_ptr<LanceRegistryCatalog>& RegistryCatalog() const {
    return registry_catalog;
  }
  int64_t RegistrySchemaId() const {
    return registry_schema.id;
  }
  const hyleon::metadata::SchemaInfo& RegistrySchema() const {
    return registry_schema;
  }

  void SetTableDefaultGenerator(DefaultGenerator* generator) {
    table_default_generator = generator;
  }

  const shared_ptr<LanceDirectoryNamespaceConfig>& GetDirectoryNamespace() const {
    return directory_ns;
  }

  void CheckWritable(const string& operation);

  optional_ptr<CatalogEntry> LookupEntry(CatalogTransaction transaction,
                                         const EntryLookupInfo& lookup_info) override {
    if (lookup_info.GetCatalogType() != CatalogType::TABLE_ENTRY || !IsRegistryBacked()) {
      return DuckSchemaEntry::LookupEntry(transaction, lookup_info);
    }
    if (transaction.transaction == nullptr || transaction.context == nullptr) {
      return DuckSchemaEntry::LookupEntry(transaction, lookup_info);
    }
    const auto txid = transaction.transaction->Cast<DuckTransaction>().GetTransactionId();
    const auto name = lookup_info.GetEntryIdentifier().GetIdentifierName();
    if (AnyPendingEntry<PendingCatalogDrop>(txid, LookupCatalogName(RegistrySchemaId(), name))) {
      return nullptr;
    }
    if (auto* created = FindPendingEntry<PendingCatalogCreate>(
            txid, LookupCatalogName(RegistrySchemaId(), name))) {
      return created;
    }
    if (auto* altered = FindPendingEntry<PendingCatalogAlter>(
            txid, LookupCatalogName(RegistrySchemaId(), name))) {
      return altered;
    }
    if (AnyPendingEntry<PendingCatalogRename>(txid, LookupCatalogName(RegistrySchemaId(), name))) {
      return nullptr;
    }
    if (auto* renamed = FindPendingEntry<PendingCatalogRename>(
            txid, LookupCatalogName(RegistrySchemaId(), name, true))) {
      return renamed;
    }
    if (!registry_catalog || (registry_catalog->store == nullptr) ||
        registry_catalog->store->Backend() != hyleon::metadata::MetadataBackend::Postgres) {
      return DuckSchemaEntry::LookupEntry(transaction, lookup_info);
    }
    auto& context = transaction.GetContext();
    const auto snapshot_tsn =
        LanceEnsureTransactionSnapshot(context, catalog, *registry_catalog->store);
    return LookupRegistryTable(context, name, snapshot_tsn);
  }

  optional_ptr<CatalogEntry> LookupRegistryTable(ClientContext& context, const string& name,
                                                 int64_t snapshot_tsn);
  void Scan(ClientContext& context, CatalogType type,
            const std::function<void(CatalogEntry&)>& callback) override;
  void Scan(CatalogTransaction transaction, CatalogType type,
            const std::function<void(CatalogEntry&)>& callback) override;

  void Alter(CatalogTransaction transaction, AlterInfo& info) override {
    if (info.type == AlterType::ALTER_TABLE &&
        info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::RENAME_TABLE) {
      auto& context = transaction.GetContext();
      CheckWritable("ALTER TABLE");
      if (!IsRegistryBacked()) {
        CheckLanceStatementIsAutoCommit(context);
      }
      LanceRenameTable(context, *this, info);
      return;
    }
    auto& set = GetCatalogSet(info.GetCatalogType());
    optional_ptr<CatalogEntry> entry;
    if (IsRegistryBacked() && info.GetCatalogType() == CatalogType::TABLE_ENTRY &&
        transaction.context != nullptr) {
      entry = LookupEntry(transaction,
                          EntryLookupInfo(CatalogType::TABLE_ENTRY, info.GetQualifiedName()));
    } else {
      entry = set.GetEntry(transaction, info.GetQualifiedName().Name());
    }
    auto* lance_entry = entry ? TryAsLanceTableEntry(*entry) : nullptr;

    if (lance_entry == nullptr) {
      DuckSchemaEntry::Alter(transaction, info);
      return;
    }

    auto& context = transaction.GetContext();
    CheckWritable("ALTER TABLE");
    RequireLanceTableOwner(context, lance_entry->RegistryTableId(),
                           catalog.GetName().GetIdentifierName(),
                           lance_entry->ParentSchema().name.GetIdentifierName(),
                           lance_entry->name.GetIdentifierName(), "ALTER TABLE");
    if (info.type == AlterType::CHANGE_OWNERSHIP) {
      CheckLanceStatementIsAutoCommit(context);
      auto system_tx = CatalogTransaction::GetSystemTransaction(catalog.GetDatabase());
      system_tx.context = &context;
      if (!set.AlterOwnership(system_tx, info.Cast<ChangeOwnershipInfo>())) {
        throw CatalogException("Couldn't change ownership!");
      }
      return;
    }

    if (IsRegistryBacked() && lance_entry->RegistryTableId() > 0) {
      const string path = lance_entry->DatasetUri();
      auto alter =
          LanceBeginTrackedTableAlter(context, *lance_entry, path, lance_entry->DisplayUri());
      unique_ptr<CatalogEntry> updated;
      try {
        updated = lance_entry->AlterEntry(context, info);
      } catch (...) {
        alter.Settle(context, path);
        throw;
      }
      if (updated == nullptr) {
        alter.Finish(context, path);
        return;
      }
      alter.Finish(context, path);
      RecordPendingEntry<PendingCatalogAlter>(
          TransactionId(context, catalog),
          {this, &catalog, RegistrySchemaId(), info.GetQualifiedName().Name().GetIdentifierName(),
           std::move(updated)});
      return;
    }

    CheckLanceStatementIsAutoCommit(context);
    info.allow_internal = true;
    if (info.type == AlterType::SET_COMMENT) {
      auto& comment = info.Cast<SetCommentInfo>();
      string display_uri;
      LanceDatasetHandle dataset = LanceOpenTableDataset(context, *lance_entry, display_uri);
      try {
        LanceUpdateTableComment(dataset.Handle(), display_uri, comment.comment_value);
      } catch (...) {
        dataset = LanceDatasetHandle();
        throw;
      }
      dataset = LanceDatasetHandle();
      LanceInvalidateDatasetCacheForTable(context, *lance_entry);
    }
    auto system_tx = CatalogTransaction::GetSystemTransaction(catalog.GetDatabase());
    system_tx.context = &context;

    if (!set.AlterEntry(system_tx, info.GetQualifiedName().Name(), info)) {
      throw CatalogException::MissingEntry(info.GetCatalogType(), info.GetQualifiedName().Name(),
                                           string());
    }
  }

  void DropEntry(ClientContext& context, DropInfo& info) override {
    if (info.type != CatalogType::TABLE_ENTRY) {
      DuckSchemaEntry::DropEntry(context, info);
      return;
    }
    const bool registry_backed = IsRegistryBacked();
    if (!registry_backed) {
      CheckLanceStatementIsAutoCommit(context);
    }

    auto transaction = GetCatalogTransaction(context);
    auto& set = GetCatalogSet(info.type);
    optional_ptr<CatalogEntry> existing_entry;
    if (registry_backed && info.type == CatalogType::TABLE_ENTRY) {
      existing_entry = LookupEntry(
          transaction, EntryLookupInfo(CatalogType::TABLE_ENTRY, info.GetQualifiedName()));
    } else {
      existing_entry = set.GetEntry(transaction, info.GetQualifiedName().Name());
    }
    if (!existing_entry) {
      throw InternalException("Failed to drop entry \"%s\" - entry could not be found",
                              info.GetQualifiedName().Name().GetIdentifierName());
    }
    auto* lance_entry = TryAsLanceTableEntry(*existing_entry);
    if (lance_entry == nullptr) {
      DuckSchemaEntry::DropEntry(context, info);
      return;
    }
    CheckWritable("DROP TABLE");
    RequireLanceTableOwner(context, lance_entry->RegistryTableId(),
                           catalog.GetName().GetIdentifierName(), name.GetIdentifierName(),
                           lance_entry->name.GetIdentifierName(), "DROP TABLE");
    auto cache_key = LanceBuildDatasetCacheKeyForTable(context, *lance_entry);
    auto existing_type = existing_entry->type;

    if (registry_backed) {
      const auto txid = TransactionId(context, catalog);
      RecordPendingEntry<PendingCatalogDrop>(
          txid,
          {this, &catalog, RegistrySchemaId(), info.GetQualifiedName().Name().GetIdentifierName()});
      LanceRecordDdlDropTable(context, catalog, *RegistryCatalog()->store,
                              lance_entry->RegistryTableId(), RegistrySchemaId(),
                              info.GetQualifiedName().Name().GetIdentifierName());
      LanceInvalidateDatasetCacheForTable(context, *lance_entry);
      return;
    }

    UnregisterTable(context, {catalog.GetName().GetIdentifierName(), name.GetIdentifierName(),
                              info.GetQualifiedName().Name().GetIdentifierName()});

    const auto& table_name = info.GetQualifiedName().Name().GetIdentifierName();
    if (rest_ns) {
      const auto target = ResolveRestNamespaceTarget(context, *rest_ns);
      auto table_id = ResolveRestTableId(context, *rest_ns, target, table_name).table_id;
      string drop_error;
      if (!TryLanceNamespaceDropTable(context, target, table_id, drop_error)) {
        ThrowLanceNamespaceDropTable(drop_error);
      }
    } else {
      if (!IsSafeLanceDatasetName(table_name)) {
        ThrowUnsafeLanceNameForStatement("dataset", "DROP TABLE", table_name);
      }
      if (!directory_ns || directory_ns->root.empty()) {
        ThrowDirectoryNamespaceRootMissing();
      }
      LanceInvalidateColumnStatsForPath(
          physical_ai::JoinStoragePath(directory_ns->root, LanceDatasetDirectoryName(table_name)));
      DropDirectoryNamespaceTable(*directory_ns, table_name);
    }

    if (existing_type != CatalogType::TABLE_ENTRY && existing_type != CatalogType::VIEW_ENTRY) {
      throw InternalException("Unexpected catalog entry type for DROP TABLE: %s",
                              CatalogTypeToString(existing_type));
    }

    auto system_transaction = CatalogTransaction::GetSystemTransaction(catalog.GetDatabase());
    if (!DropMaterializedEntry(set, system_transaction, info.GetQualifiedName().Name(),
                               info.cascade, true, existing_entry)) {
      throw InternalException("Could not drop element because of an internal error");
    }

    LanceInvalidateDatasetCache(context, cache_key);
    InvalidateTableDefaults();
  }

  optional_ptr<CatalogEntry> CreateTable(CatalogTransaction transaction,
                                         BoundCreateTableInfo& info) override {
    CheckWritable("CREATE TABLE");
    auto& create_info = info.Base();
    if (create_info.temporary) {
      throw NotImplementedException("Lance ATTACH TYPE LANCE does not support TEMPORARY tables");
    }
    auto& context = transaction.GetContext();
    const auto catalog_name = catalog.GetName().GetIdentifierName();
    const auto schema_name = name.GetIdentifierName();
    const int64_t schema_id =
        IsRegistryBacked() ? RegistrySchemaId()
                           : ResolveLanceMetadataSchemaId(context, catalog_name, schema_name);
    RequireLanceSchemaCreate(context, schema_id, catalog_name, schema_name, "CREATE TABLE");
    const int64_t owner_id = hyleon::auth::CurrentRoleId(context).value_or(0);
    const bool registry_tx = IsRegistryBacked() && !context.transaction.IsAutoCommit();
    if (!registry_tx) {
      CheckLanceStatementIsAutoCommit(context);
    }
    auto data_storage_version = GetCreateTableDataStorageVersionOption(create_info);
    const bool enable_mem_wal = EnableMemWalForCreateTable(create_info, rest_ns != nullptr);
    LanceCreateTableSetup setup;

    if (!PrepareCreateTableDataset(context, create_info, setup)) {
      return nullptr;
    }

    vector<string> names;
    vector<LogicalType> types;
    names.reserve(create_info.columns.LogicalColumnCount());
    types.reserve(create_info.columns.LogicalColumnCount());
    for (const auto& col : create_info.columns.Logical()) {
      names.push_back(col.Name().GetIdentifierName());
      types.push_back(col.Type());
    }

    LanceWriterSink sink(std::move(names), std::move(types));
    sink.BuildSchema(context);
    LanceApplyColumnNullability(
        sink.Schema(), LanceColumnNullability(create_info.columns, create_info.constraints));

    auto mode = IsRegistryBacked() ? string("overwrite")
                                   : CreateTableModeFromConflict(create_info.on_conflict);
    const char* const data_storage_version_ptr =
        data_storage_version.empty() ? nullptr : data_storage_version.c_str();

    if (!IsRegistryBacked()) {
      UnregisterTable(context, {catalog.GetName().GetIdentifierName(), name.GetIdentifierName(),
                                create_info.GetTableName().GetIdentifierName()});
    }

    sink.Open(context, setup.dataset_path, mode.c_str(), setup.option_keys, setup.option_values,
              {data_storage_version_ptr, true, false}, {});
    auto rc = sink.Finish();
    if (rc != 0) {
      throw IOException("Failed to finalize Lance dataset write" + LanceFormatErrorSuffix());
    }

    PersistCreateTableDefaultsAndConstraints(context, create_info, setup, enable_mem_wal);

    if (setup.replaced_dataset) {
      LanceDropReplacedVersionsAfterWrite(context, setup.dataset_path, setup.option_keys,
                                          setup.option_values);
      InvalidateMaterializedTableEntry(context, *this,
                                       Identifier(create_info.GetTableName().GetIdentifierName()));
    }

    if (IsRegistryBacked()) {
      if (registry_tx) {
        const int64_t dataset_version = LanceDatasetLatestVersion(context, setup.dataset_path);
        const auto display_path =
            LanceResolveRegistryLocation(RegistryCatalog()->location, setup.registry_location);
        const int64_t table_id = LanceRecordDdlCreateTable(
            context, catalog, *RegistryCatalog()->store, RegistrySchemaId(),
            setup.registry_table_name, setup.registry_location, setup.dataset_path, display_path,
            dataset_version);
        CreateTableInfo local_info(*this, Identifier(setup.registry_table_name));
        local_info.columns = create_info.columns.Copy();
        for (const auto& constraint : create_info.constraints) {
          local_info.constraints.push_back(constraint->Copy());
        }
        auto entry = make_uniq<LanceTableEntry>(catalog, *this, local_info, setup.dataset_path);
        entry->SetDisplayUri(
            LanceResolveRegistryLocation(RegistryCatalog()->location, setup.registry_location));
        entry->SetRegistryMetadata(RegistryCatalog()->store, table_id);
        auto* entry_ptr = entry.get();
        LogicalDependencyList const dependencies;
        if (!GetCatalogSet(CatalogType::TABLE_ENTRY)
                 .CreateEntry(transaction, Identifier(setup.registry_table_name), std::move(entry),
                              dependencies)) {
          throw CatalogException("Could not create table \"%s\"", setup.registry_table_name);
        }
        RecordPendingEntry<PendingCatalogCreate>(
            TransactionId(context, catalog),
            {RegistrySchemaId(), setup.registry_table_name, entry_ptr});
        InvalidateTableDefaults();
        return entry_ptr;
      }
      hyleon::metadata::TableInfo created;
      if (setup.registry_replaces_row) {
        hyleon::metadata::RequireChanged(
            LanceRegistryReplaceTable(*RegistryCatalog(), RegistrySchemaId(),
                                      setup.registry_table_name, setup.registry_location, string(),
                                      created, owner_id),
            hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kCreate, "table",
                                               setup.registry_table_name});
      } else {
        hyleon::metadata::RequireChanged(
            LanceRegistryCreateTable(*RegistryCatalog(), RegistrySchemaId(),
                                     setup.registry_table_name, setup.registry_location, created,
                                     owner_id),
            hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kCreate, "table",
                                               setup.registry_table_name});
      }
      if (!create_info.partition_keys.empty()) {
        const auto& key = create_info.partition_keys[0]->Cast<ColumnRefExpression>();
        hyleon::metadata::PartitionSpecInfo spec;
        spec.table_id = created.id;
        spec.partition_column = key.ColumnNames().back().GetIdentifierName();
        spec.partition_method = "RANGE";
        spec.spec_json = R"({"column":")" + spec.partition_column + R"(","method":"RANGE"})";
        auto partition_result = RegistryCatalog()->store->CreatePartitionSpec(spec);
        if (partition_result == hyleon::metadata::WriteResult::Duplicate) {
          throw CatalogException("partition specification already exists for table \"%s\"",
                                 setup.registry_table_name);
        }
      }
      const int64_t dataset_version = LanceDatasetLatestVersion(context, setup.dataset_path);
      RegistryCatalog()->store->RecordDatasetBaseline(
          created.id, dataset_version,
          LanceResolveRegistryLocation(RegistryCatalog()->location, setup.registry_location));
    }

    InvalidateTableDefaults();
    return nullptr;
  }

private:
public:
  void InvalidateTableEntryDefaults() {
    InvalidateTableDefaults();
  }
  void InvalidateSnapshotEntries() {
    lock_guard<mutex> const guard(snapshot_entries_lock);
    snapshot_entries.clear();
    snapshot_name_entries.clear();
  }

private:
  void InvalidateTableDefaults() {
    if (table_default_generator == nullptr) {
      return;
    }
    table_default_generator->created_all_entries = false;
  }

  bool PrepareCreateTableDataset(ClientContext& context, CreateTableInfo& create_info,
                                 LanceCreateTableSetup& setup);
  bool PrepareRestCreateTable(ClientContext& context, CreateTableInfo& create_info,
                              LanceCreateTableSetup& setup);
  bool PrepareRegistryCreateTable(ClientContext& context, CreateTableInfo& create_info,
                                  LanceCreateTableSetup& setup);
  bool PrepareDirectoryCreateTable(ClientContext& context, CreateTableInfo& create_info,
                                   LanceCreateTableSetup& setup);

  shared_ptr<LanceDirectoryNamespaceConfig> directory_ns;
  shared_ptr<LanceRestNamespaceConfig> rest_ns;
  shared_ptr<LanceRegistryCatalog> registry_catalog;
  hyleon::metadata::SchemaInfo registry_schema;
  DefaultGenerator* table_default_generator = nullptr;
  mutex snapshot_entries_lock;
  unordered_map<string, unique_ptr<LanceTableEntry>> snapshot_entries;
  unordered_map<string, LanceTableEntry*> snapshot_name_entries;
};

optional_ptr<CatalogEntry> LanceSchemaEntry::LookupRegistryTable(ClientContext& context,
                                                                 const string& name,
                                                                 int64_t snapshot_tsn) {
  const auto name_key = name + ":" + to_string(snapshot_tsn);
  {
    lock_guard<mutex> const guard(snapshot_entries_lock);
    auto found = snapshot_name_entries.find(name_key);
    if (found != snapshot_name_entries.end()) {
      return found->second;
    }
  }
  hyleon::metadata::TableInfo row;
  if (!registry_catalog->store->LookupCatalogTable(RegistrySchemaId(), name, snapshot_tsn, row)) {
    return nullptr;
  }
  const auto key = to_string(row.id) + ":" + to_string(snapshot_tsn);
  {
    lock_guard<mutex> const guard(snapshot_entries_lock);
    auto found = snapshot_entries.find(key);
    if (found != snapshot_entries.end()) {
      return found->second.get();
    }
  }
  const auto path = LanceResolveRegistryLocation(registry_catalog->location, row.location);
  LanceResolvedStorageOptions const options(context, path);
  vector<string> keys = options.Keys();
  vector<string> values = options.Values();
  LanceAppendRegistrySnapshotOptions(context, catalog, *registry_catalog->store, row.id, keys,
                                     values);
  auto dataset = LanceOpenResolvedDataset(context, options.OpenPath(), keys, values);
  if (!dataset) {
    CreateTableInfo unreadable_info(*this, Identifier(row.name));
    unreadable_info.internal = true;
    unreadable_info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
    auto unreadable =
        make_uniq<LanceTableEntry>(catalog, *this, unreadable_info, options.OpenPath());
    unreadable->SetDisplayUri(path);
    unreadable->SetRegistryMetadata(registry_catalog->store, row.id);
    unreadable->SetUnreadableDataset(LanceErrorText(LanceConsumeLastError()));
    lock_guard<mutex> const guard(snapshot_entries_lock);
    // Concurrent scans can both miss the cache and build the same entry. The
    // loser must return the stored entry; returning its local unique_ptr after
    // emplace failed used to leave a dangling CatalogEntry in the scan result.
    auto [it, inserted] = snapshot_entries.emplace(key, std::move(unreadable));
    if (!inserted) {
      return it->second.get();
    }
    auto* ptr = it->second.get();
    snapshot_name_entries.emplace(name_key, ptr);
    return ptr;
  }
  CreateTableInfo info(*this, Identifier(row.name));
  info.internal = true;
  info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
  hyleon::metadata::PartitionSpecInfo spec;
  if (registry_catalog->store->GetPartitionSpec(row.id, spec)) {
    info.partition_keys.push_back(
        make_uniq<ColumnRefExpression>(Identifier(spec.partition_column)));
  }
  vector<string> coerced;
  LancePopulateColumnsFromDataset(context, dataset.Handle(), info.columns, &info.constraints,
                                  &coerced);
  auto entry = make_uniq<LanceTableEntry>(catalog, *this, info, options.OpenPath());
  entry->SetDisplayUri(path);
  entry->SetPartitionMetadata(registry_catalog->store, row.id);
  entry->SetRegistryMetadata(registry_catalog->store, row.id);
  entry->SetCoercedColumnNames(std::move(coerced));
  LanceApplyTableCommentMetadata(dataset.Handle(), *entry);
  lock_guard<mutex> const guard(snapshot_entries_lock);
  // Two concurrent duckdb_tables() scans (for example from the two calls in the
  // pg_class view) can both miss the registry snapshot cache for the same table.
  // Keep the existing entry on insertion failure and return its pointer; never
  // return the local unique_ptr that emplace has just destroyed.
  auto [it, inserted] = snapshot_entries.emplace(key, std::move(entry));
  if (!inserted) {
    return it->second.get();
  }
  auto* ptr = it->second.get();
  snapshot_name_entries.emplace(name_key, ptr);
  return ptr;
}

void LanceSchemaEntry::Scan(ClientContext& context, CatalogType type,
                            const std::function<void(CatalogEntry&)>& callback) {
  if (!IsRegistryBacked() || type != CatalogType::TABLE_ENTRY || !registry_catalog ||
      (registry_catalog->store == nullptr) ||
      registry_catalog->store->Backend() != hyleon::metadata::MetadataBackend::Postgres) {
    DuckSchemaEntry::Scan(context, type, callback);
    return;
  }
  auto transaction = CatalogTransaction(catalog, context);
  Scan(transaction, type, callback);
}

void LanceSchemaEntry::Scan(CatalogTransaction transaction, CatalogType type,
                            const std::function<void(CatalogEntry&)>& callback) {
  if (!IsRegistryBacked() || type != CatalogType::TABLE_ENTRY || transaction.context == nullptr ||
      !registry_catalog || (registry_catalog->store == nullptr) ||
      registry_catalog->store->Backend() != hyleon::metadata::MetadataBackend::Postgres) {
    DuckSchemaEntry::Scan(transaction, type, callback);
    return;
  }
  auto& context = transaction.GetContext();
  const auto txid = transaction.transaction == nullptr
                        ? 0
                        : transaction.transaction->Cast<DuckTransaction>().GetTransactionId();
  const auto snapshot_tsn =
      LanceEnsureTransactionSnapshot(context, catalog, *registry_catalog->store);
  vector<hyleon::metadata::TableInfo> rows;
  registry_catalog->store->ListCatalogTables(RegistrySchemaId(), snapshot_tsn, rows);
  for (auto& row : rows) {
    auto entry = LookupEntry(transaction, EntryLookupInfo(CatalogType::TABLE_ENTRY,
                                                          QualifiedName(Identifier(row.name))));
    if (entry) {
      callback(*entry);
    }
  }
  if (txid != 0) {
    for (auto* entry :
         ListPendingEntries<PendingCatalogCreate>(txid, PendingCatalogLookup{RegistrySchemaId()})) {
      callback(*entry);
    }
  }
}

void ApplyPendingTableEntryRemoval(SchemaCatalogEntry* schema, Catalog* catalog,
                                   const string& name) {
  auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(schema);
  if (lance_schema == nullptr) {
    return;
  }
  auto& set = lance_schema->GetCatalogSet(CatalogType::TABLE_ENTRY);
  CatalogTransaction const drop_tx(catalog->GetDatabase(), SYSTEM_TRANSACTION_TIMESTAMP,
                                   VisibilityBound::IncludingUncommitted());
  auto existing = set.GetEntry(drop_tx, Identifier(name));
  if (existing) {
    DropMaterializedEntry(set, drop_tx, Identifier(name), false, true, existing);
  }
  lance_schema->InvalidateTableEntryDefaults();
}

void ApplyPendingCatalogDrops(ClientContext& context, transaction_t txid) {
  for (const auto& drop : TakePendingEntries<PendingCatalogDrop>(txid)) {
    ApplyPendingTableEntryRemoval(drop.schema, drop.catalog, drop.name);
  }
  (void)context;
}

void ApplyPendingCatalogAlters(ClientContext& context, transaction_t txid) {
  for (const auto& alter : TakePendingEntries<PendingCatalogAlter>(txid)) {
    ApplyPendingTableEntryRemoval(alter.schema, alter.catalog, alter.name);
  }
  (void)context;
}

void ApplyPendingCatalogRenames(ClientContext& context, transaction_t txid) {
  for (const auto& rename : TakePendingEntries<PendingCatalogRename>(txid)) {
    ApplyPendingTableEntryRemoval(rename.schema, rename.catalog, rename.old_name);
  }
  (void)context;
}

bool LanceSchemaEntry::PrepareCreateTableDataset(ClientContext& context,
                                                 CreateTableInfo& create_info,
                                                 LanceCreateTableSetup& setup) {
  if (rest_ns) {
    return PrepareRestCreateTable(context, create_info, setup);
  }
  if (IsRegistryBacked()) {
    return PrepareRegistryCreateTable(context, create_info, setup);
  }
  return PrepareDirectoryCreateTable(context, create_info, setup);
}

bool LanceSchemaEntry::PrepareRestCreateTable(ClientContext& context, CreateTableInfo& create_info,
                                              LanceCreateTableSetup& setup) {
  const auto target = ResolveRestNamespaceTarget(context, *rest_ns);
  const auto& leaf_id = create_info.GetTableName().GetIdentifierName();
  auto table_id = ResolveRestTableId(context, *rest_ns, target, leaf_id);
  auto table_id_for_ops = table_id.table_id;
  if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT && table_id.exists) {
    InvalidateTableDefaults();
    return false;
  }
  if (create_info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT && table_id.exists) {
    ThrowLanceRelationExists(leaf_id);
  }
  if (create_info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT && table_id.exists) {
    string drop_error;
    if (!TryLanceNamespaceDropTable(context, target, table_id_for_ops, drop_error)) {
      ThrowLanceNamespaceDropTable(drop_error);
    }
  }

  auto created = CreateRestNamespaceTable(
      *rest_ns, leaf_id, table_id_for_ops,
      [&](const string& create_id, LanceNamespaceTableDescription& out) {
        return TryLanceNamespaceCreateEmptyTable(context, target, create_id, out);
      });
  setup.dataset_path = LanceNormalizeS3Scheme(created.description.location);
  setup.option_keys = std::move(created.description.option_keys);
  setup.option_values = std::move(created.description.option_values);
  return true;
}

bool LanceSchemaEntry::PrepareRegistryCreateTable(ClientContext& context,
                                                  CreateTableInfo& create_info,
                                                  LanceCreateTableSetup& setup) {
  setup.registry_table_name = create_info.GetTableName().GetIdentifierName();
  if (!IsSafeLanceDatasetName(setup.registry_table_name)) {
    ThrowUnsafeLanceNameForStatement("dataset", "CREATE TABLE", setup.registry_table_name);
  }
  const auto location_option = FindCreateTableOption(create_info, "location");
  if (location_option) {
    setup.registry_location = CreateTableOptionValue(*location_option, "location");
  } else {
    setup.registry_location =
        LanceAllocateTableLocation(*RegistryCatalog(), RegistrySchema(), setup.registry_table_name);
  }
  hyleon::metadata::TableInfo existing_row;
  if (LanceRegistryLookupTable(*RegistryCatalog(), RegistrySchemaId(), setup.registry_table_name,
                               existing_row)) {
    if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      InvalidateTableDefaults();
      return false;
    }
    if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                                 Identifier(setup.registry_table_name));
    }
    setup.registry_location = existing_row.location;
    setup.registry_replaces_row = true;
  } else {
    hyleon::metadata::TableInfo tombstone;
    if (LanceRegistryLookupDroppedTable(*RegistryCatalog(), RegistrySchemaId(),
                                        setup.registry_table_name, tombstone)) {
      if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
        InvalidateTableDefaults();
        return false;
      }
      if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
        ThrowLanceTombstoneExists("table", "records the dataset at \"" + tombstone.location + "\"",
                                  setup.registry_table_name);
      }
      setup.registry_location = tombstone.location;
      setup.registry_replaces_row = true;
    }
  }
  setup.dataset_path =
      LanceResolveRegistryLocation(RegistryCatalog()->location, setup.registry_location);
  for (auto& other : LanceRegistryListTables(*RegistryCatalog(), RegistrySchemaId())) {
    if (other.name == setup.registry_table_name) {
      continue;
    }
    if (LanceResolveRegistryLocation(RegistryCatalog()->location, other.location) ==
        setup.dataset_path) {
      throw CatalogException("Table \"%s\" already holds the dataset at %s", other.name,
                             setup.dataset_path);
    }
  }
  const LanceResolvedStorageOptions resolved(context, setup.dataset_path);
  setup.dataset_path = resolved.OpenPath();
  setup.option_keys = resolved.Keys();
  setup.option_values = resolved.Values();
  if (setup.registry_replaces_row) {
    InvalidateMaterializedTableEntry(context, *this, Identifier(setup.registry_table_name));
    if (LanceReplacementReusesDataset(context, setup.dataset_path)) {
      setup.replaced_dataset = true;
    } else {
      RemoveLanceDatasetAt(context, setup.dataset_path);
      LanceInvalidateColumnStatsForPath(setup.dataset_path);
    }
  }
  return true;
}

bool LanceSchemaEntry::PrepareDirectoryCreateTable(ClientContext& context,
                                                   CreateTableInfo& create_info,
                                                   LanceCreateTableSetup& setup) {
  if (!IsSafeLanceDatasetName(create_info.GetTableName().GetIdentifierName())) {
    ThrowUnsafeLanceNameForStatement("dataset", "CREATE TABLE",
                                     create_info.GetTableName().GetIdentifierName());
  }
  if (!directory_ns || directory_ns->root.empty()) {
    ThrowDirectoryNamespaceRootMissing();
  }

  setup.dataset_path = physical_ai::JoinStoragePath(
      directory_ns->root,
      LanceDatasetDirectoryName(create_info.GetTableName().GetIdentifierName()));
  const auto& table_name = create_info.GetTableName().GetIdentifierName();

  const bool name_taken = DirectoryNamespaceTableExists(*directory_ns, table_name);
  string presence_error;
  auto presence = LanceDatasetPresence::MISSING;
  if (name_taken) {
    presence =
        DirectoryNamespaceDatasetPresence(context, *directory_ns, table_name, presence_error);
  }
  const bool replace_requested = create_info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT;
  if (presence == LanceDatasetPresence::UNREADABLE && !replace_requested) {
    throw IOException(UnreadableLanceDatasetError(table_name, presence_error));
  }
  const bool exists = presence == LanceDatasetPresence::READABLE;
  if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT && exists) {
    InvalidateTableDefaults();
    return false;
  }
  if (create_info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT && exists) {
    ThrowLanceRelationExists(table_name);
  }
  if (name_taken && !exists) {
    InvalidateMaterializedTableEntry(context, *this, Identifier(table_name));
    if (presence == LanceDatasetPresence::MISSING) {
      RemoveLanceDatasetAt(context, setup.dataset_path);
      LanceInvalidateColumnStatsForPath(setup.dataset_path);
    } else {
      RemoveDirectoryNamespaceTable(context, *directory_ns, {table_name, setup.dataset_path});
    }
  } else if (exists && replace_requested) {
    setup.replaced_dataset = true;
  }

  setup.option_keys = directory_ns->option_keys;
  setup.option_values = directory_ns->option_values;
  return true;
}

void DropMaterializedTableEntry(ClientContext& context, const RegistrationPath& path) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(path.catalog));
  EntryLookupInfo const lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(Identifier(path.schema)));
  auto schema_entry = catalog.GetSchema(context, lookup, OnEntryNotFound::RETURN_NULL);
  if (!schema_entry) {
    return;
  }
  InvalidateMaterializedTableEntry(context, *schema_entry, Identifier(path.table));
  auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(schema_entry.get());
  if (lance_schema != nullptr) {
    lance_schema->InvalidateTableEntryDefaults();
  }
}

void InvalidateTableDefaultsAfterWrite(ClientContext& context, const RegistrationPath& path) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(path.catalog));
  EntryLookupInfo const lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(Identifier(path.schema)));
  auto schema_entry = catalog.GetSchema(context, lookup, OnEntryNotFound::RETURN_NULL);
  if (!schema_entry) {
    return;
  }
  auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(schema_entry.get());
  if (lance_schema == nullptr) {
    return;
  }
  lance_schema->InvalidateTableEntryDefaults();
}

class LanceCatalog final : public DuckCatalog {
public:
  using DuckCatalog::PlanDelete;
  using DuckCatalog::PlanMergeInto;

  LanceCatalog(AttachedDatabase& db, shared_ptr<LanceDirectoryNamespaceConfig> directory_ns,
               shared_ptr<LanceRestNamespaceConfig> rest_ns, bool read_only,
               shared_ptr<LanceRegistryCatalog> registry, string read_only_reason)
      : DuckCatalog(db),
        directory_ns(std::move(directory_ns)),
        rest_ns(std::move(rest_ns)),
        read_only(read_only),
        read_only_reason(std::move(read_only_reason)),
        registry(std::move(registry)) {}

  [[nodiscard]] bool IsRemoteNamespace() const {
    return rest_ns != nullptr;
  }

  [[nodiscard]] string ReadOnlyRefusal(const string& operation) const {
    return StringUtil::Format("Cannot execute %s: %s", operation, read_only_reason);
  }

  [[nodiscard]] bool IsReadOnly() const {
    return read_only;
  }

  void CheckWritable(const string& operation) const {
    if (read_only) {
      throw PermissionException(ReadOnlyRefusal(operation));
    }
  }

  [[nodiscard]] bool OwnsDatasetPath(const string& path) const {
    if (!directory_ns || directory_ns->root.empty()) {
      return false;
    }
    const auto& root = directory_ns->root;
    string relative;
    if (!LanceLocationStripsRoot(root, path, relative)) {
      return false;
    }
    return LanceLocationIsDatasetAtDepth(relative, 2);
  }

  using DuckCatalog::PlanUpdate;

  ErrorData SupportsCreateTable(BoundCreateTableInfo& info) override {
    if (read_only) {
      return {ExceptionType::PERMISSION, ReadOnlyRefusal("CREATE TABLE")};
    }
    auto& base = info.Base().Cast<CreateTableInfo>();
    if (base.partition_keys.size() > 1) {
      return {ExceptionType::NOT_IMPLEMENTED,
              "only one partition column is supported for RANGE partitioned "
              "tables"};
    }
    if (!base.partition_keys.empty()) {
      if (base.partition_keys[0]->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
        return {ExceptionType::INVALID_INPUT, "partition key must be a column reference"};
      }
      const auto& column = base.partition_keys[0]->Cast<ColumnRefExpression>();
      if (column.ColumnNames().empty() ||
          !base.columns.ColumnExists(Identifier(column.ColumnNames().back()))) {
        return {ExceptionType::BINDER, "partition key column does not exist"};
      }
      const auto& definition = base.columns.GetColumn(Identifier(column.ColumnNames().back()));
      if (!definition.Type().IsIntegral()) {
        return {ExceptionType::NOT_IMPLEMENTED,
                "only integral columns are supported as RANGE partition keys"};
      }
    }
    if (!base.sort_keys.empty()) {
      return {ExceptionType::CATALOG,
              StringUtil::Format("SORTED BY is not supported for tables in a %s "
                                 "catalog",
                                 GetCatalogType())};
    }
    for (auto& entry : base.options) {
      if (hyleon::pgwire::EqualFold(entry.first, "location")) {
        if (registry) {
          continue;
        }
        return {ExceptionType::CATALOG,
                "location is only supported for a catalog registered by CREATE "
                "DATABASE, "
                "where a table is the row that records it"};
      }
      if (!hyleon::pgwire::EqualFold(entry.first, "data_storage_version")) {
        return {ExceptionType::CATALOG,
                "Only data_storage_version and location are supported in WITH "
                "clause for Lance tables"};
      }
    }
    return {};
  }

  PhysicalOperator& PlanUpdate(ClientContext& context, PhysicalPlanGenerator& planner,
                               LogicalUpdate& op) override {
    if (TryAsLanceTableEntry(op.table) != nullptr) {
      CheckWritable("UPDATE");
      return PlanLanceUpdateOverwrite(context, planner, op);
    }
    return Catalog::PlanUpdate(context, planner, op);
  }

  PhysicalOperator& PlanInsert(ClientContext& context, PhysicalPlanGenerator& planner,
                               LogicalInsert& op, optional_ptr<PhysicalOperator> plan) override {
    if (TryAsLanceTableEntry(op.table) != nullptr) {
      CheckWritable("INSERT");
      return PlanLanceInsertAppend(context, planner, op, plan);
    }
    return DuckCatalog::PlanInsert(context, planner, op, plan);
  }

  PhysicalOperator& PlanDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                               LogicalDelete& op, PhysicalOperator& plan) override;

  PhysicalOperator& PlanMergeInto(ClientContext& context, PhysicalPlanGenerator& planner,
                                  LogicalMergeInto& op, PhysicalOperator& plan) override {
    if (TryAsLanceTableEntry(op.table) != nullptr) {
      CheckWritable("MERGE");
      return PlanLanceMergeInto(context, planner, op, plan);
    }
    return DuckCatalog::PlanMergeInto(context, planner, op, plan);
  }

  PhysicalOperator& PlanCreateTableAs(ClientContext& context, PhysicalPlanGenerator& planner,
                                      LogicalCreateTable& op, PhysicalOperator& plan) override {
    CheckWritable("CREATE TABLE AS");
    const auto catalog_name = GetName().GetIdentifierName();
    const auto schema_name = op.schema.name.GetIdentifierName();
    auto* lance_target_schema = dynamic_cast<LanceSchemaEntry*>(&op.schema);
    const int64_t schema_id =
        lance_target_schema != nullptr && lance_target_schema->IsRegistryBacked()
            ? lance_target_schema->RegistrySchemaId()
            : ResolveLanceMetadataSchemaId(context, catalog_name, schema_name);
    RequireLanceSchemaCreate(context, schema_id, catalog_name, schema_name, "CREATE TABLE AS");
    if (!registry) {
      CheckLanceStatementIsAutoCommit(context);
    }
    auto& create_info = op.info->Base();
    auto data_storage_version = GetCreateTableDataStorageVersionOption(create_info);
    if (create_info.temporary) {
      throw NotImplementedException("Lance ATTACH TYPE LANCE does not support TEMPORARY tables");
    }
    if (rest_ns) {
      return PlanRemoteCreateTableAs(context, planner, op, plan, create_info, data_storage_version);
    }
    const auto& table_name = create_info.GetTableName().GetIdentifierName();
    if (registry && !context.transaction.IsAutoCommit()) {
      auto* target_schema = dynamic_cast<LanceSchemaEntry*>(&op.schema);
      if (target_schema != nullptr && target_schema->IsRegistryBacked() &&
          target_schema->RegistryCatalog() != nullptr) {
        hyleon::metadata::TableInfo existing_row;
        hyleon::metadata::TableInfo tombstone;
        if (LanceRegistryLookupTable(*target_schema->RegistryCatalog(),
                                     target_schema->RegistrySchemaId(), table_name, existing_row) ||
            LanceRegistryLookupDroppedTable(*target_schema->RegistryCatalog(),
                                            target_schema->RegistrySchemaId(), table_name,
                                            tombstone)) {
          CheckLanceStatementIsAutoCommit(context);
        }
      }
    }
    LanceCreateTableAsTarget target;
    if (PrepareCreateTableAsTarget(context, op, create_info, target) ==
        LanceCreateTableAsOutcome::RETURN_EMPTY) {
      return planner.Make<PhysicalEmptyResult>(op.types, op.estimated_cardinality);
    }

    auto copy_info = BuildLanceCreateTableAsCopyInfo(target, create_info, data_storage_version);

    auto& system_catalog = Catalog::GetSystemCatalog(context);
    auto entry = system_catalog.GetEntry(context, CatalogType::COPY_FUNCTION_ENTRY, DEFAULT_SCHEMA,
                                         "lance", OnEntryNotFound::THROW_EXCEPTION);
    auto& copy_function = entry->Cast<CopyFunctionCatalogEntry>().function;

    if (copy_function.copy_to_bind == nullptr) {
      throw NotImplementedException("COPY TO is not supported for FORMAT \"lance\"");
    }

    auto names = create_info.columns.GetColumnNames();
    vector<Identifier> copy_names;
    copy_names.reserve(names.size());
    for (auto& name : names) {
      copy_names.emplace_back(name);
    }
    auto types = create_info.columns.GetColumnTypes();
    CopyFunctionBindInput bind_input(copy_info);
    auto bind_data = copy_function.copy_to_bind(context, bind_input, copy_names, types);
    if (target.prune_replaced_versions) {
      LanceWritePruneReplacedVersions(*bind_data);
    }
    if (!target.registry_backed) {
      LanceWriteUnregisterReplacedTable(
          *bind_data,
          {GetName().GetIdentifierName(), op.schema.name.GetIdentifierName(), table_name});
    }
    LanceWriteCreatedTable(
        *bind_data, {GetName().GetIdentifierName(), op.schema.name.GetIdentifierName(), table_name},
        target.registry_location, target.registry_row_exists);

    bool const preserve_insertion_order =
        PhysicalPlanGenerator::PreserveInsertionOrder(context, plan);
    bool const supports_batch_index = PhysicalPlanGenerator::UseBatchIndex(context, plan);
    auto execution_mode = CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
    if (copy_function.execution_mode != nullptr) {
      execution_mode = copy_function.execution_mode(preserve_insertion_order, supports_batch_index);
    }

    if (execution_mode == CopyFunctionExecutionMode::BATCH_COPY_TO_FILE) {
      auto& copy = planner.Make<PhysicalBatchCopyToFile>(
          op.types, copy_function, std::move(bind_data), op.estimated_cardinality);
      auto& cast_copy = copy.Cast<PhysicalBatchCopyToFile>();
      cast_copy.file_path = target.dataset_path;
      cast_copy.use_tmp_file = false;
      cast_copy.return_type = CopyFunctionReturnType::CHANGED_ROWS;
      cast_copy.write_empty_file = true;
      cast_copy.children.push_back(plan);
      return copy;
    }

    auto& copy = planner.Make<PhysicalCopyToFile>(op.types, copy_function, std::move(bind_data),
                                                  op.estimated_cardinality);
    auto& cast_copy = copy.Cast<PhysicalCopyToFile>();
    cast_copy.file_path = target.dataset_path;
    cast_copy.use_tmp_file = false;
    cast_copy.filename_pattern = FilenamePattern();
    cast_copy.file_extension = "";
    cast_copy.overwrite_mode = CopyOverwriteMode::COPY_ERROR_ON_CONFLICT;
    cast_copy.return_type = CopyFunctionReturnType::CHANGED_ROWS;
    cast_copy.per_thread_output = false;
    cast_copy.file_size_bytes = optional_idx();

    cast_copy.write_empty_file = true;
    cast_copy.partition_output = false;
    cast_copy.write_partition_columns = false;
    cast_copy.hive_file_pattern = false;
    cast_copy.partition_columns.clear();
    cast_copy.names.clear();
    for (auto& name : names) {
      cast_copy.names.emplace_back(name);
    }
    cast_copy.expected_types = types;
    cast_copy.parallel = execution_mode == CopyFunctionExecutionMode::PARALLEL_COPY_TO_FILE;
    cast_copy.children.push_back(plan);
    return copy;
  }

  PhysicalOperator& PlanDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                               LogicalDelete& op) override {
    if (TryAsLanceTableEntry(op.table) != nullptr) {
      CheckWritable("DELETE");
      return PlanLanceDelete(context, planner, op);
    }
    return Catalog::PlanDelete(context, planner, op);
  }

  optional_ptr<CatalogEntry> CreateSchema(CatalogTransaction transaction,
                                          CreateSchemaInfo& info) override {
    if (info.IsNested() || info.internal || !directory_ns) {
      return DuckCatalog::CreateSchema(transaction, info);
    }
    const string& schema_name = info.SchemaName().GetIdentifierName();
    if (!IsSafeLanceDatasetName(schema_name)) {
      ThrowUnsafeLanceName("schema", schema_name);
    }
    CheckWritable("CREATE SCHEMA");
    const auto catalog_name = GetName().GetIdentifierName();
    const int64_t catalog_id =
        registry ? registry->catalog_id
                 : ResolveLanceMetadataCatalogId(transaction.GetContext(), catalog_name);
    RequireLanceCatalogCreate(transaction.GetContext(), catalog_id, catalog_name, "CREATE SCHEMA");
    if (info.SchemaName().GetIdentifierName() == LANCE_DEFAULT_SCHEMA) {
      if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
        return nullptr;
      }
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
    }
    if (registry) {
      const auto existing = GetSchemaCatalogSet().GetEntry(transaction, info.SchemaName());
      if (existing) {
        if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
          return nullptr;
        }
        if (info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT) {
          throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
        }
        return existing;
      }
      const auto& schema_name = info.SchemaName().GetIdentifierName();
      hyleon::metadata::SchemaInfo existing_row;
      if (LanceRegistryFindSchema(*registry, schema_name, existing_row)) {
        if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
          return nullptr;
        }
        throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
      }
      hyleon::metadata::SchemaInfo tombstone;
      if (LanceRegistryGetDeletedSchema(*registry, registry->catalog_id, schema_name, tombstone)) {
        ThrowLanceTombstoneExists("schema", "records the schema and its tables", schema_name);
      }
      hyleon::metadata::SchemaInfo row;
      row.id = LanceRecordDdlCreateSchema(transaction.GetContext(), *this, *registry->store,
                                          registry->catalog_id, schema_name, schema_name);
      row.catalog_id = registry->catalog_id;
      row.name = schema_name;
      row.location = schema_name;
      row.deleted = false;
      CreateSchemaDirectory(row.location);
      auto ns = MakeSchemaDirectoryNamespace(directory_ns, row.location);
      auto entry = make_uniq<LanceSchemaEntry>(*this, info, std::move(ns), nullptr);
      auto* entry_ptr = entry.get();
      LogicalDependencyList const dependencies;
      if (!GetSchemaCatalogSet().CreateEntry(transaction, info.SchemaName(), std::move(entry),
                                             dependencies)) {
        if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
          return nullptr;
        }
        throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
      }
      AttachRegistryGenerator(transaction.GetContext(), *entry_ptr, row);
      RecordPendingEntry<PendingSchemaCreate>(TransactionId(transaction.GetContext(), *this),
                                              {schema_name, entry_ptr});
      return entry_ptr;
    }
    CheckLanceStatementIsAutoCommit(transaction.GetContext());
    CreateSchemaDirectory(info.SchemaName().GetIdentifierName());
    auto created = CreateDirectorySchema(info.SchemaName(), false);
    if (created) {
      return created;
    }
    switch (info.on_conflict) {
      case OnCreateConflict::ERROR_ON_CONFLICT:
        throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY, info.SchemaName());
      case OnCreateConflict::IGNORE_ON_CONFLICT:
        return nullptr;
      default:
        return GetSchemaCatalogSet().GetEntry(transaction, info.SchemaName());
    }
  }

  optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction,
                                                const EntryLookupInfo& schema_lookup,
                                                OnEntryNotFound if_not_found) override {
    if (registry && (registry->store != nullptr) && transaction.transaction != nullptr &&
        transaction.context != nullptr &&
        registry->store->Backend() == hyleon::metadata::MetadataBackend::Postgres) {
      auto& context = transaction.GetContext();
      const auto txid = transaction.transaction->Cast<DuckTransaction>().GetTransactionId();
      const string& name = schema_lookup.GetEntryName();
      if (AnyPendingEntry<PendingSchemaDrop>(txid, LookupSchemaName(name))) {
        if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
          throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(name),
                                               string());
        }
        return nullptr;
      }
      if (auto* created = FindPendingEntry<PendingSchemaCreate>(txid, LookupSchemaName(name))) {
        return created;
      }
      const auto snapshot_tsn = LanceEnsureTransactionSnapshot(context, *this, *registry->store);
      {
        lock_guard<mutex> const guard(snapshot_schema_lock);
        auto cached = snapshot_schemas.find(name);
        if (cached != snapshot_schemas.end() && cached->second.first == snapshot_tsn) {
          return LookupRegistrySchemaAtSnapshot(context, cached->second.second);
        }
      }
      hyleon::metadata::SchemaInfo row;
      if (!registry->store->LookupCatalogSchema(registry->catalog_id, name, snapshot_tsn, row)) {
        if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
          throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(name),
                                               string());
        }
        return nullptr;
      }
      {
        lock_guard<mutex> const guard(snapshot_schema_lock);
        if (snapshot_schemas.size() > 1024) {
          snapshot_schemas.clear();
        }
        snapshot_schemas[name] = {snapshot_tsn, row};
      }
      return LookupRegistrySchemaAtSnapshot(context, row);
    }
    if (transaction.transaction != nullptr && transaction.context != nullptr &&
        !transaction.context->transaction.IsAutoCommit()) {
      const auto txid = transaction.transaction->Cast<DuckTransaction>().GetTransactionId();
      const string& lookup_name = schema_lookup.GetEntryName();
      if (AnyPendingEntry<PendingSchemaDrop>(txid, LookupSchemaName(lookup_name))) {
        if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
          throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(lookup_name),
                                               string());
        }
        return nullptr;
      }
    }
    auto found =
        DuckCatalog::LookupSchema(transaction, schema_lookup, OnEntryNotFound::RETURN_NULL);
    if (found) {
      return found;
    }
    const string& name = schema_lookup.GetEntryName();
    if (!registry && !read_only && !name.empty() && SchemaDirectoryExists(name)) {
      auto created = CreateDirectorySchema(Identifier(name), false);
      if (created) {
        return &created->Cast<SchemaCatalogEntry>();
      }
    }
    if (if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
      throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(name), string());
    }
    return nullptr;
  }

  void DropSchema(ClientContext& context, DropInfo& info) override {
    const auto& name = info.GetQualifiedName().Name();
    if (name.GetIdentifierName() == LANCE_DEFAULT_SCHEMA) {
      throw CatalogException("Cannot drop the default schema \"%s\"", name.GetIdentifierName());
    }
    if (info.cascade) {
      throw NotImplementedException(
          "DROP SCHEMA does not take CASCADE: it always tombstones the schema "
          "and every table in "
          "it, keeping the datasets. Use PURGE SCHEMA to delete the datasets a "
          "drop left behind");
    }
    CheckWritable("DROP SCHEMA");
    hyleon::auth::RequireSuperuser(context, "DROP SCHEMA");
    if (registry) {
      const auto& schema_name = name.GetIdentifierName();
      hyleon::metadata::SchemaInfo row;
      if (!LanceRegistryFindSchema(*registry, schema_name, row)) {
        if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
          throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, name, string());
        }
        return;
      }
      LanceRecordDdlDropSchema(context, *this, *registry->store, registry->catalog_id, row.id,
                               schema_name);
      RecordPendingEntry<PendingSchemaDrop>(TransactionId(context, *this), {this, schema_name});
      RemoveDirectorySchema(schema_name);
      return;
    }
    CheckLanceStatementIsAutoCommit(context);
    auto transaction = CatalogTransaction::GetSystemTransaction(GetDatabase());
    auto existing_entry = GetSchemaCatalogSet().GetEntry(transaction, name);
    if (!DropMaterializedEntry(GetSchemaCatalogSet(), transaction, name, info.cascade,
                               info.allow_drop_internal, existing_entry)) {
      if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
        throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, name, string());
      }
      return;
    }
    RemoveDirectorySchema(name.GetIdentifierName());
    if (!IsReadOnly()) {
      UnregisterSchema(context,
                       {GetName().GetIdentifierName(), name.GetIdentifierName(), string()});
    }
  }

  void DiscoverDirectorySchemas(ClientContext& context) {
    if (!directory_ns || registry) {
      return;
    }
    unordered_set<string> discovered;
    for (auto& entry : ListLanceLocation(context, directory_ns->root)) {
      if (!entry.is_directory) {
        continue;
      }
      if (IsLanceDatasetDirectoryName(entry.name)) {
        continue;
      }
      if (!IsSafeLanceDatasetName(entry.name)) {
        continue;
      }
      if (!discovered.insert(hyleon::pgwire::FoldAscii(entry.name)).second) {
        continue;
      }
      CreateDirectorySchema(Identifier(entry.name), false);
    }
  }

  [[nodiscard]] optional<Identifier> GetDefaultSchema() const override {
    return Identifier(LANCE_DEFAULT_SCHEMA);
  }

  void Initialize(bool load_builtin) override {
    if (initialized) {
      return;
    }
    DuckCatalog::Initialize(load_builtin);
    initialized = true;
  }

  void ReplaceDefaultSchemaWithLanceSchema(CatalogTransaction transaction) {
    auto& schemas = GetSchemaCatalogSet();
    (void)schemas.DropEntry(transaction, DEFAULT_SCHEMA, true, true);

    CreateSchemaInfo info;
    info.SetSchema(LANCE_DEFAULT_SCHEMA);
    info.internal = false;
    info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;

    LogicalDependencyList const dependencies;
    auto entry = make_uniq<LanceSchemaEntry>(*this, info, directory_ns, rest_ns);
    if (!schemas.CreateEntry(transaction, info.SchemaName(), std::move(entry), dependencies)) {
      throw InternalException("Failed to replace Lance schema entry");
    }
  }

private:
public:
  optional_ptr<SchemaCatalogEntry> LookupRegistrySchemaAtSnapshot(
      ClientContext& context, const hyleon::metadata::SchemaInfo& row);

  void ScanSchemas(ClientContext& context,
                   std::function<void(SchemaCatalogEntry&)> callback) override;

  optional_ptr<CatalogEntry> CreateRegistrySchema(ClientContext& context,
                                                  const hyleon::metadata::SchemaInfo& row) {
    if (!registry) {
      throw InternalException("Lance registry catalog is missing");
    }
    auto ns = MakeSchemaDirectoryNamespace(directory_ns, row.location);
    const Identifier name(row.name);
    auto transaction = CatalogTransaction::GetSystemTransaction(GetDatabase());
    auto existing = GetSchemaCatalogSet().GetEntry(transaction, name);
    if (existing) {
      auto* schema_entry = dynamic_cast<LanceSchemaEntry*>(existing.get());
      if (schema_entry != nullptr) {
        AttachRegistryGenerator(context, *schema_entry, row);
      }
      return existing;
    }
    CreateSchemaInfo info;
    info.SetSchema(name);
    info.internal = false;
    auto entry = make_uniq<LanceSchemaEntry>(*this, info, std::move(ns), nullptr);
    auto* entry_ptr = entry.get();
    LogicalDependencyList const dependencies;
    if (!GetSchemaCatalogSet().CreateEntry(transaction, name, std::move(entry), dependencies)) {
      return nullptr;
    }
    AttachRegistryGenerator(context, *entry_ptr, row);
    return entry_ptr;
  }

  void AttachRegistryGenerator(ClientContext& context, LanceSchemaEntry& schema_entry,
                               const hyleon::metadata::SchemaInfo& row) {
    (void)context;
    schema_entry.SetRegistry(registry, row);
    auto& table_set = schema_entry.GetCatalogSet(CatalogType::TABLE_ENTRY);
    auto generator =
        make_uniq<LanceRegistryDefaultGenerator>(*this, schema_entry, registry, row.id);
    auto* generator_ptr = generator.get();
    table_set.SetDefaultGenerator(std::move(generator));
    schema_entry.SetTableDefaultGenerator(generator_ptr);
  }

private:
  PhysicalOperator& PlanRemoteCreateTableAs(ClientContext& context, PhysicalPlanGenerator& planner,
                                            LogicalCreateTable& op, PhysicalOperator& plan,
                                            CreateTableInfo& create_info,
                                            const string& data_storage_version);
  LanceCreateTableAsOutcome PrepareCreateTableAsTarget(ClientContext& context,
                                                       LogicalCreateTable& op,
                                                       CreateTableInfo& create_info,
                                                       LanceCreateTableAsTarget& target);

  optional_ptr<CatalogEntry> CreateDirectorySchema(const Identifier& name, bool internal) {
    const string& schema_name = name.GetIdentifierName();
    if (!IsSafeLanceDatasetName(schema_name)) {
      ThrowUnsafeLanceName("schema", schema_name);
    }
    auto ns = MakeSchemaDirectoryNamespace(directory_ns, schema_name);
    if (read_only) {
      CaptureDirectoryNamespaceNames(nullptr, *ns);
    }

    CreateSchemaInfo info;
    info.SetSchema(name);
    info.internal = internal;
    auto entry = make_uniq<LanceSchemaEntry>(*this, info, ns, nullptr);
    auto* entry_ptr = entry.get();

    LogicalDependencyList const dependencies;
    auto transaction = CatalogTransaction::GetSystemTransaction(GetDatabase());
    if (!GetSchemaCatalogSet().CreateEntry(transaction, name, std::move(entry), dependencies)) {
      return nullptr;
    }
    auto& duck_schema = entry_ptr->Cast<DuckSchemaEntry>();
    auto& table_set = duck_schema.GetCatalogSet(CatalogType::TABLE_ENTRY);
    auto generator = make_uniq<LanceDirectoryDefaultGenerator>(*this, *entry_ptr, std::move(ns));
    auto* generator_ptr = generator.get();
    table_set.SetDefaultGenerator(std::move(generator));
    entry_ptr->SetTableDefaultGenerator(generator_ptr);
    return entry_ptr;
  }

  [[nodiscard]] bool SupportsSchemaDirectories() const {
    return directory_ns && !hyleon::pgwire::UriHasScheme(directory_ns->root);
  }

  void CreateSchemaDirectory(const string& schema_name) {
    if (!SupportsSchemaDirectories()) {
      return;
    }
    std::error_code error;
    std::filesystem::create_directories(
        physical_ai::JoinStoragePath(directory_ns->root, schema_name), error);
  }

  bool SchemaDirectoryExists(const string& schema_name) {
    if (!SupportsSchemaDirectories()) {
      return false;
    }
    std::error_code error;
    return std::filesystem::is_directory(
        physical_ai::JoinStoragePath(directory_ns->root, schema_name), error);
  }

  void RemoveDirectorySchema(const string& schema_name) {
    if (!SupportsSchemaDirectories()) {
      return;
    }
    const string directory = physical_ai::JoinStoragePath(directory_ns->root, schema_name);
    std::error_code error;
    if (std::filesystem::is_directory(directory, error) &&
        std::filesystem::is_empty(directory, error)) {
      std::filesystem::remove(directory, error);
    }
  }

  bool initialized = false;
  shared_ptr<LanceDirectoryNamespaceConfig> directory_ns;
  shared_ptr<LanceRestNamespaceConfig> rest_ns;
  bool read_only = false;
  string read_only_reason;
  shared_ptr<LanceRegistryCatalog> registry;
  mutex versioned_schema_lock;
  unordered_map<int64_t, unique_ptr<LanceSchemaEntry>> versioned_schemas;
  mutex snapshot_schema_lock;
  unordered_map<string, pair<int64_t, hyleon::metadata::SchemaInfo>> snapshot_schemas;
};

optional_ptr<SchemaCatalogEntry> LanceCatalog::LookupRegistrySchemaAtSnapshot(
    ClientContext& context, const hyleon::metadata::SchemaInfo& row) {
  {
    lock_guard<mutex> const guard(versioned_schema_lock);
    auto found = versioned_schemas.find(row.id);
    if (found != versioned_schemas.end()) {
      return found->second.get();
    }
  }
  auto ns = MakeSchemaDirectoryNamespace(directory_ns, row.location);
  CreateSchemaInfo info;
  info.SetSchema(Identifier(row.name));
  info.internal = false;
  auto entry = make_uniq<LanceSchemaEntry>(*this, info, std::move(ns), nullptr);
  auto* ptr = entry.get();
  ptr->SetRegistry(registry, row);
  AttachRegistryGenerator(context, *ptr, row);
  lock_guard<mutex> const guard(versioned_schema_lock);
  auto inserted = versioned_schemas.emplace(row.id, std::move(entry));
  return inserted.first->second.get();
}

void LanceCatalog::ScanSchemas(ClientContext& context,
                               std::function<void(SchemaCatalogEntry&)> callback) {
  if (!registry || (registry->store == nullptr) ||
      registry->store->Backend() != hyleon::metadata::MetadataBackend::Postgres) {
    DuckCatalog::ScanSchemas(context, callback);
    return;
  }
  const auto txid = TransactionId(context, *this);
  const auto snapshot_tsn = LanceEnsureTransactionSnapshot(context, *this, *registry->store);
  vector<hyleon::metadata::SchemaInfo> rows;
  registry->store->ListCatalogSchemas(registry->catalog_id, snapshot_tsn, rows);
  for (auto& row : rows) {
    if (AnyPendingEntry<PendingSchemaDrop>(txid, LookupSchemaName(row.name))) {
      continue;
    }
    auto entry = LookupRegistrySchemaAtSnapshot(context, row);
    if (entry) {
      callback(*entry);
    }
  }
  for (auto* entry : ListPendingEntries<PendingSchemaCreate>(txid, PendingSchemaLookup{})) {
    callback(*entry);
  }
}

namespace {

void ApplyPendingSchemaDrops(ClientContext& context, transaction_t txid) {
  auto drops = TakePendingEntries<PendingSchemaDrop>(txid);
  for (const auto& drop : drops) {
    auto* lance_catalog = dynamic_cast<LanceCatalog*>(drop.catalog);
    if (lance_catalog == nullptr) {
      continue;
    }
    auto& set = lance_catalog->GetSchemaCatalogSet();
    CatalogTransaction const drop_tx(lance_catalog->GetDatabase(), SYSTEM_TRANSACTION_TIMESTAMP,
                                     VisibilityBound::IncludingUncommitted());
    auto existing = set.GetEntry(drop_tx, Identifier(drop.name));
    if (existing) {
      DropMaterializedEntry(set, drop_tx, Identifier(drop.name), true, true, existing);
    }
  }
  (void)context;
}

class PhysicalLanceCreateTableAs final : public PhysicalOperator {
public:
  PhysicalLanceCreateTableAs(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                             LanceRestNamespaceConfig namespace_config, string table_name,
                             string writer_mode, string data_storage_version,
                             vector<string> column_names_p, vector<LogicalType> column_types_p,
                             idx_t estimated_cardinality)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        namespace_config(std::move(namespace_config)),
        table_name(std::move(table_name)),
        writer_mode(std::move(writer_mode)),
        data_storage_version(std::move(data_storage_version)),
        column_names(std::move(column_names_p)),
        column_types(std::move(column_types_p)) {}

  [[nodiscard]] bool IsSink() const override {
    return true;
  }
  [[nodiscard]] bool IsSource() const override {
    return true;
  }
  [[nodiscard]] bool ParallelSink() const override {
    return false;
  }
  [[nodiscard]] bool SinkOrderDependent() const override {
    return false;
  }

  struct GlobalState final : public GlobalSinkState {
    mutex lock;

    LanceRestNamespaceConfig namespace_config;
    string table_name;
    string writer_mode;
    string data_storage_version;

    string table_id;
    string open_path;
    vector<string> option_keys;
    vector<string> option_values;

    LanceWriterSink sink;

    explicit GlobalState(LanceRestNamespaceConfig namespace_config_p, string table_name_p,
                         string writer_mode_p, string data_storage_version_p,
                         vector<string> col_names_p, vector<LogicalType> col_types_p)
        : namespace_config(std::move(namespace_config_p)),
          table_name(std::move(table_name_p)),
          writer_mode(std::move(writer_mode_p)),
          data_storage_version(std::move(data_storage_version_p)),
          sink(std::move(col_names_p), std::move(col_types_p)) {}

    ~GlobalState() override = default;

    GlobalState(const GlobalState&) = delete;
    GlobalState& operator=(const GlobalState&) = delete;
    GlobalState(GlobalState&&) = delete;
    GlobalState& operator=(GlobalState&&) = delete;
  };

  unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext& context) const override {
    auto state = make_uniq<GlobalState>(namespace_config, table_name, writer_mode,
                                        data_storage_version, column_names, column_types);

    state->sink.BuildSchema(context);

    auto& ns = state->namespace_config;
    const auto target = ResolveRestNamespaceTarget(context, ns);
    auto table_id = ResolveRestTableId(context, ns, target, state->table_name);
    state->table_id = table_id.table_id;

    if (state->writer_mode == "overwrite") {
      string drop_error;
      if (!TryLanceNamespaceDropTable(context, target, state->table_id, drop_error)) {
        ThrowLanceNamespaceDropTable(drop_error);
      }
    }

    auto created = CreateRestNamespaceTable(
        ns, state->table_name, state->table_id,
        [&](const string& create_id, LanceNamespaceTableDescription& out) {
          return TryLanceNamespaceCreateEmptyTable(context, target, create_id, out);
        });
    state->table_id = std::move(created.table_id);
    state->open_path = LanceNormalizeS3Scheme(created.description.location);
    state->option_keys = std::move(created.description.option_keys);
    state->option_values = std::move(created.description.option_values);

    const char* const data_storage_version_ptr =
        state->data_storage_version.empty() ? nullptr : state->data_storage_version.c_str();
    state->sink.Open(context, state->open_path, state->writer_mode.c_str(), state->option_keys,
                     state->option_values, {data_storage_version_ptr, true, false}, {});

    return state;
  }

  struct LocalState final : public LocalSinkState {};
  unique_ptr<LocalSinkState> GetLocalSinkState(
      [[maybe_unused]] ExecutionContext& context) const override {
    return make_uniq<LocalState>();
  }

  SinkResultType Sink(ExecutionContext& context, DataChunk& chunk,
                      OperatorSinkInput& input) const override {
    if (chunk.size() == 0) {
      return SinkResultType::NEED_MORE_INPUT;
    }

    auto& gstate = input.global_state.Cast<GlobalState>();
    lock_guard<mutex> const guard(gstate.lock);

    gstate.sink.Write(context.client, chunk);
    return SinkResultType::NEED_MORE_INPUT;
  }

  SinkCombineResultType Combine([[maybe_unused]] ExecutionContext& context,
                                [[maybe_unused]] OperatorSinkCombineInput& input) const override {
    return SinkCombineResultType::FINISHED;
  }

  SinkFinalizeType Finalize([[maybe_unused]] Pipeline& pipeline, [[maybe_unused]] Event& event,
                            ClientContext& context,
                            OperatorSinkFinalizeInput& input) const override {
    (void)context;
    auto& gstate = input.global_state.Cast<GlobalState>();

    {
      lock_guard<mutex> const guard(gstate.lock);
      auto rc = gstate.sink.Finish();
      if (rc != 0) {
        throw IOException("Failed to finalize Lance CTAS write" + LanceFormatErrorSuffix());
      }
    }

    return SinkFinalizeType::READY;
  }

  class SourceState : public GlobalSourceState {
  public:
    bool emitted = false;
  };

  unique_ptr<GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] ClientContext& context) const override {
    return make_uniq<SourceState>();
  }

  SourceResultType GetDataInternal([[maybe_unused]] ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override {
    auto& state = input.global_state.Cast<SourceState>();
    if (state.emitted) {
      return SourceResultType::FINISHED;
    }
    state.emitted = true;

    auto& gstate = sink_state->Cast<GlobalState>();
    LanceEmitRowCount(chunk, NumericCast<int64_t>(gstate.sink.RowCount()));
    return SourceResultType::FINISHED;
  }

  [[nodiscard]] string GetName() const override {
    return "LanceCreateTableAs";
  }

private:
  LanceRestNamespaceConfig namespace_config;
  string table_name;
  string writer_mode;
  string data_storage_version;
  vector<string> column_names;
  vector<LogicalType> column_types;
};

}
PhysicalOperator& LanceCatalog::PlanRemoteCreateTableAs(
    ClientContext& context, PhysicalPlanGenerator& planner, LogicalCreateTable& op,
    PhysicalOperator& plan, CreateTableInfo& create_info, const string& data_storage_version) {
  const auto target = ResolveRestNamespaceTarget(context, *rest_ns);
  auto table_id =
      ResolveRestTableId(context, *rest_ns, target, create_info.GetTableName().GetIdentifierName());
  if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT && table_id.exists) {
    return planner.Make<PhysicalEmptyResult>(op.types, op.estimated_cardinality);
  }
  if (create_info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT && table_id.exists) {
    ThrowLanceRelationExists(create_info.GetTableName().GetIdentifierName());
  }

  auto names = create_info.columns.GetColumnNames();
  auto types = create_info.columns.GetColumnTypes();
  string const mode = CreateTableModeFromConflict(create_info.on_conflict);
  auto& create_as = planner.Make<PhysicalLanceCreateTableAs>(
      op.types, *rest_ns, create_info.GetTableName().GetIdentifierName(), mode,
      data_storage_version, std::move(names), std::move(types), op.estimated_cardinality);
  create_as.children.push_back(plan);
  return create_as;
}

std::string RegistryLocationFromOption(CreateTableInfo& create_info, std::string fallback) {
  const auto location_option = create_info.options.find("location");
  if (location_option == create_info.options.end() || !location_option->second) {
    return fallback;
  }
  return CreateTableOptionValue(*location_option->second, "location");
}

LanceCreateTableAsOutcome ResolveRegistryTarget(ClientContext& context, LogicalCreateTable& op,
                                                CreateTableInfo& create_info,
                                                LanceCreateTableAsTarget& target,
                                                LanceSchemaEntry& lance_schema) {
  auto& registry = *lance_schema.RegistryCatalog();
  const auto& table_name = create_info.GetTableName().GetIdentifierName();
  target.registry_location = RegistryLocationFromOption(
      create_info, LanceAllocateTableLocation(registry, lance_schema.RegistrySchema(), table_name));
  target.dataset_path = LanceResolveRegistryLocation(registry.location, target.registry_location);
  hyleon::metadata::TableInfo existing_row;
  if (!LanceRegistryLookupTable(registry, lance_schema.RegistrySchemaId(), table_name,
                                existing_row)) {
    hyleon::metadata::TableInfo tombstone;
    if (!LanceRegistryLookupDroppedTable(registry, lance_schema.RegistrySchemaId(), table_name,
                                         tombstone)) {
      return LanceCreateTableAsOutcome::CONTINUE;
    }
    if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      return LanceCreateTableAsOutcome::RETURN_EMPTY;
    }
    if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
      ThrowLanceTombstoneExists("table", "records the dataset at \"" + tombstone.location + "\"",
                                table_name);
    }
    existing_row = tombstone;
  } else {
    if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      return LanceCreateTableAsOutcome::RETURN_EMPTY;
    }
    if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY, Identifier(table_name));
    }
  }
  target.registry_location = existing_row.location;
  target.registry_row_exists = true;
  target.dataset_path = LanceResolveRegistryLocation(registry.location, target.registry_location);
  InvalidateMaterializedTableEntry(context, op.schema, Identifier(table_name));
  if (LanceReplacementReusesDataset(
          context, LanceResolveRegistryLocation(registry.location, target.registry_location))) {
    target.prune_replaced_versions = true;
    return LanceCreateTableAsOutcome::CONTINUE;
  }
  RemoveLanceDatasetAt(context,
                       LanceResolveRegistryLocation(registry.location, target.registry_location));
  LanceInvalidateColumnStatsForPath(
      LanceResolveRegistryLocation(registry.location, target.registry_location));
  return LanceCreateTableAsOutcome::CONTINUE;
}

LanceCreateTableAsOutcome ResolveDirectoryTarget(
    ClientContext& context, LogicalCreateTable& op, CreateTableInfo& create_info,
    LanceCreateTableAsTarget& target, const LanceDirectoryNamespaceConfig& namespace_root,
    const string& table_name) {
  target.dataset_path =
      physical_ai::JoinStoragePath(namespace_root.root, LanceDatasetDirectoryName(table_name));
  const bool name_taken = DirectoryNamespaceTableExists(namespace_root, table_name);
  string presence_error;
  auto presence = LanceDatasetPresence::MISSING;
  if (name_taken) {
    presence =
        DirectoryNamespaceDatasetPresence(context, namespace_root, table_name, presence_error);
  }
  const bool replace_requested = create_info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT;
  if (presence == LanceDatasetPresence::UNREADABLE && !replace_requested) {
    throw IOException(UnreadableLanceDatasetError(table_name, presence_error));
  }
  const bool exists = presence == LanceDatasetPresence::READABLE;
  if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT && exists) {
    return LanceCreateTableAsOutcome::RETURN_EMPTY;
  }
  if (create_info.on_conflict == OnCreateConflict::ERROR_ON_CONFLICT && exists) {
    ThrowLanceRelationExists(table_name);
  }
  if (!name_taken || exists) {
    if (exists && replace_requested) {
      InvalidateMaterializedTableEntry(context, op.schema, Identifier(table_name));
      target.prune_replaced_versions = true;
    }
    return LanceCreateTableAsOutcome::CONTINUE;
  }
  InvalidateMaterializedTableEntry(context, op.schema, Identifier(table_name));
  if (presence == LanceDatasetPresence::MISSING) {
    RemoveLanceDatasetAt(context, target.dataset_path);
    LanceInvalidateColumnStatsForPath(target.dataset_path);
  } else {
    RemoveDirectoryNamespaceTable(context, namespace_root, {table_name, target.dataset_path});
  }
  return LanceCreateTableAsOutcome::CONTINUE;
}

LanceCreateTableAsOutcome LanceCatalog::PrepareCreateTableAsTarget(
    ClientContext& context, LogicalCreateTable& op, CreateTableInfo& create_info,
    LanceCreateTableAsTarget& target) {
  const auto& table_name = create_info.GetTableName().GetIdentifierName();
  if (!IsSafeLanceDatasetName(table_name)) {
    ThrowUnsafeLanceNameForStatement("dataset", "CREATE TABLE", table_name);
  }
  if (!directory_ns || directory_ns->root.empty()) {
    ThrowDirectoryNamespaceRootMissing();
  }
  auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(&op.schema);
  target.registry_backed = lance_schema != nullptr && lance_schema->IsRegistryBacked();
  auto target_ns = lance_schema != nullptr ? lance_schema->GetDirectoryNamespace() : nullptr;
  if (!target_ns || target_ns->root.empty()) {
    target_ns = directory_ns;
  }
  if (target.registry_backed) {
    return ResolveRegistryTarget(context, op, create_info, target, *lance_schema);
  }
  return ResolveDirectoryTarget(context, op, create_info, target, *target_ns, table_name);
}

namespace {

void CheckLanceCatalogWritable(Catalog& catalog, const string& operation) {
  auto* lance_catalog = dynamic_cast<LanceCatalog*>(&catalog);
  if (lance_catalog != nullptr) {
    lance_catalog->CheckWritable(operation);
  }
}

}
void LanceSchemaEntry::CheckWritable(const string& operation) {
  CheckLanceCatalogWritable(catalog, operation);
}

void LanceRegistryMaterializeSchema(ClientContext& context, const string& catalog_name,
                                    const hyleon::metadata::SchemaInfo& schema) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
  auto* lance_catalog = dynamic_cast<LanceCatalog*>(&catalog);
  if (lance_catalog == nullptr) {
    throw InternalException(
        R"(Cannot materialize the restored schema "%s": catalog "%s" is not a Lance catalog)",
        schema.name, catalog_name);
  }
  lance_catalog->CreateRegistrySchema(context, schema);
}

void LanceTableEntry::CheckCatalogWritable(const string& operation) const {
  CheckLanceCatalogWritable(catalog, operation);
}

void CheckLanceDatasetPathWritable(ClientContext& context, const string& path,
                                   const char* operation) {
  if (path.empty()) {
    return;
  }
  for (auto& database : DatabaseManager::Get(context).GetDatabases(context)) {
    auto* lance_catalog = dynamic_cast<LanceCatalog*>(&database->GetCatalog());
    if (lance_catalog != nullptr && lance_catalog->OwnsDatasetPath(path)) {
      lance_catalog->CheckWritable(operation);
      return;
    }
  }
}

PhysicalOperator& LanceCatalog::PlanDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                                           LogicalDelete& op, PhysicalOperator& plan) {
  auto* lance_table = TryAsLanceTableEntry(op.table);
  if (lance_table == nullptr) {
    return DuckCatalog::PlanDelete(context, planner, op, plan);
  }
  CheckWritable("DELETE");
  return PlanLanceDelete(context, planner, op, &plan);
}

void LanceRenameTable(ClientContext& context, LanceSchemaEntry& schema_entry, AlterInfo& info) {
  auto& rename = info.Cast<RenameTableInfo>();
  const auto& table_name = rename.GetQualifiedName().Name().GetIdentifierName();
  if (!schema_entry.IsRegistryBacked()) {
    auto* catalog = dynamic_cast<LanceCatalog*>(&schema_entry.catalog);
    if (catalog != nullptr && catalog->IsRemoteNamespace()) {
      throw NotImplementedException(
          "Cannot rename \"%s\": this catalog is a remote namespace, where "
          "renaming a table is the "
          "operation of the service that owns it. Hyleon renames a table when "
          "the row that records "
          "it is its own, which is what a catalog registered by CREATE "
          "DATABASE gives it",
          table_name);
    }
    throw NotImplementedException(
        "Cannot rename \"%s\": this catalog is a directory namespace, where a "
        "table name is the "
        "dataset directory below the catalog root. Renaming without moving "
        "data needs a catalog "
        "registered by CREATE DATABASE, whose tables are rows of the registry",
        table_name);
  }
  const auto& registry = schema_entry.RegistryCatalog();
  const auto new_name = rename.new_table_name.GetIdentifierName();
  if (!IsSafeLanceDatasetName(new_name)) {
    ThrowUnsafeLanceName("table", new_name);
  }
  hyleon::metadata::TableInfo row;
  if (!LanceRegistryLookupTable(*registry, schema_entry.RegistrySchemaId(), table_name, row)) {
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, rename.GetQualifiedName().Name(),
                                         string());
  }
  RequireLanceTableOwner(context, row.id, schema_entry.catalog.GetName().GetIdentifierName(),
                         schema_entry.name.GetIdentifierName(), table_name,
                         "ALTER TABLE ... RENAME TO");
  auto lookup_transaction = CatalogTransaction(schema_entry.catalog, context);
  auto existing = schema_entry.LookupEntry(
      lookup_transaction, EntryLookupInfo(CatalogType::TABLE_ENTRY, rename.GetQualifiedName()));
  auto* lance_entry = existing ? TryAsLanceTableEntry(*existing) : nullptr;
  if (lance_entry == nullptr) {
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, rename.GetQualifiedName().Name(),
                                         string());
  }
  hyleon::metadata::TableInfo other;
  if (LanceRegistryLookupTable(*registry, schema_entry.RegistrySchemaId(), new_name, other)) {
    throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY, rename.new_table_name);
  }
  const int64_t old_version = LanceResolveTableSnapshotVersion(context, *lance_entry);
  LanceRecordDdlRenameTable(context, schema_entry.catalog, *registry->store, row.id,
                            schema_entry.RegistrySchemaId(), table_name, new_name,
                            lance_entry->DatasetUri(), lance_entry->DisplayUri(), old_version);
  auto renamed = lance_entry->Renamed(rename.new_table_name);
  if (!renamed) {
    throw InternalException("Failed to rename Lance table entry");
  }
  RecordPendingEntry<PendingCatalogRename>(
      TransactionId(context, schema_entry.catalog),
      {&schema_entry, &schema_entry.catalog, schema_entry.RegistrySchemaId(), table_name, new_name,
       unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(renamed))});
}

namespace {

shared_ptr<LanceRegistryCatalog> ResolveLanceAttachRegistry(ClientContext& context,
                                                            const string& attach_path,
                                                            AttachInfo& info,
                                                            string& resolved_path) {
  const auto option = info.options.find("hyleon_catalog_id");
  if (option != info.options.end()) {
    const auto catalog_id = option->second.DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
    LanceRegistryCatalog registered;
    if (!TryReadLanceRegistryCatalogById(context, catalog_id, registered)) {
      throw InvalidInputException(
          "The metadata store does not hold catalog %lld, so its tables cannot be listed",
          catalog_id);
    }
    if (NormalizeLanceStorageLocation(registered.location) !=
        NormalizeLanceStorageLocation(attach_path)) {
      throw InvalidInputException(
          "Catalog %s is registered at %s, not at %s; a catalog is attached at the location it is "
          "registered with",
          registered.name, registered.location, attach_path);
    }
    if (!registered.RegistryBacked()) {
      return nullptr;
    }
    return make_shared_ptr<LanceRegistryCatalog>(std::move(registered));
  }
  const auto name_option = info.options.find("hyleon_catalog_name");
  if (name_option == info.options.end()) {
    return nullptr;
  }
  const auto catalog_name =
      name_option->second.DefaultCastAs(LogicalType::VARCHAR).GetValue<string>();
  LanceRegistryCatalog registered;
  if (!TryReadLanceRegistryCatalog(context, catalog_name, registered)) {
    if (attach_path.empty()) {
      throw InvalidInputException(
          "Catalog %s is not in the metadata store and no location was given", catalog_name);
    }
    return nullptr;
  }
  resolved_path = registered.location;
  if (!registered.RegistryBacked()) {
    return nullptr;
  }
  return make_shared_ptr<LanceRegistryCatalog>(std::move(registered));
}

shared_ptr<LanceDirectoryNamespaceConfig> ConfigureLanceDirectoryNamespace(
    ClientContext& context, const string& attach_path, bool read_only) {
  auto root = hyleon::pgwire::UriHasScheme(attach_path)
                  ? attach_path
                  : FileSystem::GetFileSystem(context).ExpandPath(attach_path);
  const LanceResolvedStorageOptions resolved(context, root);
  const string& open_root = resolved.OpenPath();
  const vector<string>& option_keys = resolved.Keys();
  const vector<string>& option_values = resolved.Values();

  string list_error;
  vector<string> discovered_tables;
  if (!TryLanceDirNamespaceListTables(context, open_root, discovered_tables, list_error)) {
    throw IOException("Failed to list tables from Lance directory namespace: " + list_error);
  }
  auto directory_ns = make_shared_ptr<LanceDirectoryNamespaceConfig>();
  directory_ns->root = open_root;
  directory_ns->option_keys = option_keys;
  directory_ns->option_values = option_values;
  if (read_only) {
    CaptureDirectoryNamespaceNames(context, *directory_ns);
  }
  return directory_ns;
}

struct LanceRestAttachState {
  string bearer_token;
  string api_key;
  string bearer_token_override;
  string api_key_override;
};

void ProbeLanceNamespaceForAttach(ClientContext& context,
                                  const LanceNamespaceEndpointOptions& endpoint_options,
                                  const string& namespace_id, bool& read_only,
                                  string& read_only_reason) {
  string list_error;
  vector<string> discovered_tables;
  if (!TryLanceNamespaceListTables(context, ResolveLanceNamespaceTarget(context, endpoint_options),
                                   namespace_id, discovered_tables, list_error)) {
    DUCKDB_LOG_WARNING(context, "hyleon: attaching the namespace %s read only: %s",
                       endpoint_options.endpoint, list_error);
    read_only = true;
    read_only_reason = "the namespace at " + endpoint_options.endpoint + " did not answer (" +
                       list_error +
                       "), so the catalog is served read only and nothing is "
                       "known about what it "
                       "can do";
  }
}

shared_ptr<LanceRestNamespaceConfig> MakeLanceRestNamespaceConfig(
    const LanceNamespaceEndpointOptions& endpoint_options, const string& namespace_id) {
  auto rest_ns = make_shared_ptr<LanceRestNamespaceConfig>();
  rest_ns->endpoint_options = endpoint_options;
  rest_ns->namespace_id = namespace_id;
  return rest_ns;
}

void FinalizeLanceRegistryCatalog(ClientContext& context, LanceCatalog& catalog,
                                  const LanceRegistryCatalog& registry) {
  hyleon::metadata::SchemaInfo default_schema;
  if (!LanceRegistryFindSchema(registry, LANCE_DEFAULT_SCHEMA, default_schema) &&
      !hyleon::metadata::ChangedOrRevived(
          LanceRegistryCreateSchema(registry, LANCE_DEFAULT_SCHEMA, string(), default_schema))) {
    throw IOException(
        "Cannot attach %s: the default schema %s could not be "
        "recorded in the metadata store",
        registry.name, LANCE_DEFAULT_SCHEMA);
  }
  LanceRegistryAdoptExistingLayout(context, registry);
  const auto tree = LanceRegistrySnapshot(*registry.store);
  for (auto& row : LanceRegistryListSchemas(tree, registry.catalog_id)) {
    catalog.CreateRegistrySchema(context, row);
  }
}

unique_ptr<Catalog> LanceStorageAttach(
    [[maybe_unused]] optional_ptr<StorageExtensionInfo> storage_extension_info,
    ClientContext& context, AttachedDatabase& db, const string& name, AttachInfo& info,
    AttachOptions& attach_options) {
  for (const auto* option : {"endpoint", "delimiter", "header", "bearer_token", "api_key",
                             "lance_read_only", "hyleon_catalog_id", "hyleon_catalog_name"}) {
    attach_options.options.erase(option);
  }

  bool read_only = false;
  string read_only_reason;
  if (const auto option = info.options.find("lance_read_only"); option != info.options.end()) {
    read_only = BooleanValue::Get(option->second);
  }
  if (DBConfig::GetConfig(context).options.access_mode == AccessMode::READ_ONLY) {
    read_only = true;
  }

  auto attach_path = info.path;
  string resolved_attach_path = attach_path;
  auto registry = ResolveLanceAttachRegistry(context, attach_path, info, resolved_attach_path);
  attach_path = std::move(resolved_attach_path);
  RegisterLanceDeploymentCredentials(context, name, attach_path);
  auto endpoint = FindLanceNamespaceOption(info, "endpoint");
  auto delimiter = FindLanceNamespaceOption(info, "delimiter");
  auto headers_tsv = LanceNamespaceHeaders(info);

  unique_ptr<DefaultGenerator> generator;
  shared_ptr<LanceDirectoryNamespaceConfig> directory_ns;
  shared_ptr<LanceRestNamespaceConfig> rest_ns;

  auto is_rest_namespace = !endpoint.empty();
  string namespace_id;
  LanceRestAttachState auth;
  LanceNamespaceEndpointOptions endpoint_options;

  if (!is_rest_namespace) {
    directory_ns = ConfigureLanceDirectoryNamespace(context, attach_path, read_only);
  } else {
    namespace_id = attach_path;
    if (namespace_id.empty()) {
      throw InvalidInputException(
          "ATTACH TYPE LANCE with ENDPOINT requires a non-empty namespace id");
    }
    ResolveLanceNamespaceAuth(context, endpoint, info.options, auth.bearer_token, auth.api_key);
    ResolveLanceNamespaceAuthOverrides(info.options, auth.bearer_token_override,
                                       auth.api_key_override);
    endpoint_options = {.endpoint = endpoint,
                        .delimiter = delimiter,
                        .headers_tsv = headers_tsv,
                        .bearer_token_override = auth.bearer_token_override,
                        .api_key_override = auth.api_key_override};
    ProbeLanceNamespaceForAttach(context, endpoint_options, namespace_id, read_only,
                                 read_only_reason);
    rest_ns = MakeLanceRestNamespaceConfig(endpoint_options, namespace_id);
  }

  info.path = ":memory:";
  if (read_only && read_only_reason.empty()) {
    read_only_reason = "the Lance catalog is attached read only";
  }
  auto catalog =
      make_uniq<LanceCatalog>(db, directory_ns, rest_ns, read_only, registry, read_only_reason);
  catalog->Initialize(false);

  auto system_transaction = CatalogTransaction::GetSystemTransaction(db.GetDatabase());
  catalog->ReplaceDefaultSchemaWithLanceSchema(system_transaction);
  catalog->DiscoverDirectorySchemas(context);
  auto& schema = catalog->GetSchema(system_transaction, LANCE_DEFAULT_SCHEMA);

  auto& lance_schema = schema.Cast<LanceSchemaEntry>();
  auto& duck_schema = schema.Cast<DuckSchemaEntry>();
  auto& catalog_set = duck_schema.GetCatalogSet(CatalogType::TABLE_ENTRY);

  if (registry) {
    FinalizeLanceRegistryCatalog(context, *catalog, *registry);
    return catalog;
  }
  if (!is_rest_namespace) {
    generator = make_uniq<LanceDirectoryDefaultGenerator>(*catalog, schema, directory_ns);
  } else {
    generator = make_uniq<LanceRestNamespaceDefaultGenerator>(
        *catalog, schema, std::move(endpoint_options), namespace_id, std::move(auth.bearer_token),
        std::move(auth.api_key), read_only_reason);
  }
  auto* generator_ptr = generator.get();
  catalog_set.SetDefaultGenerator(std::move(generator));
  lance_schema.SetTableDefaultGenerator(generator_ptr);

  (void)name;
  return catalog;
}

}
struct LancePendingAppend {
  string path;
  string metadata_path;
  vector<string> option_keys;
  vector<string> option_values;
  string cache_key;
  void* transaction = nullptr;
  int64_t table_id = 0;
  hyleon::metadata::MetadataStore* store = nullptr;
  string write_mode = "base_write";
};

LancePendingAppend MakeLancePendingAppend(string dataset_uri, vector<string> option_keys,
                                          vector<string> option_values, string cache_key,
                                          void* lance_transaction, int64_t table_id,
                                          hyleon::metadata::MetadataStore* store,
                                          const string& write_mode, const string& metadata_path) {
  LancePendingAppend pending;
  pending.path = std::move(dataset_uri);
  pending.option_keys = std::move(option_keys);
  pending.option_values = std::move(option_values);
  pending.cache_key = std::move(cache_key);
  pending.transaction = lance_transaction;
  pending.table_id = table_id;
  pending.store = store;
  pending.write_mode = write_mode;
  pending.metadata_path = metadata_path;
  return pending;
}

string NewHyleonId(const char* prefix) {
  static atomic<uint64_t> counter{0};
  static thread_local std::random_device random;
  const uint64_t noise = (static_cast<uint64_t>(random()) << 32U) ^ static_cast<uint64_t>(random());
  const auto now = std::chrono::high_resolution_clock::now().time_since_epoch().count();
  return string(prefix) + "-" + to_string(now) + "-" + to_string(noise) + "-" +
         to_string(counter.fetch_add(1));
}

namespace {

struct LanceCommitProgress {
  idx_t committed_count = 0;
  optional_idx failed_index;

  [[nodiscard]] bool Failed() const {
    return failed_index.IsValid();
  }
};

string DescribeLanceCommitFailure(const string& path) {
  return "Failed to commit Lance append transaction for '" + path + "'" + LanceFormatErrorSuffix();
}

string DescribeLancePartialCommit(const vector<LancePendingAppend>& appends,
                                  const LanceCommitProgress& progress) {
  string message =
      "This transaction commits one Lance dataset per commit and "
      "cannot roll back a commit that "
      "already went through.";
  if (progress.committed_count == 0) {
    message += " No dataset was committed.";
  } else {
    vector<string> committed;
    committed.reserve(progress.committed_count);
    for (idx_t idx = 0; idx < progress.committed_count && idx < appends.size(); idx++) {
      committed.push_back(appends[idx].path);
    }
    message += " Committed: " + StringUtil::Join(committed, ", ") + ".";
  }
  vector<string> not_committed;
  for (idx_t idx = progress.failed_index.GetIndex(); idx < appends.size(); idx++) {
    not_committed.push_back(appends[idx].path);
  }
  return message + " Not committed: " + StringUtil::Join(not_committed, ", ") + ".";
}

void* TakeLanceTransaction(void*& transaction) {
  auto* taken = transaction;
  transaction = nullptr;
  return taken;
}

void ReleaseLanceTransaction(void*& transaction) {
  lance_free_transaction(TakeLanceTransaction(transaction));
}

int32_t CommitLanceTransaction(ClientContext& context, LancePendingAppend& pending) {
  auto* transaction = TakeLanceTransaction(pending.transaction);
  if (transaction == nullptr) {
    return 0;
  }
  LanceStorageOptionPointers option_pointers(pending.option_keys, pending.option_values);
  return lance_commit_transaction_with_storage_options(
      pending.path.c_str(), option_pointers.Keys(), option_pointers.Values(),
      option_pointers.Count(), LanceGetSessionHandle(context), transaction);
}

int32_t CommitLanceTransaction(ClientContext& context, const string& path,
                               const vector<string>& option_keys,
                               const vector<string>& option_values, void*& transaction,
                               const string& txid, string* out_ranges = nullptr) {
  auto* taken = TakeLanceTransaction(transaction);
  if (taken == nullptr) {
    return 0;
  }
  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  if (!txid.empty()) {
    char* ranges = nullptr;
    const auto rc = lance_commit_transaction_with_storage_options_txid(
        path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count(),
        LanceGetSessionHandle(context), taken, txid.c_str(),
        out_ranges == nullptr ? nullptr : &ranges);
    if (ranges != nullptr) {
      if (out_ranges != nullptr && rc == 0) {
        *out_ranges = ranges;
        lance_free_string(ranges);
      } else {
        lance_free_string(ranges);
      }
    }
    return rc;
  }
  return lance_commit_transaction_with_storage_options(
      path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count(),
      LanceGetSessionHandle(context), taken);
}

[[noreturn]] void ThrowMemWalCommitError(const string& path) {
  const string detail = LanceFormatErrorSuffix();
  if (detail.find("non-null") != string::npos || detail.find("not-null") != string::npos ||
      detail.find("Invalid argument") != string::npos) {
    throw IOException("Failed to publish MemWAL transaction for '" + path + "'" + detail);
  }
  throw TransactionException("Failed to publish MemWAL transaction for '" + path + "'" + detail);
}

void AppendArtifactRow(string& target, const string& row) {
  if (row.empty()) {
    return;
  }
  if (!target.empty()) {
    target += "~";
  }
  target += row;
}

const string& ParticipantPath(const string& path, const string& metadata_path) {
  return metadata_path.empty() ? path : metadata_path;
}

hyleon::metadata::TransactionParticipant NewParticipant(int64_t table_id, int64_t base_version,
                                                        const string& path, bool memwal,
                                                        const string& write_mode) {
  hyleon::metadata::TransactionParticipant participant;
  participant.table_id = table_id;
  participant.base_version = base_version;
  participant.new_version = base_version;
  participant.path = path;
  participant.memwal = memwal;
  participant.write_mode = write_mode;
  return participant;
}

hyleon::metadata::TransactionParticipant PendingParticipant(int64_t table_id, int64_t base_version,
                                                            int64_t version, const string& path,
                                                            bool memwal, const string& write_mode) {
  hyleon::metadata::TransactionParticipant participant =
      NewParticipant(table_id, base_version, path, memwal, write_mode);
  participant.new_version = version;
  return participant;
}

void RemoveLanceMemWalSstablesRaw(const string& path, const vector<string>& option_keys,
                                  const vector<string>& option_values, const string& artifacts) {
  if (artifacts.empty()) {
    return;
  }
  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  const auto rc =
      lance_mem_wal_remove_sstables(path.c_str(), option_pointers.Keys(), option_pointers.Values(),
                                    option_pointers.Count(), nullptr, artifacts.c_str());
  if (rc < 0) {
    throw IOException("Failed to clean up MemWAL sstable generations for '" + path + "'" +
                      LanceFormatErrorSuffix());
  }
}

void RemoveLanceMemWalSstables(ClientContext& context, const string& path,
                               const string& artifacts) {
  if (artifacts.empty()) {
    return;
  }
  const LanceResolvedStorageOptions resolved(context, path);
  const string& open_path = resolved.OpenPath();
  const vector<string>& option_keys = resolved.Keys();
  const vector<string>& option_values = resolved.Values();
  RemoveLanceMemWalSstablesRaw(open_path, option_keys, option_values, artifacts);
}

void StoreMemWalStorageOptions(const vector<string>& keys, const vector<string>& values,
                               vector<string>& out_keys, vector<string>& out_values) {
  if (!out_keys.empty() || keys.size() != values.size()) {
    return;
  }
  for (idx_t index = 0; index < keys.size(); index++) {
    if (keys[index].starts_with("__hyleon_")) {
      continue;
    }
    out_keys.push_back(keys[index]);
    out_values.push_back(values[index]);
  }
}

void RestoreLanceDatasetVersion(const string& path, const vector<string>& option_keys,
                                const vector<string>& option_values, int64_t target_version) {
  if (path.empty() || target_version <= 0) {
    return;
  }
  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  if (lance_dataset_restore_version(path.c_str(), option_pointers.Keys(), option_pointers.Values(),
                                    option_pointers.Count(), nullptr,
                                    static_cast<uint64_t>(target_version)) < 0) {
    throw IOException("Failed to roll back the Lance dataset version for '" + path + "'" +
                      LanceFormatErrorSuffix());
  }
}

int64_t LanceDatasetLatestVersionRaw(const string& path, const vector<string>& option_keys,
                                     const vector<string>& option_values) {
  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  return lance_dataset_latest_version_with_storage_options(
      path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count());
}

template <class MANAGER>
MANAGER* TryTransactionManager(Transaction& transaction) {
  return dynamic_cast<MANAGER*>(&transaction.manager);
}

template <class MANAGER>
MANAGER* TryTransactionManager(ClientContext& context, Catalog& catalog) {
  return TryTransactionManager<MANAGER>(Transaction::Get(context, catalog));
}

template <class MANAGER>
MANAGER& RequireTransactionManager(Transaction& transaction, const char* requirement) {
  auto* manager = TryTransactionManager<MANAGER>(transaction);
  if (manager == nullptr) {
    throw NotImplementedException("%s requires LanceTransactionManager", requirement);
  }
  return *manager;
}

template <class MANAGER>
MANAGER& RequireTransactionManager(ClientContext& context, Catalog& catalog,
                                   const char* requirement) {
  return RequireTransactionManager<MANAGER>(Transaction::Get(context, catalog), requirement);
}

}
class LanceTransactionManager final : public DuckTransactionManager {
public:
  explicit LanceTransactionManager(AttachedDatabase& db) : DuckTransactionManager(db) {}

  ~LanceTransactionManager() override = default;

  LanceTransactionManager(const LanceTransactionManager&) = delete;
  LanceTransactionManager& operator=(const LanceTransactionManager&) = delete;
  LanceTransactionManager(LanceTransactionManager&&) = delete;
  LanceTransactionManager& operator=(LanceTransactionManager&&) = delete;

  void RegisterPendingAppend(Transaction& transaction_p, LancePendingAppend pending) {
    const auto txid = TransactionId(transaction_p);
    lock_guard<mutex> const guard(pending_lock);
    pending_appends[txid].push_back(std::move(pending));
  }

  int64_t EnsureSnapshot(ClientContext& context, transaction_t txid,
                         hyleon::metadata::MetadataStore& store) {
    auto state = EnsureState(txid, store);
    state->context = &context;
    lock_guard<mutex> const guard(state->lock);
    return EnsureReadSnapshotLocked(*state, context, store);
  }

  void RefreshAutoCommitSnapshot(ClientContext& context, transaction_t txid,
                                 hyleon::metadata::MetadataStore& store) {
    auto state = EnsureState(txid, store);
    state->context = &context;
    lock_guard<mutex> const guard(state->lock);
    if (state->time_travel) {
      return;
    }
    state->snapshot_tsn = store.CurrentCommitTsn();
    state->snapshot_started = true;
    ClearReadCaches(*state);
  }

  int64_t ResolveTableVersion(transaction_t txid, int64_t table_id,
                              hyleon::metadata::MetadataStore& store) {
    auto state = EnsureState(txid, store);
    lock_guard<mutex> const guard(state->lock);
    return ResolveTableVersionLocked(*state, table_id);
  }

  bool HasOwnWrites(transaction_t txid) {
    auto state = FindState(txid);
    if (state == nullptr) {
      return false;
    }
    lock_guard<mutex> const guard(state->lock);
    return state->metadata_started || !state->tables.empty();
  }

  void AppendSnapshotOptions(transaction_t txid, int64_t table_id,
                             hyleon::metadata::MetadataStore& store, vector<string>& out_keys,
                             vector<string>& out_values) {
    auto state = EnsureState(txid, store);
    lock_guard<mutex> const guard(state->lock);
    const int64_t version = ResolveTableVersionLocked(*state, table_id);
    if (version > 0) {
      out_keys.push_back(LANCE_INTERNAL_DATASET_VERSION_OPTION);
      out_values.push_back(to_string(version));
    }
    auto cached = state->visible_memwal.find(table_id);
    if (cached == state->visible_memwal.end()) {
      vector<string> visible;
      store.VisibleMemWalTransactions(table_id, state->snapshot_tsn, visible);
      cached = state->visible_memwal.emplace(table_id, std::move(visible)).first;
    }
    out_keys.push_back(LANCE_INTERNAL_MEMWAL_VISIBLE_OPTION);
    out_values.push_back(physical_ai::JsonQuotedArray(cached->second));
    string ranges;
    auto cached_ranges = state->visible_memwal_ranges.find(table_id);
    if (cached_ranges == state->visible_memwal_ranges.end()) {
      vector<string> committed_ranges;
      store.VisibleMemWalRanges(table_id, state->snapshot_tsn, committed_ranges);
      cached_ranges =
          state->visible_memwal_ranges.emplace(table_id, std::move(committed_ranges)).first;
    }
    for (const auto& entry : cached_ranges->second) {
      if (entry.empty()) {
        continue;
      }
      if (!ranges.empty()) {
        ranges += "~";
      }
      ranges += entry;
    }
    auto own_table = state->tables.find(table_id);
    if (own_table != state->tables.end() && !own_table->second.memwal_ranges.empty()) {
      if (!ranges.empty()) {
        ranges += "~";
      }
      ranges += own_table->second.memwal_ranges;
    }
    out_keys.push_back(LANCE_INTERNAL_MEMWAL_VISIBLE_RANGES_OPTION);
    out_values.push_back(std::move(ranges));
    if (state->metadata_started && !state->md_txid.empty()) {
      out_keys.push_back(LANCE_INTERNAL_MEMWAL_OWN_TXID_OPTION);
      out_values.push_back(state->md_txid);
    }
  }

  void PublishExplicitAppend(ClientContext& context, Transaction& transaction_p,
                             LancePendingAppend pending) {
    RequireWritableSnapshot(context);
    const auto txid = TransactionId(transaction_p);
    auto write = BeginWriteState(context, txid, *pending.store);
    auto& state = write.state;
    const bool memwal = pending.transaction != nullptr &&
                        lance_transaction_is_mem_wal_pending(pending.transaction) != 0;
    const string write_mode = memwal ? pending.write_mode : "base_write";
    auto found = state->tables.find(pending.table_id);
    if (found == state->tables.end()) {
      int64_t base_version = 0;
      if (!pending.store->VisibleDatasetVersion(pending.table_id, state->snapshot_tsn,
                                                base_version)) {
        base_version = 0;
      }
      const auto participant =
          NewParticipant(pending.table_id, base_version,
                         ParticipantPath(pending.path, pending.metadata_path), memwal, write_mode);
      try {
        MetadataPrepareTableWrite(*pending.store, state->md_txid, state->snapshot_tsn, participant);
      } catch (...) {
        ReleaseLanceTransaction(pending.transaction);
        throw;
      }
      MarkMetadataStarted(*state);
      found = state->tables.emplace(pending.table_id, NewTableWriteState(participant, pending.path))
                  .first;
    } else if (!found->second.metadata_prepared) {
      UpgradeWriteMode(found->second.write_mode, write_mode);
      const auto participant =
          PendingParticipant(pending.table_id, found->second.base_version, found->second.version,
                             ParticipantPath(found->second.path, found->second.metadata_path),
                             found->second.memwal || memwal, found->second.write_mode);
      try {
        MetadataPrepareTableWrite(*pending.store, state->md_txid, state->snapshot_tsn, participant);
      } catch (...) {
        ReleaseLanceTransaction(pending.transaction);
        throw;
      }
      MarkMetadataStarted(*state);
      found->second.metadata_prepared = true;
    } else {
      const string previous_mode = found->second.write_mode;
      UpgradeWriteMode(found->second.write_mode, write_mode);
      if (found->second.write_mode != previous_mode) {
        try {
          MetadataSetWriteMode(*pending.store, state->md_txid, pending.table_id,
                               found->second.write_mode);
        } catch (...) {
          ReleaseLanceTransaction(pending.transaction);
          throw;
        }
      }
    }
    if (memwal) {
      found->second.memwal = true;
    }
    StoreMemWalStorageOptions(pending.option_keys, pending.option_values, found->second.option_keys,
                              found->second.option_values);
    if (memwal) {
      string ranges;
      if (CommitLanceTransaction(context, pending.path, pending.option_keys, pending.option_values,
                                 pending.transaction, state->md_txid, &ranges) != 0) {
        ThrowMemWalCommitError(pending.path);
      }
      AppendArtifactRow(found->second.memwal_ranges, ranges);
      pending.store->UpdateParticipantMemWalArtifacts(state->md_txid, pending.table_id,
                                                      found->second.memwal_ranges);
      found->second.physical_version =
          std::max(found->second.physical_version,
                   LanceDatasetLatestVersionRaw(found->second.path, found->second.option_keys,
                                                found->second.option_values));
    } else {
      const int64_t read_version = lance_transaction_read_version(pending.transaction);
      if (CommitLanceTransaction(context, pending.path, pending.option_keys, pending.option_values,
                                 pending.transaction, "") != 0) {
        throw TransactionException("Failed to publish Lance dataset version for '" + pending.path +
                                   "'" + LanceFormatErrorSuffix());
      }
      const int64_t new_version = read_version + 1;
      if (new_version <= found->second.version) {
        throw TransactionException("Lance dataset version did not advance for '" + pending.path +
                                   "'" + LanceFormatErrorSuffix());
      }
      pending.store->UpdateTableWriteVersion(state->md_txid, pending.table_id, new_version);
      found->second.version = new_version;
      found->second.physical_version = std::max(found->second.physical_version, new_version);
    }
    LanceInvalidateDatasetCache(context, pending.cache_key);
  }

  ErrorData CommitTransaction(ClientContext& context, Transaction& transaction_p) override {
    const auto txid = TransactionId(transaction_p);
    auto appends = TakePendingAppends(txid);
    auto state = FindState(txid);
    bool all_tracked = true;
    hyleon::metadata::MetadataStore* store = state ? state->store : nullptr;
    for (const auto& pending : appends) {
      if (pending.table_id <= 0 || pending.store == nullptr) {
        all_tracked = false;
        break;
      }
      if (store == nullptr) {
        store = pending.store;
      }
    }
    if (!all_tracked) {
      if (state != nullptr) {
        HyleonRunIgnoringExceptions([&] { AbortStateMetadata(*state); });
        ReleaseState(txid);
      }
      return CommitUntracked(context, transaction_p, txid, appends);
    }
    if (appends.empty() && (state == nullptr || !state->metadata_started)) {
      auto result = DuckTransactionManager::CommitTransaction(context, transaction_p);
      ReleaseState(txid);
      return result;
    }
    if (store == nullptr) {
      auto result = DuckTransactionManager::CommitTransaction(context, transaction_p);
      ReleaseState(txid);
      return result;
    }
    if (!appends.empty() || (state != nullptr && state->metadata_started)) {
      RequireWritableSnapshot(context);
      if (state != nullptr && state->time_travel) {
        throw InvalidInputException("time travel snapshots are read-only");
      }
    }
    vector<string> cache_keys;
    cache_keys.reserve(appends.size());
    ErrorData failure;
    const bool implicit_transaction_commit =
        context.transaction.IsAutoCommit() && !appends.empty() &&
        (state == nullptr || state->ddl_operations.empty()) &&
        std::ranges::all_of(appends, [](const LancePendingAppend& pending) {
          return pending.transaction != nullptr &&
                 lance_transaction_is_mem_wal_pending(pending.transaction) != 0;
        });
    try {
      {
        auto write = BeginWriteState(context, txid, *store);
        state = write.state;
        for (auto& pending : appends) {
          const bool memwal = pending.transaction != nullptr &&
                              lance_transaction_is_mem_wal_pending(pending.transaction) != 0;
          const string write_mode = memwal ? pending.write_mode : "base_write";
          auto found = state->tables.find(pending.table_id);
          if (found == state->tables.end()) {
            int64_t base_version = 0;
            if (!store->VisibleDatasetVersion(pending.table_id, state->snapshot_tsn,
                                              base_version)) {
              base_version = 0;
            }
            const auto participant = NewParticipant(
                pending.table_id, base_version,
                ParticipantPath(pending.path, pending.metadata_path), memwal, write_mode);
            if (!implicit_transaction_commit) {
              MetadataPrepareTableWrite(*store, state->md_txid, state->snapshot_tsn, participant);
              MarkMetadataStarted(*state);
            }
            found = state->tables
                        .emplace(pending.table_id, NewTableWriteState(participant, pending.path))
                        .first;
          } else if (!found->second.metadata_prepared) {
            UpgradeWriteMode(found->second.write_mode, write_mode);
            const auto participant = PendingParticipant(
                pending.table_id, found->second.base_version, found->second.version,
                ParticipantPath(found->second.path, found->second.metadata_path),
                found->second.memwal || memwal, found->second.write_mode);
            if (!implicit_transaction_commit) {
              MetadataPrepareTableWrite(*store, state->md_txid, state->snapshot_tsn, participant);
              MarkMetadataStarted(*state);
            }
            found->second.metadata_prepared = true;
          } else {
            const string previous_mode = found->second.write_mode;
            UpgradeWriteMode(found->second.write_mode, write_mode);
            if (!implicit_transaction_commit && found->second.write_mode != previous_mode) {
              MetadataSetWriteMode(*store, state->md_txid, pending.table_id,
                                   found->second.write_mode);
            }
          }
          StoreMemWalStorageOptions(pending.option_keys, pending.option_values,
                                    found->second.option_keys, found->second.option_values);
          if (memwal) {
            string ranges;
            if (CommitLanceTransaction(context, pending.path, pending.option_keys,
                                       pending.option_values, pending.transaction, state->md_txid,
                                       &ranges) != 0) {
              ThrowMemWalCommitError(pending.path);
            }
            AppendArtifactRow(found->second.memwal_ranges, ranges);
            found->second.physical_version =
                std::max(found->second.physical_version,
                         LanceDatasetLatestVersionRaw(found->second.path, found->second.option_keys,
                                                      found->second.option_values));
          } else {
            const int64_t read_version = lance_transaction_read_version(pending.transaction);
            if (CommitLanceTransaction(context, pending.path, pending.option_keys,
                                       pending.option_values, pending.transaction, "") != 0) {
              throw TransactionException("Failed to publish Lance dataset version for '" +
                                         pending.path + "'" + LanceFormatErrorSuffix());
            }
            const int64_t new_version = read_version + 1;
            if (new_version <= found->second.version) {
              throw TransactionException("Lance dataset version did not advance for '" +
                                         pending.path + "'" + LanceFormatErrorSuffix());
            }
            store->UpdateTableWriteVersion(state->md_txid, pending.table_id, new_version);
            found->second.version = new_version;
            found->second.physical_version = std::max(found->second.physical_version, new_version);
          }
          cache_keys.push_back(pending.cache_key);
        }
        auto participants = BuildParticipants(*state);
        if (implicit_transaction_commit) {
          (void)store->CommitImplicitTransaction(state->md_txid, state->snapshot_tsn, participants,
                                                 state->ddl_operations);
        } else {
          (void)store->CommitPreparedTransaction(state->md_txid, participants,
                                                 state->ddl_operations);
        }
        state->metadata_started = false;
        for (auto& entry : state->tables) {
          if (entry.second.path.empty()) {
            continue;
          }
          if (entry.second.memwal && entry.second.version == entry.second.base_version &&
              entry.second.physical_version <= entry.second.version) {
            const auto indexes = store->ListIndexes(entry.first);
            if (indexes.empty()) {
              continue;
            }
          }
          try {
            hyleon::metadata::TableInfo row;
            if (!store->GetTableById(entry.first, row)) {
              continue;
            }
            auto handle = LanceOpenResolvedDataset(
                context, entry.second.path, entry.second.option_keys, entry.second.option_values);
            if (!handle) {
              continue;
            }
            LanceSyncTableIndexMetadataRow(context, row, handle.Handle());
          } catch (...) {
            continue;
          }
        }
      }
    } catch (const std::exception& ex) {
      const string message =
          "Failed to commit the cross-dataset transaction: " + std::string(ex.what());
      const auto* metadata_error = dynamic_cast<const hyleon::metadata::MetadataError*>(&ex);
      if (metadata_error != nullptr && LanceIsMetadataConflict(*metadata_error)) {
        failure = ErrorData(SerializationException("%s", LanceCrossDatasetConflictMessage()));
      } else if (message.find("non-null") != string::npos ||
                 message.find("not-null") != string::npos) {
        failure = ErrorData(IOException(message));
      } else {
        failure = ErrorData(TransactionException(message));
      }
      ClearAllPendingCatalogEntries(txid);
      CleanupStateMemWalSstables(*state, failure);
      HyleonRunIgnoringExceptions([&] { AbortStateMetadata(*state); });
      ReleaseAllLanceTransactions(appends);
      for (const auto& key : cache_keys) {
        LanceInvalidateDatasetCache(context, key);
      }
      ReleaseState(txid);
      try {
        RollbackTransaction(transaction_p);
      } catch (std::exception& rollback_error) {
        failure.Merge(ErrorData(rollback_error));
      }
      return failure;
    }
    ApplyPendingCatalogDrops(context, txid);
    ApplyPendingCatalogAlters(context, txid);
    ApplyPendingCatalogRenames(context, txid);
    ApplyPendingSchemaDrops(context, txid);
    auto result = DuckTransactionManager::CommitTransaction(context, transaction_p);
    if (result.HasError()) {
      lance_commit_failure = CreateLanceCommittedFailure(appends);
    }
    for (const auto& key : cache_keys) {
      LanceInvalidateDatasetCache(context, key);
    }
    ReleaseState(txid);
    return result;
  }

  void RollbackTransaction(Transaction& transaction_p) override {
    const auto txid = TransactionId(transaction_p);
    auto appends = TakePendingAppends(txid);
    auto failure = TakeLanceCommitFailure(appends);
    auto state = FindState(txid);
    if (state != nullptr) {
      CleanupStateMemWalSstables(*state, failure);
      try {
        AbortStateMetadata(*state);
      } catch (std::exception& ex) {
        failure.Merge(ErrorData(ex));
      }
    }
    try {
      DuckTransactionManager::RollbackTransaction(transaction_p);
    } catch (...) {
      ReleaseAllLanceTransactions(appends);
      ReleaseState(txid);
      throw;
    }
    ReleaseAllLanceTransactions(appends);
    ReleaseState(txid);
    if (failure.HasError()) {
      throw TransactionException("%s", failure.Message());
    }
  }

  int64_t RecordDdlCreateTable(ClientContext& context, Catalog& catalog,
                               hyleon::metadata::MetadataStore& store, int64_t schema_id,
                               const string& name, const string& location, const string& path,
                               const string& metadata_path, int64_t dataset_version) {
    RequireWritableSnapshot(context);
    const auto txid = TransactionId(context, catalog);
    auto write = BeginWriteState(context, txid, store);
    auto& state = write.state;
    const int64_t table_id = store.AllocateTableId();
    const auto participant = NewParticipant(
        table_id, dataset_version, ParticipantPath(path, metadata_path), false, "base_write");
    MetadataPrepareTableWrite(store, state->md_txid, state->snapshot_tsn, participant);
    MarkMetadataStarted(*state);
    AppendDdlOperation(*state, "CREATE_TABLE", [&](hyleon::metadata::DdlOperation& operation) {
      operation.table_id = table_id;
      operation.schema_id = schema_id;
      operation.name = name;
      operation.location = location;
      operation.path = participant.path;
      operation.dataset_version = dataset_version;
      operation.owner_id = hyleon::auth::CurrentRoleId(context).value_or(0);
    });
    state->tables.emplace(table_id, NewTableWriteState(participant, path));
    return table_id;
  }

  void RecordDdlDropTable(ClientContext& context, Catalog& catalog,
                          hyleon::metadata::MetadataStore& store, int64_t table_id,
                          int64_t schema_id, const string& name) {
    auto write = BeginDdlOperation(context, catalog, store);
    AppendDdlOperation(*write.state, "DROP_TABLE", [&](hyleon::metadata::DdlOperation& operation) {
      operation.table_id = table_id;
      operation.schema_id = schema_id;
      operation.name = name;
    });
  }

  int64_t BeginTableAlter(ClientContext& context, Catalog& catalog,
                          hyleon::metadata::MetadataStore& store, int64_t table_id,
                          const string& path, const string& metadata_path, int64_t base_version) {
    RequireWritableSnapshot(context);
    const auto txid = TransactionId(context, catalog);
    auto write = BeginWriteState(context, txid, store);
    auto& state = write.state;
    auto found = state->tables.find(table_id);
    if (found != state->tables.end()) {
      if (found->second.metadata_path.empty()) {
        found->second.metadata_path = metadata_path;
      }
      if (!found->second.metadata_prepared) {
        const auto participant =
            PendingParticipant(table_id, found->second.base_version, found->second.version,
                               ParticipantPath(found->second.path, found->second.metadata_path),
                               found->second.memwal, "base_write");
        MetadataPrepareTableWrite(store, state->md_txid, state->snapshot_tsn, participant);
        MarkMetadataStarted(*state);
        found->second.metadata_prepared = true;
        found->second.write_mode = "base_write";
      } else if (found->second.write_mode != "base_write") {
        MetadataSetWriteMode(store, state->md_txid, table_id, "base_write");
        found->second.write_mode = "base_write";
      }
      const LanceResolvedStorageOptions resolved(context, path);
      const vector<string>& raw_keys = resolved.Keys();
      const vector<string>& raw_values = resolved.Values();
      StoreMemWalStorageOptions(raw_keys, raw_values, found->second.option_keys,
                                found->second.option_values);
      return found->second.version;
    }
    if (base_version <= 0 &&
        !store.VisibleDatasetVersion(table_id, state->snapshot_tsn, base_version)) {
      base_version = 0;
    }
    const auto participant = NewParticipant(
        table_id, base_version, ParticipantPath(path, metadata_path), false, "base_write");
    MetadataPrepareTableWrite(store, state->md_txid, state->snapshot_tsn, participant);
    MarkMetadataStarted(*state);
    TableWriteState table = NewTableWriteState(participant, path);
    const LanceResolvedStorageOptions resolved(context, path);
    const vector<string>& raw_keys = resolved.Keys();
    const vector<string>& raw_values = resolved.Values();
    StoreMemWalStorageOptions(raw_keys, raw_values, table.option_keys, table.option_values);
    state->tables.emplace(table_id, std::move(table));
    return base_version;
  }

  void FinishTableAlter(ClientContext& context, Catalog& catalog, int64_t table_id,
                        int64_t new_version) {
    auto state = FindState(TransactionId(context, catalog));
    if (state == nullptr || state->store == nullptr) {
      return;
    }
    lock_guard<mutex> const guard(state->lock);
    auto found = state->tables.find(table_id);
    if (found == state->tables.end() || !found->second.metadata_prepared) {
      return;
    }
    if (new_version > found->second.version) {
      state->store->UpdateTableWriteVersion(state->md_txid, table_id, new_version);
      found->second.version = new_version;
      found->second.physical_version = std::max(found->second.physical_version, new_version);
    }
    found->second.memwal = !found->second.memwal_ranges.empty();
  }

  void MarkMaintenanceCompaction(ClientContext& context, transaction_t txid,
                                 hyleon::metadata::MetadataStore& store, int64_t table_id) {
    auto state = EnsureState(txid, store);
    state->context = &context;
    lock_guard<mutex> const guard(state->lock);
    auto found = state->tables.find(table_id);
    if (found == state->tables.end() || !found->second.metadata_prepared) {
      return;
    }
    found->second.maintenance_compaction = true;
    found->second.maintenance_cutoff_tsn = state->snapshot_tsn;
  }

  void RecordDdlRenameTable(ClientContext& context, Catalog& catalog,
                            hyleon::metadata::MetadataStore& store, int64_t table_id,
                            int64_t schema_id, const string& old_name, const string& new_name,
                            const string& path, const string& metadata_path, int64_t base_version) {
    RequireWritableSnapshot(context);
    const auto txid = TransactionId(context, catalog);
    auto write = BeginWriteState(context, txid, store);
    auto& state = write.state;
    if (state->tables.find(table_id) == state->tables.end()) {
      if (base_version <= 0 &&
          !store.VisibleDatasetVersion(table_id, state->snapshot_tsn, base_version)) {
        base_version = 0;
      }
      const auto participant = NewParticipant(
          table_id, base_version, ParticipantPath(path, metadata_path), false, "base_write");
      MetadataPrepareTableWrite(store, state->md_txid, state->snapshot_tsn, participant);
      TableWriteState table = NewTableWriteState(participant, path);
      const LanceResolvedStorageOptions resolved(context, path);
      const vector<string>& raw_keys = resolved.Keys();
      const vector<string>& raw_values = resolved.Values();
      StoreMemWalStorageOptions(raw_keys, raw_values, table.option_keys, table.option_values);
      state->tables.emplace(table_id, std::move(table));
    } else {
      auto found = state->tables.find(table_id);
      if (found != state->tables.end() && found->second.metadata_path.empty()) {
        found->second.metadata_path = metadata_path;
      }
      store.EnsureTransaction(state->md_txid, state->snapshot_tsn);
    }
    MarkMetadataStarted(*state);
    AppendDdlOperation(*state, "RENAME_TABLE", [&](hyleon::metadata::DdlOperation& operation) {
      operation.table_id = table_id;
      operation.schema_id = schema_id;
      operation.name = old_name;
      operation.new_name = new_name;
    });
  }

  int64_t RecordDdlCreateSchema(ClientContext& context, Catalog& catalog,
                                hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                                const string& name, const string& location) {
    auto write = BeginDdlOperation(context, catalog, store);
    const auto schema_id = store.AllocateSchemaId();
    AppendDdlOperation(*write.state, "CREATE_SCHEMA",
                       [&](hyleon::metadata::DdlOperation& operation) {
                         operation.schema_id = schema_id;
                         operation.catalog_id = catalog_id;
                         operation.name = name;
                         operation.location = location;
                         operation.owner_id = hyleon::auth::CurrentRoleId(context).value_or(0);
                       });
    return schema_id;
  }

  void RecordDdlDropSchema(ClientContext& context, Catalog& catalog,
                           hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                           int64_t schema_id, const string& name) {
    auto write = BeginDdlOperation(context, catalog, store);
    AppendDdlOperation(*write.state, "DROP_SCHEMA", [&](hyleon::metadata::DdlOperation& operation) {
      operation.catalog_id = catalog_id;
      operation.schema_id = schema_id;
      operation.name = name;
    });
  }

  void RecordDdlCreateIndex(ClientContext& context, Catalog& catalog,
                            hyleon::metadata::MetadataStore& store, int64_t table_id,
                            const string& name, const string& index_type,
                            const string& columns_json, const string& params_json,
                            const string& details_json, bool replace_existing) {
    auto write = BeginDdlOperation(context, catalog, store);
    AppendDdlOperation(*write.state, "CREATE_INDEX",
                       [&](hyleon::metadata::DdlOperation& operation) {
                         operation.table_id = table_id;
                         operation.name = name;
                         operation.index_type = index_type;
                         operation.columns_json = columns_json;
                         operation.params_json = params_json;
                         operation.details_json = details_json;
                         operation.replace_existing = replace_existing;
                       });
    write.state->index_changed = true;
  }

  void RecordDdlDropIndex(ClientContext& context, Catalog& catalog,
                          hyleon::metadata::MetadataStore& store, int64_t table_id,
                          int64_t index_id, int64_t index_version) {
    auto write = BeginDdlOperation(context, catalog, store);
    AppendDdlOperation(*write.state, "DROP_INDEX", [&](hyleon::metadata::DdlOperation& operation) {
      operation.table_id = table_id;
      operation.index_id = index_id;
      operation.index_version = index_version;
    });
    write.state->index_changed = true;
  }

  void MarkIndexMetadataChanged(ClientContext& context, Catalog& catalog) {
    auto state = FindState(TransactionId(context, catalog));
    if (state == nullptr) {
      return;
    }
    lock_guard<mutex> const guard(state->lock);
    state->index_changed = true;
  }

private:
  struct TableWriteState {
    int64_t base_version = 0;
    int64_t version = 0;
    int64_t physical_version = 0;
    string path;
    string metadata_path;
    bool memwal = false;
    string write_mode = "base_write";
    bool metadata_prepared = false;
    string memwal_ranges;
    bool maintenance_compaction = false;
    int64_t maintenance_cutoff_tsn = 0;
    vector<string> option_keys;
    vector<string> option_values;
  };

  struct PendingTransactionState {
    mutex lock;
    int64_t snapshot_tsn = 0;
    bool snapshot_started = false;
    hyleon::metadata::MetadataStore* store = nullptr;
    string md_txid;
    atomic<bool> metadata_started{false};
    bool time_travel = false;
    bool index_changed = false;
    ClientContext* context = nullptr;
    unordered_map<int64_t, TableWriteState> tables;
    unordered_map<int64_t, vector<string>> visible_memwal;
    unordered_map<int64_t, vector<string>> visible_memwal_ranges;
    unordered_map<int64_t, int64_t> visible_versions;
    vector<hyleon::metadata::DdlOperation> ddl_operations;
  };

  static int WriteModeRank(const string& mode) {
    if (mode == "append_only") {
      return 0;
    }
    if (mode == "modify_existing") {
      return 1;
    }
    return 2;
  }

  static void UpgradeWriteMode(string& current, const string& incoming) {
    if (WriteModeRank(incoming) > WriteModeRank(current)) {
      current = incoming;
    }
  }

  static TableWriteState NewTableWriteState(
      const hyleon::metadata::TransactionParticipant& participant, const string& path) {
    TableWriteState table;
    table.base_version = participant.base_version;
    table.version = participant.new_version;
    table.physical_version = participant.new_version;
    table.path = path;
    table.metadata_path = participant.path;
    table.memwal = participant.memwal;
    table.write_mode = participant.write_mode;
    table.metadata_prepared = true;
    return table;
  }

  static void MetadataPrepareTableWrite(
      hyleon::metadata::MetadataStore& store, const string& txid, int64_t snapshot_tsn,
      const hyleon::metadata::TransactionParticipant& participant) {
    try {
      store.PrepareTableWrite(txid, snapshot_tsn, participant);
    } catch (const hyleon::metadata::MetadataError& error) {
      if (LanceIsMetadataConflict(error)) {
        ThrowLanceCrossDatasetConflict();
      }
      throw;
    }
  }

  static void MetadataSetWriteMode(hyleon::metadata::MetadataStore& store, const string& txid,
                                   int64_t table_id, const string& write_mode) {
    try {
      store.SetParticipantWriteMode(txid, table_id, write_mode);
    } catch (const hyleon::metadata::MetadataError& error) {
      if (LanceIsMetadataConflict(error)) {
        ThrowLanceCrossDatasetConflict();
      }
      throw;
    }
  }

  static int64_t ResolveTableVersionLocked(PendingTransactionState& state, int64_t table_id) {
    auto found = state.tables.find(table_id);
    if (found != state.tables.end()) {
      return found->second.version;
    }
    int64_t version = 0;
    auto cached = state.visible_versions.find(table_id);
    if (cached != state.visible_versions.end()) {
      return cached->second;
    }
    if (state.store != nullptr &&
        state.store->VisibleDatasetVersion(table_id, state.snapshot_tsn, version)) {
      state.visible_versions.emplace(table_id, version);
      return version;
    }
    return 0;
  }

  static void ClearReadCaches(PendingTransactionState& state) {
    state.visible_versions.clear();
    state.visible_memwal.clear();
    state.visible_memwal_ranges.clear();
  }

  static int64_t EnsureReadSnapshotLocked(PendingTransactionState& state, ClientContext& context,
                                          hyleon::metadata::MetadataStore& store) {
    const auto override_tsn = ResolveSnapshotOverride(context, store);
    if (override_tsn.has_value()) {
      if (state.snapshot_started) {
        if (!state.time_travel || state.snapshot_tsn != *override_tsn) {
          throw InvalidInputException("snapshot options cannot change inside a transaction");
        }
        return state.snapshot_tsn;
      }
      state.time_travel = true;
      state.snapshot_tsn = *override_tsn;
      state.snapshot_started = true;
      ClearReadCaches(state);
      return state.snapshot_tsn;
    }
    if (state.snapshot_started) {
      return state.snapshot_tsn;
    }
    state.snapshot_tsn = store.CurrentCommitTsn();
    state.snapshot_started = true;
    ClearReadCaches(state);
    return state.snapshot_tsn;
  }

  static int64_t EnsureWriteSnapshotLocked(PendingTransactionState& state,
                                           hyleon::metadata::MetadataStore& store) {
    if (state.time_travel) {
      throw InvalidInputException("time travel snapshots are read-only");
    }
    if (!state.snapshot_started) {
      state.snapshot_tsn = store.CurrentCommitTsn();
      state.snapshot_started = true;
      ClearReadCaches(state);
    }
    return state.snapshot_tsn;
  }

  static void MarkMetadataStarted(PendingTransactionState& state) {
    state.metadata_started = true;
  }

  struct LockedWriteState {
    shared_ptr<PendingTransactionState> state;
    unique_lock<mutex> guard;
  };

  LockedWriteState BeginWriteState(ClientContext& context, transaction_t txid,
                                   hyleon::metadata::MetadataStore& store) {
    auto state = EnsureState(txid, store);
    state->context = &context;
    unique_lock<mutex> guard(state->lock);
    (void)EnsureWriteSnapshotLocked(*state, store);
    return {std::move(state), std::move(guard)};
  }

  LockedWriteState BeginDdlOperation(ClientContext& context, Catalog& catalog,
                                     hyleon::metadata::MetadataStore& store) {
    RequireWritableSnapshot(context);
    const auto txid = TransactionId(context, catalog);
    auto write = BeginWriteState(context, txid, store);
    store.EnsureTransaction(write.state->md_txid, write.state->snapshot_tsn);
    MarkMetadataStarted(*write.state);
    return write;
  }

  static void AppendDdlOperation(PendingTransactionState& state, const char* action,
                                 const std::function<void(hyleon::metadata::DdlOperation&)>& fill) {
    hyleon::metadata::DdlOperation operation;
    operation.action = action;
    fill(operation);
    state.ddl_operations.push_back(std::move(operation));
  }

  shared_ptr<PendingTransactionState> FindState(transaction_t txid) {
    lock_guard<mutex> const guard(states_lock);
    auto found = states.find(txid);
    return found == states.end() ? nullptr : found->second;
  }

  shared_ptr<PendingTransactionState> EnsureState(transaction_t txid,
                                                  hyleon::metadata::MetadataStore& store) {
    shared_ptr<PendingTransactionState> state;
    {
      lock_guard<mutex> const guard(states_lock);
      auto& slot = states[txid];
      if (slot == nullptr) {
        slot = make_shared_ptr<PendingTransactionState>();
      }
      state = slot;
    }
    lock_guard<mutex> const guard(state->lock);
    if (state->md_txid.empty()) {
      auto md_txid = NewHyleonId("tx");
      state->store = &store;
      state->md_txid = std::move(md_txid);
    } else if (state->store == nullptr) {
      state->store = &store;
    }
    return state;
  }

  static vector<hyleon::metadata::TransactionParticipant> BuildParticipants(
      PendingTransactionState& state) {
    vector<hyleon::metadata::TransactionParticipant> participants;
    participants.reserve(state.tables.size());
    for (const auto& entry : state.tables) {
      if (!entry.second.metadata_prepared) {
        continue;
      }
      hyleon::metadata::TransactionParticipant participant =
          PendingParticipant(entry.first, entry.second.base_version, entry.second.version,
                             ParticipantPath(entry.second.path, entry.second.metadata_path),
                             entry.second.memwal, entry.second.write_mode);
      participant.memwal_ranges = entry.second.memwal_ranges;
      participant.maintenance_compaction = entry.second.maintenance_compaction;
      participant.maintenance_cutoff_tsn = entry.second.maintenance_cutoff_tsn;
      participants.push_back(std::move(participant));
    }
    sort(participants.begin(), participants.end(),
         [](const auto& left, const auto& right) { return left.table_id < right.table_id; });
    return participants;
  }

  static void AbortStateMetadata(PendingTransactionState& state) {
    if (!state.metadata_started || state.store == nullptr || state.md_txid.empty()) {
      return;
    }
    state.store->AbortPreparedTransaction(state.md_txid);
    state.metadata_started = false;
  }

  void ReleaseState(transaction_t txid) {
    ClearAllPendingCatalogEntries(txid);
    shared_ptr<PendingTransactionState> state;
    {
      lock_guard<mutex> const guard(states_lock);
      auto found = states.find(txid);
      if (found != states.end()) {
        state = std::move(found->second);
        states.erase(found);
      }
    }
  }

  static void CleanupStateMemWalSstables(PendingTransactionState& state, ErrorData& failure) {
    for (auto& entry : state.tables) {
      try {
        if (!entry.second.memwal_ranges.empty()) {
          RemoveLanceMemWalSstablesRaw(entry.second.path, entry.second.option_keys,
                                       entry.second.option_values, entry.second.memwal_ranges);
        }
        const int64_t expected_latest =
            std::max(entry.second.version, entry.second.physical_version);
        int64_t restore_version = entry.second.base_version;
        if (state.store != nullptr) {
          int64_t visible_version = 0;
          if (state.store->VisibleDatasetVersion(entry.first, state.store->CurrentCommitTsn(),
                                                 visible_version) &&
              visible_version > restore_version) {
            restore_version = visible_version;
          }
        }
        if (restore_version > 0 && restore_version < expected_latest &&
            !entry.second.path.empty() &&
            LanceDatasetLatestVersionRaw(entry.second.path, entry.second.option_keys,
                                         entry.second.option_values) == expected_latest) {
          RestoreLanceDatasetVersion(entry.second.path, entry.second.option_keys,
                                     entry.second.option_values, restore_version);
        }
        if (state.context != nullptr && !entry.second.path.empty()) {
          LanceInvalidateDatasetCacheForPath(*state.context, entry.second.path);
        }
      } catch (std::exception& ex) {
        failure.Merge(ErrorData(ex));
      }
    }
  }

  ErrorData CommitUntracked(ClientContext& context, Transaction& transaction_p, transaction_t txid,
                            vector<LancePendingAppend>& appends) {
    auto progress = CommitLanceAppends(context, appends);
    if (progress.Failed()) {
      lance_commit_failure = LanceCommitFailure(appends, progress);
      try {
        RollbackTransaction(transaction_p);
      } catch (std::exception& ex) {
        lance_commit_failure.Merge(ErrorData(ex));
      }
      InvalidateLanceCaches(context, appends);
      ReleaseState(txid);
      return lance_commit_failure;
    }
    auto result = DuckTransactionManager::CommitTransaction(context, transaction_p);
    if (result.HasError()) {
      lance_commit_failure = CreateLanceCommittedFailure(appends);
    }
    InvalidateLanceCaches(context, appends);
    ReleaseState(txid);
    return result;
  }

  static LanceCommitProgress CommitLanceAppends(ClientContext& context,
                                                vector<LancePendingAppend>& appends) {
    LanceCommitProgress progress;
    while (progress.committed_count < appends.size()) {
      auto& pending = appends[progress.committed_count];
      if (CommitLanceTransaction(context, pending) != 0) {
        progress.failed_index = progress.committed_count;
        break;
      }
      LanceSyncIndexMetadataAfterCommit(context, pending.path, pending.option_keys,
                                        pending.option_values);
      progress.committed_count++;
    }
    if (progress.Failed()) {
      ReleaseUncommittedLanceTransactions(appends, progress.failed_index.GetIndex());
    }
    return progress;
  }

  static ErrorData LanceCommitFailure(const vector<LancePendingAppend>& appends,
                                      const LanceCommitProgress& progress) {
    return {TransactionException(StringUtil::Format(
        "%s %s", DescribeLanceCommitFailure(appends[progress.failed_index.GetIndex()].path),
        DescribeLancePartialCommit(appends, progress)))};
  }

  ErrorData TakeLanceCommitFailure(const vector<LancePendingAppend>& appends) {
    auto failure = std::move(lance_commit_failure);
    lance_commit_failure = ErrorData();
    if (!failure.HasError()) {
      return failure;
    }
    vector<string> committed;
    vector<string> not_committed;
    for (const auto& pending : appends) {
      (pending.transaction == nullptr ? committed : not_committed).push_back(pending.path);
    }
    if (committed.empty()) {
      return failure;
    }
    failure.Merge(ErrorData(
        TransactionException("Rolled back without reverting the Lance commit that already went "
                             "through. Committed: " +
                             StringUtil::Join(committed, ", ") +
                             ". Not committed: " + StringUtil::Join(not_committed, ", ") + ".")));
    return failure;
  }

  static ErrorData CreateLanceCommittedFailure(const vector<LancePendingAppend>& appends) {
    if (appends.empty()) {
      return {};
    }
    vector<string> paths;
    paths.reserve(appends.size());
    for (const auto& pending : appends) {
      paths.push_back(pending.path);
    }
    return {
        TransactionException("The Lance commit went through, but the "
                             "surrounding database transaction did not. "
                             "Committed: " +
                             StringUtil::Join(paths, ", ") + ".")};
  }

  vector<LancePendingAppend> TakePendingAppends(transaction_t txid) {
    lock_guard<mutex> const guard(pending_lock);
    auto it = pending_appends.find(txid);
    if (it == pending_appends.end()) {
      return {};
    }
    auto appends = std::move(it->second);
    pending_appends.erase(it);
    return appends;
  }

  static void ReleaseUncommittedLanceTransactions(vector<LancePendingAppend>& appends,
                                                  idx_t failed_index) {
    for (idx_t idx = failed_index; idx < appends.size(); idx++) {
      ReleaseLanceTransaction(appends[idx].transaction);
    }
  }

  static void ReleaseAllLanceTransactions(vector<LancePendingAppend>& appends) {
    for (auto& pending : appends) {
      ReleaseLanceTransaction(pending.transaction);
    }
  }

  static void InvalidateLanceCaches(ClientContext& context,
                                    const vector<LancePendingAppend>& appends) {
    for (const auto& pending : appends) {
      LanceInvalidateDatasetCache(context, pending.cache_key);
    }
  }

  mutex pending_lock;
  unordered_map<transaction_t, vector<LancePendingAppend>> pending_appends;
  mutex states_lock;
  unordered_map<transaction_t, shared_ptr<PendingTransactionState>> states;
  ErrorData lance_commit_failure;
};

namespace {

unique_ptr<TransactionManager> LanceStorageTransactionManager(
    [[maybe_unused]] optional_ptr<StorageExtensionInfo> info, AttachedDatabase& db,
    [[maybe_unused]] Catalog& catalog) {
  return make_uniq<LanceTransactionManager>(db);
}

LanceTransactionManager* TryLanceManager(Transaction& transaction) {
  return TryTransactionManager<LanceTransactionManager>(transaction);
}

LanceTransactionManager& RequireLanceManager(ClientContext& context, Catalog& catalog,
                                             const char* requirement) {
  return RequireTransactionManager<LanceTransactionManager>(context, catalog, requirement);
}

}
void RegisterLanceStorage(DBConfig& config) {
  auto ext = make_uniq<StorageExtension>();
  ext->attach = LanceStorageAttach;
  ext->create_transaction_manager = LanceStorageTransactionManager;
  StorageExtension::Register(config, "lance", std::move(ext));
}

void RegisterLancePendingAppend(ClientContext& context, Catalog& catalog, string dataset_uri,
                                vector<string> option_keys, vector<string> option_values,
                                string cache_key, void* lance_transaction, int64_t table_id,
                                hyleon::metadata::MetadataStore* store, const string& write_mode,
                                const string& metadata_path) {
  auto& txn = Transaction::Get(context, catalog);
  auto* tm = TryLanceManager(txn);
  if (tm == nullptr) {
    ReleaseLanceTransaction(lance_transaction);
    throw InternalException("RegisterLancePendingAppend requires LanceTransactionManager");
  }
  tm->RegisterPendingAppend(
      txn, MakeLancePendingAppend(std::move(dataset_uri), std::move(option_keys),
                                  std::move(option_values), std::move(cache_key), lance_transaction,
                                  table_id, store, write_mode, metadata_path));
}

int64_t LanceEnsureTransactionSnapshot(ClientContext& context, Catalog& catalog,
                                       hyleon::metadata::MetadataStore& store) {
  auto& transaction = Transaction::Get(context, catalog);
  auto* manager = TryLanceManager(transaction);
  if (manager == nullptr) {
    return 0;
  }
  return manager->EnsureSnapshot(context, TransactionId(transaction), store);
}

int64_t LanceEnsureRegistrySnapshot(ClientContext& context,
                                    hyleon::metadata::MetadataStore& store) {
  for (const auto& catalog : store.ListCatalogs()) {
    Catalog* duck_catalog = nullptr;
    try {
      duck_catalog = &Catalog::GetCatalog(context, Identifier(catalog.name));
    } catch (...) {
      continue;
    }
    return LanceEnsureTransactionSnapshot(context, *duck_catalog, store);
  }
  return 0;
}

int64_t LanceResolveTransactionTableVersion(ClientContext& context, Catalog& catalog,
                                            hyleon::metadata::MetadataStore& store,
                                            int64_t table_id) {
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, catalog);
  if (manager == nullptr) {
    return 0;
  }
  const auto txid = TransactionId(context, catalog);
  (void)manager->EnsureSnapshot(context, txid, store);
  return manager->ResolveTableVersion(txid, table_id, store);
}

void LanceAppendTableSnapshotOptions(ClientContext& context, const LanceTableEntry& table,
                                     vector<string>& option_keys, vector<string>& option_values) {
  auto* store = table.RegistryStore();
  if (store == nullptr || table.RegistryTableId() <= 0) {
    return;
  }
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, table.catalog);
  if (manager == nullptr) {
    return;
  }
  const auto txid = TransactionId(context, table.catalog);
  (void)manager->EnsureSnapshot(context, txid, *store);
  manager->AppendSnapshotOptions(txid, table.RegistryTableId(), *store, option_keys, option_values);
}

void LanceAppendRegistrySnapshotOptions(ClientContext& context, Catalog& catalog,
                                        hyleon::metadata::MetadataStore& store, int64_t table_id,
                                        vector<string>& option_keys,
                                        vector<string>& option_values) {
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, catalog);
  if (manager == nullptr) {
    return;
  }
  const auto txid = TransactionId(context, catalog);
  (void)manager->EnsureSnapshot(context, txid, store);
  manager->AppendSnapshotOptions(txid, table_id, store, option_keys, option_values);
}

bool LanceCanUseCachedDatasetHandle(ClientContext& context, const LanceTableEntry& table) {
  if (table.RegistryStore() == nullptr || table.RegistryTableId() <= 0) {
    return false;
  }
  try {
    auto* manager = TryTransactionManager<LanceTransactionManager>(context, table.catalog);
    if (manager == nullptr) {
      return false;
    }
    return !manager->HasOwnWrites(TransactionId(context, table.catalog));
  } catch (...) {
    return false;
  }
}

void PublishLanceExplicitAppend(ClientContext& context, Catalog& catalog, string dataset_uri,
                                vector<string> option_keys, vector<string> option_values,
                                string cache_key, void* lance_transaction, int64_t table_id,
                                hyleon::metadata::MetadataStore* store, const string& write_mode,
                                const string& metadata_path) {
  auto& transaction = Transaction::Get(context, catalog);
  auto* manager = TryLanceManager(transaction);
  if (manager == nullptr || store == nullptr || table_id <= 0) {
    ReleaseLanceTransaction(lance_transaction);
    throw InternalException("PublishLanceExplicitAppend requires LanceTransactionManager");
  }
  manager->PublishExplicitAppend(
      context, transaction,
      MakeLancePendingAppend(std::move(dataset_uri), std::move(option_keys),
                             std::move(option_values), std::move(cache_key), lance_transaction,
                             table_id, store, write_mode, metadata_path));
}

int64_t LanceRecordDdlCreateTable(ClientContext& context, Catalog& catalog,
                                  hyleon::metadata::MetadataStore& store, int64_t schema_id,
                                  const string& name, const string& location, const string& path,
                                  const string& metadata_path, int64_t dataset_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  return manager.RecordDdlCreateTable(context, catalog, store, schema_id, name, location, path,
                                      metadata_path, dataset_version);
}

void LanceRecordDdlDropTable(ClientContext& context, Catalog& catalog,
                             hyleon::metadata::MetadataStore& store, int64_t table_id,
                             int64_t schema_id, const string& name) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlDropTable(context, catalog, store, table_id, schema_id, name);
}

void LanceBeginTableAlter(ClientContext& context, Catalog& catalog,
                          hyleon::metadata::MetadataStore& store, int64_t table_id,
                          const string& path, const string& metadata_path, int64_t base_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  (void)manager.BeginTableAlter(context, catalog, store, table_id, path, metadata_path,
                                base_version);
}

void LanceRefreshAutoCommitSnapshot(ClientContext& context, Catalog& catalog,
                                    hyleon::metadata::MetadataStore& store) {
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, catalog);
  if (manager == nullptr) {
    return;
  }
  manager->RefreshAutoCommitSnapshot(context, TransactionId(context, catalog), store);
}

void LanceFinishTableAlter(ClientContext& context, Catalog& catalog, int64_t table_id,
                           int64_t new_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.FinishTableAlter(context, catalog, table_id, new_version);
}

void LanceMarkTableMaintenanceCompaction(ClientContext& context, Catalog& catalog,
                                         hyleon::metadata::MetadataStore& store, int64_t table_id) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.MarkMaintenanceCompaction(context, TransactionId(context, catalog), store, table_id);
}

int64_t LanceTrackedTableAlter::Finish(ClientContext& context, const string& path) const {
  if (!tracked) {
    return old_version;
  }
  const int64_t new_version = LanceDatasetLatestVersion(context, path);
  LanceFinishTableAlter(context, *catalog, table_id, new_version);
  return new_version;
}

void LanceTrackedTableAlter::Settle(ClientContext& context, const string& path) const {
  if (!tracked) {
    return;
  }
  HyleonRunIgnoringExceptions([&] {
    const int64_t new_version = LanceDatasetLatestVersion(context, path);
    if (new_version > old_version) {
      LanceFinishTableAlter(context, *catalog, table_id, new_version);
    }
  });
}

LanceTrackedTableAlter LanceTrackedAlterOf(const LanceTableEntry& table) {
  LanceTrackedTableAlter alter;
  alter.catalog = &table.catalog;
  alter.table_id = table.RegistryTableId();
  alter.tracked = table.RegistryStore() != nullptr && alter.table_id > 0;
  return alter;
}

LanceTrackedTableAlter LanceBeginTrackedTableAlter(ClientContext& context,
                                                   const LanceTableEntry& table) {
  return LanceBeginTrackedTableAlter(context, table, table.DatasetUri(), table.DisplayUri());
}

LanceTrackedTableAlter LanceBeginTrackedTableAlter(ClientContext& context,
                                                   const LanceTableEntry& table, const string& path,
                                                   const string& metadata_path) {
  auto alter = LanceTrackedAlterOf(table);
  if (!alter.tracked) {
    return alter;
  }
  alter.old_version = LanceResolveTableSnapshotVersion(context, table);
  LanceBeginTableAlter(context, table.catalog, *table.RegistryStore(), alter.table_id, path,
                       metadata_path, alter.old_version);
  return alter;
}

void LanceReserveAppendOnlyMemWalBase(ClientContext& context, const LanceTableEntry& table) {
  if (table.RegistryTableId() <= 0 || table.RegistryStore() == nullptr ||
      !LancePrimaryKeyColumns(table.GetConstraints()).empty()) {
    return;
  }
  const int64_t old_version = LanceResolveTableSnapshotVersion(context, table);
  LanceBeginTableAlter(context, table.catalog, *table.RegistryStore(), table.RegistryTableId(),
                       table.DatasetUri(), table.DisplayUri(), old_version);
}

void LanceRecordDdlRenameTable(ClientContext& context, Catalog& catalog,
                               hyleon::metadata::MetadataStore& store, int64_t table_id,
                               int64_t schema_id, const string& old_name, const string& new_name,
                               const string& path, const string& metadata_path,
                               int64_t base_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlRenameTable(context, catalog, store, table_id, schema_id, old_name, new_name,
                               path, metadata_path, base_version);
}

int64_t LanceRecordDdlCreateSchema(ClientContext& context, Catalog& catalog,
                                   hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                                   const string& name, const string& location) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  return manager.RecordDdlCreateSchema(context, catalog, store, catalog_id, name, location);
}

void LanceRecordDdlDropSchema(ClientContext& context, Catalog& catalog,
                              hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                              int64_t schema_id, const string& name) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlDropSchema(context, catalog, store, catalog_id, schema_id, name);
}

void LanceRecordDdlCreateIndex(ClientContext& context, Catalog& catalog,
                               hyleon::metadata::MetadataStore& store, int64_t table_id,
                               const string& name, const string& index_type,
                               const string& columns_json, const string& params_json,
                               const string& details_json, bool replace_existing) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlCreateIndex(context, catalog, store, table_id, name, index_type, columns_json,
                               params_json, details_json, replace_existing);
}

void LanceRecordDdlDropIndex(ClientContext& context, Catalog& catalog,
                             hyleon::metadata::MetadataStore& store, int64_t table_id,
                             int64_t index_id, int64_t index_version) {
  auto& manager = RequireLanceManager(context, catalog, "transactional DDL");
  manager.RecordDdlDropIndex(context, catalog, store, table_id, index_id, index_version);
}

void LanceMarkIndexMetadataChanged(ClientContext& context, Catalog& catalog) {
  auto* manager = TryTransactionManager<LanceTransactionManager>(context, catalog);
  if (manager == nullptr) {
    return;
  }
  manager->MarkIndexMetadataChanged(context, catalog);
}
void LanceRecordDdlCreatedTable(ClientContext& context, const string& catalog_name,
                                const string& schema_name, const string& table_name,
                                const string& location, const string& path,
                                int64_t dataset_version) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
  EntryLookupInfo const lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(Identifier(schema_name)));
  auto schema_entry = catalog.GetSchema(context, lookup, OnEntryNotFound::RETURN_NULL);
  auto* lance_schema = schema_entry ? dynamic_cast<LanceSchemaEntry*>(schema_entry.get()) : nullptr;
  if (lance_schema == nullptr || !lance_schema->IsRegistryBacked() ||
      lance_schema->RegistryCatalog() == nullptr) {
    throw InternalException("CTAS requires a registry-backed Lance catalog");
  }
  auto& registry = *lance_schema->RegistryCatalog();
  hyleon::metadata::SchemaInfo schema;
  if (!LanceRegistryFindSchema(registry, schema_name, schema)) {
    throw CatalogException(R"(Schema "%s" is not registered in catalog "%s")", schema_name,
                           catalog_name);
  }
  auto& store = *registry.store;
  const auto display_path = LanceResolveRegistryLocation(registry.location, location);
  const auto table_id = LanceRecordDdlCreateTable(context, catalog, store, schema.id, table_name,
                                                  location, path, display_path, dataset_version);
  const LanceResolvedStorageOptions resolved(context, path);
  const string& open_path = resolved.OpenPath();
  const vector<string>& option_keys = resolved.Keys();
  const vector<string>& option_values = resolved.Values();
  auto dataset = LanceOpenResolvedDataset(context, open_path, option_keys, option_values);
  if (!dataset) {
    throw IOException("Failed to reopen the CTAS dataset" + LanceFormatErrorSuffix());
  }
  CreateTableInfo info(*schema_entry, Identifier(table_name));
  info.internal = true;
  info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
  vector<string> coerced;
  LancePopulateColumnsFromDataset(context, dataset.Handle(), info.columns, &info.constraints,
                                  &coerced);
  auto entry = make_uniq<LanceTableEntry>(catalog, *schema_entry, info, open_path);
  entry->SetDisplayUri(LanceResolveRegistryLocation(registry.location, location));
  entry->SetPartitionMetadata(&store, table_id);
  entry->SetRegistryMetadata(&store, table_id);
  entry->SetCoercedColumnNames(std::move(coerced));
  LanceApplyTableCommentMetadata(dataset.Handle(), *entry);
  auto transaction = CatalogTransaction(catalog, context);
  auto* entry_ptr = entry.get();
  LogicalDependencyList const dependencies;
  if (!lance_schema->GetCatalogSet(CatalogType::TABLE_ENTRY)
           .CreateEntry(transaction, Identifier(table_name), std::move(entry), dependencies)) {
    throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY, Identifier(table_name));
  }
  RecordPendingEntry<PendingCatalogCreate>(
      TransactionId(context, catalog), {lance_schema->RegistrySchemaId(), table_name, entry_ptr});
}

namespace hyleon_testing {

LanceRestNamespaceCreatedTable LanceCreateRestNamespaceTableSeam(
    const LanceRestNamespaceCreateInput& input,
    const std::function<bool(const string&, LanceNamespaceTableDescription&)>& create) {
  LanceRestNamespaceConfig ns;
  ns.namespace_id = input.namespace_id;
  ns.endpoint_options.delimiter = input.delimiter;
  auto created = CreateRestNamespaceTable(ns, input.leaf_id, input.table_id, create);
  LanceRestNamespaceCreatedTable result;
  result.table_id = std::move(created.table_id);
  result.location = std::move(created.description.location);
  result.option_keys = std::move(created.description.option_keys);
  result.option_values = std::move(created.description.option_values);
  return result;
}

}
bool CleanupLanceVersions(ClientContext& context, const string& path,
                          const vector<uint64_t>& versions, int64_t* out_latest_version) {
  if (versions.empty()) {
    return true;
  }
  const LanceResolvedStorageOptions resolved(context, path);
  const string& open_path = resolved.OpenPath();
  const vector<string>& option_keys = resolved.Keys();
  const vector<string>& option_values = resolved.Values();
  auto dataset = LanceOpenResolvedDataset(context, open_path, option_keys, option_values);
  if (!dataset) {
    return false;
  }
  if (out_latest_version != nullptr) {
    *out_latest_version = lance_dataset_version(dataset.Handle());
  }
  string options = R"({"older_than_seconds":0,"delete_unverified":true,)"
                   R"("error_if_tagged_old_versions":false,"versions":[)";
  for (idx_t index = 0; index < versions.size(); index++) {
    if (index > 0) {
      options += ",";
    }
    options += to_string(versions[index]);
  }
  options += "]}";
  char* metrics = nullptr;
  auto rc =
      lance_dataset_cleanup_old_versions_with_options(dataset.Handle(), options.c_str(), &metrics);
  LanceFreeFfiString(metrics);
  return rc == 0;
}

namespace {

int64_t TransactionOptionSeconds(ClientContext& context, const char* option) {
  return physical_ai::ReadOptionInteger(context, HYLEON_METADATA_OPTIONS(), option);
}

bool HasUncompactedMemWal(const vector<hyleon::metadata::VisibleVersionRow>& history) {
  bool uncompacted = false;
  for (const auto& row : history) {
    uncompacted = !row.memwal_ranges.empty();
  }
  return uncompacted;
}

int64_t OldestUncompactedMemWalCommit(const vector<hyleon::metadata::VisibleVersionRow>& history) {
  int64_t oldest = 0;
  for (const auto& row : history) {
    if (row.memwal_ranges.empty()) {
      oldest = 0;
    } else if (oldest == 0) {
      oldest = row.commit_tsn;
    }
  }
  return oldest;
}

void RemoveCompactedMemWalSstables(ClientContext& context, const string& path,
                                   const string& artifacts) {
  if (path.empty() || artifacts.empty()) {
    return;
  }
  const LanceResolvedStorageOptions resolved(context, path);
  const string& open_path = resolved.OpenPath();
  const vector<string>& option_keys = resolved.Keys();
  const vector<string>& option_values = resolved.Values();
  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  const auto rc = lance_mem_wal_remove_compacted_sstables(
      open_path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count(),
      nullptr, artifacts.c_str());
  if (rc < 0) {
    throw IOException("Failed to clean up compacted MemWAL sstables for '" + path + "'" +
                      LanceFormatErrorSuffix());
  }
}

bool CompactMemWalForGc(ClientContext& context, hyleon::metadata::MetadataStore& store,
                        const hyleon::metadata::GcTask& task) {
  if (task.path.empty()) {
    return true;
  }
  const int64_t snapshot_tsn = store.CurrentCommitTsn();
  int64_t base_version = 0;
  if (!store.VisibleDatasetVersion(task.table_id, snapshot_tsn, base_version) ||
      base_version <= 0) {
    return true;
  }
  const string txid = NewHyleonId("gc-compact");
  hyleon::metadata::TransactionParticipant participant{
      task.table_id, base_version, base_version, task.path, false, "", "base_write"};
  store.PrepareTableWrite(txid, snapshot_tsn, participant);
  try {
    const LanceResolvedStorageOptions resolved(context, task.path);
    const string& open_path = resolved.OpenPath();
    vector<string> option_keys = resolved.Keys();
    vector<string> option_values = resolved.Values();
    vector<string> visible_txids;
    store.VisibleMemWalTransactions(task.table_id, snapshot_tsn, visible_txids);
    vector<string> visible_ranges;
    store.VisibleMemWalRanges(task.table_id, snapshot_tsn, visible_ranges);
    string visible_ranges_text;
    for (const auto& entry : visible_ranges) {
      if (entry.empty()) {
        continue;
      }
      if (!visible_ranges_text.empty()) {
        visible_ranges_text += "~";
      }
      visible_ranges_text += entry;
    }
    option_keys.push_back(LANCE_INTERNAL_MEMWAL_VISIBLE_OPTION);
    option_values.push_back(physical_ai::JsonQuotedArray(visible_txids));
    option_keys.push_back(LANCE_INTERNAL_MEMWAL_VISIBLE_RANGES_OPTION);
    option_values.push_back(std::move(visible_ranges_text));
    auto dataset = LanceOpenResolvedDatasetAtVersion(
        context, open_path, static_cast<uint64_t>(base_version), option_keys, option_values);
    if (!dataset) {
      throw IOException("Failed to open Lance dataset for MemWAL GC compaction: " + task.path +
                        LanceFormatErrorSuffix());
    }
    const string options =
        R"({"mem_wal_compaction":true,"index_maintenance":false,"retain_mem_wal_sstables":true,"require_full_mem_wal_visibility":true})";
    char* metrics = nullptr;
    const auto rc =
        lance_dataset_optimize_with_options(dataset.Handle(), options.c_str(), &metrics);
    LanceFreeFfiString(metrics);
    if (rc != 0) {
      throw IOException("Failed to compact MemWAL for GC: " + task.path + LanceFormatErrorSuffix());
    }
    const int64_t new_version = LanceDatasetLatestVersion(context, task.path);
    if (new_version <= base_version) {
      store.AbortPreparedTransaction(txid);
      return true;
    }
    store.UpdateTableWriteVersion(txid, task.table_id, new_version);
    participant.new_version = new_version;
    participant.maintenance_compaction = true;
    participant.maintenance_cutoff_tsn = snapshot_tsn;
    store.CommitPreparedTransaction(txid, {participant}, {});
    LanceInvalidateDatasetCacheForPath(context, task.path);
    return true;
  } catch (...) {
    HyleonRunIgnoringExceptions([&] { store.AbortPreparedTransaction(txid); });
    throw;
  }
}

}
void LanceRunTransactionGc(ClientContext& context, hyleon::metadata::MetadataStore& store) {
  const auto now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
  const string owner_id = NewHyleonId("maintenance");
  const int64_t retention_seconds = std::max<int64_t>(
      0, TransactionOptionSeconds(context, HYLEON_TRANSACTION_OPTION_SNAPSHOT_RETENTION_SECONDS));
  const int64_t claim_seconds = std::max<int64_t>(
      1, TransactionOptionSeconds(context, HYLEON_TRANSACTION_OPTION_GC_TASK_CLAIM_SECONDS));
  const int64_t transaction_timeout = std::max<int64_t>(
      1, TransactionOptionSeconds(context, HYLEON_TRANSACTION_OPTION_TIMEOUT_SECONDS));
  try {
    vector<string> stale_transactions;
    store.ListStaleTransactions(now_epoch - transaction_timeout, stale_transactions);
    for (const auto& txid : stale_transactions) {
      try {
        store.AbortPreparedTransaction(txid);
      } catch (...) {
        continue;
      }
    }
    const int64_t watermark = store.GcWatermark(retention_seconds);
    vector<pair<int64_t, string>> ledger_tables;
    store.ListLedgerTablePaths(ledger_tables);
    for (const auto& entry : ledger_tables) {
      vector<hyleon::metadata::VisibleVersionRow> history;
      store.ListVisibleVersionHistory(entry.first, history);
      int64_t floor_version = 0;
      for (const auto& row : history) {
        if (row.commit_tsn <= watermark && row.dataset_version > floor_version) {
          floor_version = row.dataset_version;
        }
      }
      set<int64_t> seen_versions;
      for (const auto& row : history) {
        if (row.commit_tsn > 0 && row.dataset_version > 0 && row.dataset_version < floor_version &&
            seen_versions.insert(row.dataset_version).second) {
          store.RecordGcTask("version", entry.first, row.path.empty() ? entry.second : row.path,
                             row.dataset_version, "");
        }
      }
      const int64_t oldest_uncompacted = OldestUncompactedMemWalCommit(history);
      if (oldest_uncompacted > 0 && retention_seconds > 0) {
        const int64_t horizon_seconds =
            std::max<int64_t>(1, std::min<int64_t>(300, retention_seconds / 4));
        int64_t horizon_tsn = 0;
        store.SnapshotAtTime(now_epoch - horizon_seconds, horizon_tsn);
        if (oldest_uncompacted <= horizon_tsn) {
          store.RecordGcTask("memwal_compact", entry.first, entry.second, 0, "");
        }
      }
      int64_t compaction_commit = 0;
      int64_t compaction_cutoff = 0;
      for (const auto& row : history) {
        if (row.commit_tsn <= watermark && row.base_publication_kind == "maintenance" &&
            row.commit_tsn > compaction_commit) {
          compaction_commit = row.commit_tsn;
          compaction_cutoff = row.maintenance_cutoff_tsn;
        }
      }
      if (compaction_commit > 0) {
        const int64_t cutoff = compaction_cutoff > 0 ? compaction_cutoff : compaction_commit - 1;
        for (const auto& row : history) {
          if (row.commit_tsn <= cutoff && !row.memwal_ranges.empty()) {
            store.RecordGcTask("memwal_sstable", entry.first,
                               row.path.empty() ? entry.second : row.path, row.commit_tsn,
                               row.memwal_ranges);
          }
        }
        store.DeleteVisibilityThrough(entry.first, cutoff, true);
      } else {
        int64_t floor_commit = 0;
        for (const auto& row : history) {
          if (row.commit_tsn <= watermark && row.commit_tsn > floor_commit) {
            floor_commit = row.commit_tsn;
          }
        }
        if (floor_commit > 0) {
          store.DeleteVisibilityBefore(entry.first, floor_commit, false);
        }
      }
    }
    for (int processed = 0; processed < 64; processed++) {
      vector<hyleon::metadata::GcTask> tasks;
      store.ClaimGcTasks(owner_id, 1, claim_seconds, tasks);
      if (tasks.empty()) {
        break;
      }
      const auto& task = tasks.front();
      bool task_failed = false;
      auto fail_task = [&]() {
        store.FailGcTask(task.task_id, owner_id);
        task_failed = true;
      };
      try {
        if (task.kind == "version") {
          int64_t latest_version = 0;
          const int64_t current_version = LanceDatasetLatestVersion(context, task.path);
          int64_t visible_version = 0;
          const bool has_visible =
              store.VisibleDatasetVersion(task.table_id, store.CurrentCommitTsn(), visible_version);
          if (current_version > 0 && has_visible && visible_version > 0 &&
              visible_version < current_version && task.dataset_version >= current_version) {
            const LanceResolvedStorageOptions resolved(context, task.path);
            const string& open_path = resolved.OpenPath();
            const vector<string>& option_keys = resolved.Keys();
            const vector<string>& option_values = resolved.Values();
            RestoreLanceDatasetVersion(open_path, option_keys, option_values, visible_version);
            store.DeleteGcTask(task.task_id, owner_id);
            continue;
          }
          if (current_version > 0 && task.dataset_version >= current_version) {
            store.DeleteGcTask(task.task_id, owner_id);
            continue;
          }
          if (!CleanupLanceVersions(context, task.path,
                                    {static_cast<uint64_t>(task.dataset_version)},
                                    &latest_version)) {
            fail_task();
          } else {
            store.DeleteGcTask(task.task_id, owner_id);
          }
        } else if (task.kind == "dataset_path") {
          RemoveLanceDatasetAt(context, task.path);
          store.DeleteGcTask(task.task_id, owner_id);
        } else if (task.kind.starts_with("memwal_tx:")) {
          const auto txid = task.kind.substr(string("memwal_tx:").size());
          vector<pair<string, string>> artifacts;
          store.ListTransactionMemWalArtifacts(txid, artifacts);
          for (const auto& artifact : artifacts) {
            RemoveLanceMemWalSstables(context, artifact.first, artifact.second);
          }
          store.DeleteGcTask(task.task_id, owner_id);
        } else if (task.kind == "memwal_compact") {
          vector<hyleon::metadata::VisibleVersionRow> history;
          store.ListVisibleVersionHistory(task.table_id, history);
          if (!HasUncompactedMemWal(history) || CompactMemWalForGc(context, store, task)) {
            store.DeleteGcTask(task.task_id, owner_id);
          } else {
            fail_task();
          }
        } else if (task.kind == "memwal_sstable") {
          RemoveCompactedMemWalSstables(context, task.path, task.payload);
          store.DeleteGcTask(task.task_id, owner_id);
        } else {
          fail_task();
        }
      } catch (...) {
        HyleonRunIgnoringExceptions([&] { fail_task(); });
      }
      if (task_failed) {
        break;
      }
    }
  } catch (...) {
    return;
  }
}

void DropLanceMaterializedTableEntry(ClientContext& context, const std::string& catalog_name,
                                     const std::string& schema_name,
                                     const std::string& table_name) {
  DropMaterializedTableEntry(context, {catalog_name, schema_name, table_name});
  auto& catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
  EntryLookupInfo const lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(Identifier(schema_name)));
  auto schema_entry = catalog.GetSchema(context, lookup, OnEntryNotFound::RETURN_NULL);
  if (schema_entry) {
    if (auto* lance_schema = dynamic_cast<LanceSchemaEntry*>(schema_entry.get())) {
      lance_schema->InvalidateSnapshotEntries();
    }
  }
}

void DropLanceMaterializedSchemaEntry(ClientContext& context, const std::string& catalog_name,
                                      const std::string& schema_name) {
  auto& catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
  auto* duck_catalog = dynamic_cast<DuckCatalog*>(&catalog);
  if (duck_catalog == nullptr) {
    return;
  }
  auto& set = duck_catalog->GetSchemaCatalogSet();
  auto transaction = CatalogTransaction(catalog.GetDatabase(), SYSTEM_TRANSACTION_TIMESTAMP,
                                        VisibilityBound::IncludingUncommitted());
  auto existing = set.GetEntry(transaction, Identifier(schema_name));
  if (existing) {
    DropMaterializedEntry(set, transaction, Identifier(schema_name), false, true, existing);
  }
}

}
