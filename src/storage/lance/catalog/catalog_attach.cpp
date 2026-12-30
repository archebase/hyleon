#include "catalog_attach.hpp"
#include "../transaction/transaction_manager.hpp"
#include "catalog_helpers.hpp"
#include "catalog_state.hpp"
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
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/exception_format_value.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/operator/persistent/physical_batch_copy_to_file.hpp"
#include "duckdb/execution/operator/persistent/physical_copy_to_file.hpp"
#include "duckdb/execution/operator/scan/physical_empty_result.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/hyleon/auth/access_control.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/index/column_stats.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/sql/location_relative.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/delete.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge.hpp"
#include "duckdb/hyleon/storage/lance/transaction/pending_transaction_entries.hpp"
#include "duckdb/hyleon/storage/lance/transaction/update.hpp"
#include "duckdb/hyleon/storage/lance/transaction/write.hpp"
#include "duckdb/hyleon/storage/lance/transaction/writer_sink.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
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
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"
#include "lance_catalog.hpp"
#include "schema_entry.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace duckdb::hyleon::storage::lance::catalog;
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance::index;
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance::transaction;
using namespace duckdb::hyleon::auth;
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::catalog {

class LanceDirectoryDefaultGenerator : public DefaultGenerator {
public:
  LanceDirectoryDefaultGenerator(Catalog& catalog, SchemaCatalogEntry& schema,
                                 duckdb::shared_ptr<LanceDirectoryNamespaceConfig> ns)
      : DefaultGenerator(catalog), schema(schema), ns(std::move(ns)) {}

  [[nodiscard]] bool IsCapturedNames() const {
    return ns && ns->names_captured;
  }
  [[nodiscard]] bool HoldsName(const string& name) const {
    return std::ranges::any_of(ns->captured_names, [&name](const std::string& held) {
      return ::hyleon::common::text::EqualFold(held, name);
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
      dataset_uri = duckdb::hyleon::storage::JoinStoragePath(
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
                                duckdb::shared_ptr<LanceRegistryCatalog> registry,
                                int64_t schema_id)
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
    ::hyleon::metadata::TableInfo row;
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
      ::hyleon::metadata::PartitionSpecInfo spec;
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
  auto root = ::hyleon::common::text::UriHasScheme(attach_path)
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
  ::hyleon::metadata::SchemaInfo default_schema;
  if (!LanceRegistryFindSchema(registry, kLanceDefaultSchema, default_schema) &&
      !::hyleon::metadata::ChangedOrRevived(
          LanceRegistryCreateSchema(registry, kLanceDefaultSchema, string(), default_schema))) {
    throw IOException(
        "Cannot attach %s: the default schema %s could not be "
        "recorded in the metadata store",
        registry.name, kLanceDefaultSchema);
  }
  LanceRegistryAdoptExistingLayout(context, registry);
  const auto tree = LanceRegistrySnapshot(*registry.store);
  for (auto& row : LanceRegistryListSchemas(tree, registry.catalog_id)) {
    catalog.CreateRegistrySchema(context, row);
  }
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
  auto& schema = catalog->GetSchema(system_transaction, kLanceDefaultSchema);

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
}  // namespace duckdb::hyleon::storage::lance::catalog

namespace duckdb::hyleon::extension::registration {

void RegisterLanceStorage(DBConfig& config) {
  auto ext = make_uniq<StorageExtension>();
  ext->attach = ::duckdb::hyleon::storage::lance::catalog::LanceStorageAttach;
  ext->create_transaction_manager =
      ::duckdb::hyleon::storage::lance::transaction::LanceStorageTransactionManager;
  StorageExtension::Register(config, "lance", std::move(ext));
}

}  // namespace duckdb::hyleon::extension::registration

namespace duckdb::hyleon::storage::lance::catalog {

unique_ptr<DefaultGenerator> CreateLanceRegistryDefaultGenerator(
    Catalog& catalog, SchemaCatalogEntry& schema, duckdb::shared_ptr<LanceRegistryCatalog> registry,
    int64_t schema_id) {
  return make_uniq<LanceRegistryDefaultGenerator>(catalog, schema, std::move(registry), schema_id);
}

unique_ptr<DefaultGenerator> CreateLanceDirectoryDefaultGenerator(
    Catalog& catalog, SchemaCatalogEntry& schema,
    duckdb::shared_ptr<LanceDirectoryNamespaceConfig> ns) {
  return make_uniq<LanceDirectoryDefaultGenerator>(catalog, schema, std::move(ns));
}

}
