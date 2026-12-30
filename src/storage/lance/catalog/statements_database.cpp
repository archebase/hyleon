#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/index/column_stats.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/transaction/writer_sink.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/enums/access_mode.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/peg/ast/column_elements.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/storage_extension.hpp"

#include "duckdb/hyleon/auth/access_control.hpp"

#include "duckdb/hyleon/extension/parser_extension_plan.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::index {}
using namespace duckdb::hyleon::storage::lance::index;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::storage::lance::transaction {}
using namespace duckdb::hyleon::storage::lance::transaction;
namespace duckdb::hyleon::auth {}
using namespace duckdb::hyleon::auth;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "statements_internal.hpp"

namespace duckdb::hyleon::storage::lance::catalog {

struct HyleonCreateDatabaseBindData final : public TableFunctionData {
  string name;
  string uri;
  bool read_only = false;
  bool if_not_exists = false;
  string endpoint;
};

void EnsureStorageLocationIsUnclaimed(::hyleon::metadata::MetadataStore& store,
                                      const string& location) {
  if (location.empty()) {
    return;
  }
  for (auto& registered : store.ListCatalogs()) {
    if (registered.ReadOnly()) {
      continue;
    }
    if (LanceStorageLocationsEqual(location, registered.location) ||
        LanceStorageLocationContains(registered.location, location)) {
      throw CatalogException(R"(The storage location "%s" already belongs to database "%s")",
                             location, registered.name);
    }
  }
}

LanceRegistryCatalog RegistryCatalogOf(ClientContext& context,
                                       const ::hyleon::metadata::CatalogInfo& info) {
  return LanceRegistryCatalogOf(info, &GetMetadataStore(context));
}

std::vector<::hyleon::metadata::SchemaInfo> AllSchemasOf(::hyleon::metadata::MetadataStore& store,
                                                         int64_t catalog_id) {
  auto schemas = store.ListSchemas(catalog_id);
  auto dropped = store.ListDroppedSchemas(catalog_id);
  schemas.insert(schemas.end(), dropped.begin(), dropped.end());
  return schemas;
}

std::vector<SubtreeTableRow> CatalogTableRows(::hyleon::metadata::MetadataStore& store,
                                              int64_t catalog_id) {
  std::vector<SubtreeTableRow> rows;
  for (auto& schema : AllSchemasOf(store, catalog_id)) {
    for (auto& table : store.ListTables(schema.id)) {
      rows.push_back({table, schema.name, schema.location});
    }
    for (auto& table : store.ListDroppedTables(schema.id)) {
      rows.push_back({table, schema.name, schema.location});
    }
  }
  return rows;
}

string SubtreeDatasetPath(const string& catalog_location, const SubtreeTableRow& row) {
  return LanceResolveRegistryLocation(catalog_location, row.table.location);
}

void EnsurePurgeDatasetsAreNotRoots(::hyleon::metadata::MetadataStore& store,
                                    const string& catalog_location,
                                    const std::vector<SubtreeTableRow>& rows,
                                    const string& object_phrase, const string& object_name) {
  vector<string> roots;
  for (auto& catalog : store.ListAllCatalogs()) {
    const auto candidate = NormalizeLanceStorageLocation(catalog.location);
    if (!candidate.empty()) {
      roots.push_back(candidate);
    }
  }
  const auto root = NormalizeLanceStorageLocation(catalog_location);
  for (const auto& row : rows) {
    const auto path = NormalizeLanceStorageLocation(SubtreeDatasetPath(catalog_location, row));
    if (path.empty()) {
      continue;
    }
    const auto schema_root = NormalizeLanceStorageLocation(
        LanceResolveRegistryLocation(catalog_location, row.schema_location));
    if (LanceStorageLocationsEqual(root, path) || LanceStorageLocationsEqual(schema_root, path)) {
      throw CatalogException(
          "Cannot purge %s \"%s\": table \"%s.%s\" records \"%s\", which is a database or "
          "schema root rather than a dataset",
          object_phrase, object_name, row.schema_name, row.table.name, path);
    }
    const bool covers_root = std::any_of(roots.begin(), roots.end(),
                                         [&](const string& candidate) {
                                           return LanceStorageLocationsEqual(candidate, path) ||
                                                  LanceStorageLocationContains(path, candidate);
                                         }) ||
                             LanceStorageLocationContains(path, schema_root);
    if (covers_root) {
      throw CatalogException(
          "Cannot purge %s \"%s\": table \"%s.%s\" records \"%s\", which holds a database or "
          "schema root rather than a dataset",
          object_phrase, object_name, row.schema_name, row.table.name, path);
    }
  }
}

std::set<int64_t> EnsureOtherObjectsDoNotNameDatasets(
    ::hyleon::metadata::MetadataStore& store, const std::string& object_phrase,
    const std::string& object_name, const std::string& catalog_location,
    const std::vector<SubtreeTableRow>& target_rows) {
  std::set<int64_t> target_ids;
  std::set<std::string> target_paths;
  for (const auto& row : target_rows) {
    target_ids.insert(row.table.id);
    target_paths.insert(NormalizeLanceStorageLocation(SubtreeDatasetPath(catalog_location, row)));
  }
  if (target_paths.empty()) {
    return target_ids;
  }
  for (auto& catalog : store.ListAllCatalogs()) {
    for (auto& schema : AllSchemasOf(store, catalog.id)) {
      auto check = [&](const ::hyleon::metadata::TableInfo& table) {
        if (target_ids.contains(table.id)) {
          return;
        }
        const auto path = NormalizeLanceStorageLocation(
            LanceResolveRegistryLocation(catalog.location, table.location));
        if (!target_paths.contains(path)) {
          return;
        }
        throw CatalogException(
            "Cannot purge %s \"%s\": table \"%s.%s.%s\" still records the dataset at \"%s\", "
            "so the dataset is that table's data",
            object_phrase, object_name, catalog.name, schema.name, table.name, path);
      };
      for (auto& table : store.ListTables(schema.id)) {
        check(table);
      }
      for (auto& table : store.ListDroppedTables(schema.id)) {
        check(table);
      }
    }
  }
  return target_ids;
}

std::set<std::string> DatasetPathsOutside(::hyleon::metadata::MetadataStore& store,
                                          const std::set<int64_t>& target_ids) {
  std::set<std::string> paths;
  auto add = [&](const string& catalog_location, const ::hyleon::metadata::TableInfo& table) {
    if (target_ids.contains(table.id)) {
      return;
    }
    const auto path = NormalizeLanceStorageLocation(
        LanceResolveRegistryLocation(catalog_location, table.location));
    if (!path.empty()) {
      paths.insert(path);
    }
  };
  for (auto& catalog : store.ListAllCatalogs()) {
    for (auto& schema : AllSchemasOf(store, catalog.id)) {
      for (auto& table : store.ListTables(schema.id)) {
        add(catalog.location, table);
      }
      for (auto& table : store.ListDroppedTables(schema.id)) {
        add(catalog.location, table);
      }
    }
  }
  return paths;
}

void EnsureSubtreeDatasetsReadable(ClientContext& context, const string& catalog_location,
                                   const std::vector<SubtreeTableRow>& rows,
                                   const string& object_phrase, const string& object_name) {
  for (const auto& row : rows) {
    const auto path = SubtreeDatasetPath(catalog_location, row);
    if (path.empty()) {
      continue;
    }
    if (LanceRegistryDatasetReadable(context, path)) {
      continue;
    }
    throw CatalogException(
        "Cannot restore %s \"%s\": the dataset of table \"%s.%s\" at \"%s\" can no longer "
        "be opened, so the table would come back without its data. Nothing was restored and the "
        "name stays dropped%s",
        object_phrase, object_name, row.schema_name, row.table.name, path,
        LanceSuccessText("", LanceErrorText(LanceConsumeLastError())));
  }
}

void EnsureNotPartiallyPurged(const string& purge_started_at, const string& object_phrase,
                              const string& object_name, const string& purge_statement) {
  if (purge_started_at.empty()) {
    return;
  }
  throw CatalogException(
      "Cannot restore %s \"%s\": its purge started and did not finish, so what is left behind "
      "is not the state the drop kept. Run %s to finish the purge; a partially purged object "
      "cannot be restored",
      object_phrase, object_name, purge_statement);
}

bool DatasetPathExists(ClientContext& context, const string& path) {
  if (path.empty()) {
    return false;
  }
  if (!::hyleon::common::text::UriHasScheme(path)) {
    std::error_code error;
    return std::filesystem::exists(path, error);
  }
  return LanceStorageLocationFileExists(context, path);
}

void RemoveSubtreeDatasets(ClientContext& context, const string& catalog_location,
                           const std::vector<SubtreeTableRow>& rows) {
  for (const auto& row : rows) {
    const auto path = SubtreeDatasetPath(catalog_location, row);
    if (path.empty()) {
      continue;
    }
    LanceInvalidateDatasetCacheForPath(context, path);
    LanceInvalidateColumnStatsForPath(path);
    if (!DatasetPathExists(context, path)) {
      continue;
    }
    RegisterLanceLocationCredentials(context, path);
    RemoveLanceDatasetAt(context, path);
  }
}

void AttachRegisteredCatalog(ClientContext& context,
                             const ::hyleon::metadata::CatalogInfo& catalog) {
  auto& manager = DatabaseManager::Get(context);
  if (manager.GetDatabase(Identifier(catalog.name))) {
    return;
  }
  AttachInfo info;
  info.name = Identifier(catalog.name);
  info.path = catalog.location;
  if (catalog.storage == ::hyleon::metadata::CatalogStorage::Remote) {
    info.options["endpoint"] = Value(catalog.endpoint);
  }
  info.options["lance_read_only"] = Value::BOOLEAN(catalog.ReadOnly());
  info.options["hyleon_catalog_id"] = Value::BIGINT(catalog.id);

  AttachOptions options(info.options, DBConfig::GetConfig(context).options.access_mode);
  options.db_type = "lance";
  options.original_path = catalog.location;
  options.access_mode = AccessMode::READ_WRITE;
  manager.AttachDatabase(context, info, options);
}

unique_ptr<FunctionData> HyleonCreateDatabaseBind([[maybe_unused]] ClientContext& context,
                                                  TableFunctionBindInput& input,
                                                  vector<LogicalType>& return_types,
                                                  vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonCreateDatabaseBindData>();
  bind_data->name = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->uri = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->read_only = duckdb::hyleon::extension::ArgumentBool(input, 2, "bind");
  bind_data->if_not_exists = duckdb::hyleon::extension::ArgumentBool(input, 3, "bind");
  bind_data->endpoint = duckdb::hyleon::extension::ArgumentString(input, 4, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

bool PrepareCreateDatabaseLocation(const HyleonCreateDatabaseBindData& bind, const string& uri,
                                   bool remote) {
  if (remote || ::hyleon::common::text::UriHasScheme(uri)) {
    return false;
  }
  std::error_code error;
  if (bind.read_only) {
    if (!std::filesystem::is_directory(uri, error)) {
      throw IOException("The storage location %s of read only database \"%s\" does not exist", uri,
                        bind.name);
    }
    return false;
  }
  const bool existed = std::filesystem::is_directory(uri, error);
  std::filesystem::create_directories(uri, error);
  if (error) {
    throw IOException("Cannot create the storage location %s: %s", uri, error.message());
  }
  return !existed;
}

void AttachExistingDatabase(ClientContext& context, const HyleonCreateDatabaseBindData& bind,
                            const ::hyleon::metadata::CatalogInfo& catalog, const string& uri) {
  if (!bind.if_not_exists) {
    throw CatalogException("Database \"%s\" already exists", bind.name);
  }
  if (!LanceStorageLocationsEqual(catalog.location, uri) || catalog.ReadOnly() != bind.read_only) {
    throw CatalogException(
        R"(Database "%s" already exists at "%s"%s: IF NOT EXISTS keeps the registration that is already there and never moves it)",
        bind.name, catalog.location, catalog.ReadOnly() ? " (read only)" : "");
  }
  AttachRegisteredCatalog(context, catalog);
}

::hyleon::metadata::CatalogStorage StorageOf(bool remote) {
  return remote ? ::hyleon::metadata::CatalogStorage::Remote
                : ::hyleon::metadata::CatalogStorage::Local;
}

::hyleon::metadata::CatalogOwnership OwnershipOf(const HyleonCreateDatabaseBindData& bind,
                                                 bool remote) {
  if (bind.read_only) {
    return ::hyleon::metadata::CatalogOwnership::ReadOnly;
  }
  return remote ? ::hyleon::metadata::CatalogOwnership::ReadWrite
                : ::hyleon::metadata::CatalogOwnership::Managed;
}

void CreateAndAttachDatabase(ClientContext& context, const HyleonCreateDatabaseBindData& bind,
                             const string& uri, bool remote, bool created_location,
                             ::hyleon::metadata::CatalogInfo& catalog) {
  auto& store = GetMetadataStore(context);
  const int64_t owner_id = duckdb::hyleon::auth::CurrentRoleId(context).value_or(0);
  bool claimed = false;
  bool registered_here = false;
  HyleonRunAndRethrowFatalAsFatal([&] {
    try {
      if (!bind.read_only && !remote) {
        claimed = ClaimLanceStorageLocation(context, {uri, bind.name});
      }
      ::hyleon::metadata::RequireChanged(
          store.CreateCatalog(bind.name, uri, StorageOf(remote), OwnershipOf(bind, remote),
                              bind.endpoint, catalog, owner_id),
          ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Create, "database",
                                               bind.name});
      registered_here = true;
      AttachRegisteredCatalog(context, catalog);
    } catch (...) {
      if (registered_here) {
        ::hyleon::metadata::RequireNothing(store.DropCatalog(bind.name));
      }
      if (claimed) {
        ReleaseLanceCatalogOwnership(context, uri, bind.name);
      }
      if (created_location) {
        std::error_code cleanup_error;
        std::filesystem::remove(uri, cleanup_error);
      }
      throw;
    }
  });
}

string DerivedDatabaseLocation(const string& root, const string& name) {
  return NormalizeLanceStorageLocation(::hyleon::common::text::JoinUrlPath(root, name));
}

void HyleonCreateDatabaseFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data =
      BeginCatalogStatement<HyleonCreateDatabaseBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "CREATE DATABASE");

  string requested_location = bind_data->uri;
  if (requested_location.empty()) {
    const auto root = GetDefaultStorageLocation(context);
    if (root.empty()) {
      throw InvalidInputException(
          "CREATE DATABASE %s needs a storage location: "
          "CREATE DATABASE %s LOCATION '<uri>', or set server.default_catalog_location",
          bind_data->name, bind_data->name);
    }
    if (!IsSafeLanceDatasetName(bind_data->name)) {
      ThrowUnsafeLanceNameForStatement("database", "CREATE DATABASE", bind_data->name);
    }
    requested_location = DerivedDatabaseLocation(root, bind_data->name);
  }
  const bool remote = !bind_data->endpoint.empty();
  const auto uri = remote ? requested_location : NormalizeLanceStorageLocation(requested_location);
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo catalog;
  if (store.GetCatalog(bind_data->name, catalog)) {
    AttachExistingDatabase(context, *bind_data, catalog, uri);
    return;
  }

  ::hyleon::metadata::CatalogInfo tombstone;
  if (store.GetDeletedCatalog(bind_data->name, tombstone)) {
    if (bind_data->if_not_exists) {
      output.SetChildCardinality(0);
      return;
    }
    ThrowLanceTombstoneExists("database", "still owns the datasets below the storage location",
                              bind_data->name);
  }
  if (!bind_data->read_only && !remote) {
    EnsureStorageLocationIsUnclaimed(store, uri);
  }

  const bool created_location = PrepareCreateDatabaseLocation(*bind_data, uri, remote);
  CreateAndAttachDatabase(context, *bind_data, uri, remote, created_location, catalog);
}

struct HyleonDropDatabaseBindData final : public TableFunctionData {
  string name;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonDropDatabaseBind([[maybe_unused]] ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonDropDatabaseBindData>();
  bind_data->name = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->if_exists = duckdb::hyleon::extension::ArgumentBool(input, 1, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonDropDatabaseFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonDropDatabaseBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalog(bind_data->name, catalog)) {
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException("Database \"%s\" does not exist", bind_data->name);
  }

  if (DBConfig::GetConfig(context).options.access_mode == AccessMode::READ_ONLY) {
    throw PermissionException(
        "Database \"%s\" cannot be dropped in a read only session (detach it to stop using it)",
        bind_data->name);
  }
  duckdb::hyleon::auth::RequireSuperuser(context, "DROP DATABASE");

  DatabaseManager::Get(context).DetachDatabase(context, Identifier(bind_data->name),
                                               OnEntryNotFound::RETURN_NULL);
  ::hyleon::metadata::RequireChanged(
      store.DropCatalog(bind_data->name),
      ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Drop, "database",
                                           bind_data->name});
}

struct HyleonRestoreDatabaseBindData final : public TableFunctionData {
  string name;
  string new_name;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonRestoreDatabaseBind([[maybe_unused]] ClientContext& context,
                                                   TableFunctionBindInput& input,
                                                   vector<LogicalType>& return_types,
                                                   vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonRestoreDatabaseBindData>();
  bind_data->name = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->new_name = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->if_exists = duckdb::hyleon::extension::ArgumentBool(input, 2, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonRestoreDatabaseFunc(ClientContext& context, TableFunctionInput& data,
                               DataChunk& output) {
  const auto* bind_data =
      BeginCatalogStatement<HyleonRestoreDatabaseBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  duckdb::hyleon::auth::RequireSuperuser(context, "RESTORE DATABASE");
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo dropped;
  if (!store.GetDeletedCatalog(bind_data->name, dropped)) {
    ::hyleon::metadata::CatalogInfo live;
    if (store.GetCatalog(bind_data->name, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::DATABASE_ENTRY,
                                                 Identifier(bind_data->name));
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::DATABASE_ENTRY, Identifier(bind_data->name),
                                         string());
  }
  EnsureNotPartiallyPurged(dropped.purge_started_at, "database", bind_data->name,
                           "PURGE DATABASE " + bind_data->name);
  const auto registry = RegistryCatalogOf(context, dropped);
  EnsureSubtreeDatasetsReadable(context, dropped.location, CatalogTableRows(store, dropped.id),
                                "database", bind_data->name);

  const std::optional<string> new_name =
      bind_data->new_name.empty() ? std::nullopt : std::optional<string>(bind_data->new_name);
  const auto restored_name = new_name.value_or(dropped.name);
  if (new_name.has_value() && *new_name != dropped.name) {
    ::hyleon::metadata::CatalogInfo live;
    if (store.GetCatalog(restored_name, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::DATABASE_ENTRY,
                                                 Identifier(restored_name));
    }
  }

  ::hyleon::metadata::CatalogInfo restored;
  switch (LanceRegistryRestoreCatalog(registry, bind_data->name, new_name, restored)) {
    case ::hyleon::metadata::WriteResult::Changed:
      break;
    case ::hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException::EntryAlreadyExists(CatalogType::DATABASE_ENTRY,
                                                 Identifier(restored_name));
    case ::hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::DATABASE_ENTRY, Identifier(bind_data->name),
                                           string());
    case ::hyleon::metadata::WriteResult::Unchanged:
      throw SerializationException(
          "Cannot restore database \"%s\": the row of its drop moved while this statement ran; "
          "run the statement again",
          bind_data->name);
  }
  if (restored.storage == ::hyleon::metadata::CatalogStorage::Local && !restored.ReadOnly()) {
    LanceRegistryRewriteCatalogOwner(context, restored.location, restored.name);
  }
  AttachRegisteredCatalog(context, restored);

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalRestoreDatabaseTableFunction() {
  return TableFunction("__hyleon_restore_database",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
                       HyleonRestoreDatabaseFunc, HyleonRestoreDatabaseBind,
                       HyleonCatalogStatementInit);
}

struct HyleonPurgeDatabaseBindData final : public TableFunctionData {
  string name;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonPurgeDatabaseBind([[maybe_unused]] ClientContext& context,
                                                 TableFunctionBindInput& input,
                                                 vector<LogicalType>& return_types,
                                                 vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonPurgeDatabaseBindData>();
  bind_data->name = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->if_exists = duckdb::hyleon::extension::ArgumentBool(input, 1, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonPurgeDatabaseFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonPurgeDatabaseBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  duckdb::hyleon::auth::RequireSuperuser(context, "PURGE DATABASE");
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo dropped;
  if (!store.GetDeletedCatalog(bind_data->name, dropped)) {
    ::hyleon::metadata::CatalogInfo live;
    if (store.GetCatalog(bind_data->name, live)) {
      throw CatalogException(
          "Cannot purge database \"%s\": it is a live database. DROP DATABASE records the "
          "tombstone a purge ends, and only what a drop left behind is a purge's to delete",
          bind_data->name);
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::DATABASE_ENTRY, Identifier(bind_data->name),
                                         string());
  }

  const auto registry = RegistryCatalogOf(context, dropped);
  if (dropped.storage == ::hyleon::metadata::CatalogStorage::Local && !dropped.ReadOnly()) {
    const auto location = NormalizeLanceStorageLocation(dropped.location);
    string recorded_owner;
    if (TryReadLanceCatalogOwner(context, location, recorded_owner)) {
      if (!::hyleon::common::text::EqualFold(recorded_owner, dropped.name)) {
        throw CatalogException(
            "Cannot purge database \"%s\": the storage location \"%s\" records database "
            "\"%s\" as its owner, so what is below it may be that database's data",
            bind_data->name, location, recorded_owner);
      }
    } else if (LanceStorageLocationHoldsEntries(context, location)) {
      throw CatalogException(
          "Cannot purge database \"%s\": the storage location \"%s\" holds data but carries "
          "no ownership record, so the datasets below it cannot be attributed to this database. "
          "Write the name of this database into %s/%s to let the purge delete them",
          bind_data->name, location, location, kLanceCatalogOwnerFile);
    }
  }
  const auto rows = CatalogTableRows(store, dropped.id);
  EnsurePurgeDatasetsAreNotRoots(store, dropped.location, rows, "database", bind_data->name);
  const auto target_ids = EnsureOtherObjectsDoNotNameDatasets(store, "database", bind_data->name,
                                                              dropped.location, rows);
  switch (LanceRegistryBeginPurgeCatalog(registry, bind_data->name)) {
    case ::hyleon::metadata::WriteResult::Changed:
    case ::hyleon::metadata::WriteResult::Unchanged:
      break;
    case ::hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException(
          "Cannot purge database \"%s\": a live database holds the name, so the tombstone this "
          "purge ends is gone",
          bind_data->name);
    case ::hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::DATABASE_ENTRY, Identifier(bind_data->name),
                                           string());
  }
  if (dropped.storage == ::hyleon::metadata::CatalogStorage::Local && !dropped.ReadOnly()) {
    RemoveSubtreeDatasets(context, dropped.location, rows);
    RemoveLanceCatalogDatasets(context, {dropped.location, dropped.name},
                               DatasetPathsOutside(store, target_ids));
  }
  ::hyleon::metadata::RequireChanged(
      LanceRegistryPurgeCatalog(registry, bind_data->name),
      ::hyleon::metadata::WriteExpectation{::hyleon::metadata::WriteOp::Purge, "database",
                                           bind_data->name});

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalPurgeDatabaseTableFunction() {
  return TableFunction("__hyleon_purge_database", {LogicalType::VARCHAR, LogicalType::BOOLEAN},
                       HyleonPurgeDatabaseFunc, HyleonPurgeDatabaseBind,
                       HyleonCatalogStatementInit);
}

TableFunction HyleonInternalCreateDatabaseTableFunction() {
  return TableFunction("__hyleon_create_database",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN,
                        LogicalType::BOOLEAN, LogicalType::VARCHAR},
                       HyleonCreateDatabaseFunc, HyleonCreateDatabaseBind,
                       HyleonCatalogStatementInit);
}

TableFunction HyleonInternalDropDatabaseTableFunction() {
  return TableFunction("__hyleon_drop_database", {LogicalType::VARCHAR, LogicalType::BOOLEAN},
                       HyleonDropDatabaseFunc, HyleonDropDatabaseBind, HyleonCatalogStatementInit);
}

}  // namespace duckdb::hyleon::storage::lance::catalog
