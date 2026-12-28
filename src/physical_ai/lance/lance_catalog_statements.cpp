#include "exception_runner.hpp"
#include "lance_catalog_registry.hpp"
#include "lance_column_stats.hpp"
#include "lance_common.hpp"
#include "lance_dataset_cache.hpp"
#include "lance_dataset_name.hpp"
#include "lance_index_incremental.hpp"
#include "lance_metadata_store.hpp"
#include "lance_statement_grammar.hpp"
#include "lance_table_entry.hpp"
#include "lance_writer_sink.hpp"
#include "positional_arguments.hpp"
#include "value_row_emitter.hpp"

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

#include "../auth/access_control.hpp"

#include "metadata/metadata_store.hpp"
#include "metadata/metadata_write_policy.hpp"
#include "parser_extension_plan.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/sql_quote.hpp"
#include "pgwire/uri.hpp"
#include "string_util.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace duckdb {

namespace {

unique_ptr<GlobalTableFunctionState> HyleonRegisterTableInit(ClientContext& context,
                                                             TableFunctionInitInput& input);
LanceRegistryCatalog ResolveStatementCatalog(ClientContext& context, const string& name,
                                             LanceCatalogCapability needed);
hyleon::metadata::SchemaInfo RequireRegistrySchema(const LanceRegistryCatalog& catalog,
                                                   const string& name);

enum class HyleonCatalogStmtKind : uint8_t {
  CREATE_DATABASE = 1,
  DROP_DATABASE = 2,
  CREATE_TABLE_LOCATION = 3,
  SET_TABLE_SCHEMA = 4,
  SET_TABLE_LOCATION = 5,
  SWAP_TABLES = 6,
  PURGE_TABLE = 7,
  RESTORE_TABLE = 8,
  PURGE_SCHEMA = 9,
  PURGE_DATABASE = 10,
  RESTORE_SCHEMA = 11,
  RESTORE_DATABASE = 12,
  SET_STATISTICS_RETENTION = 13,
  ADD_PARTITION = 14,
  ENABLE_MEM_WAL = 15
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
      case HyleonCatalogStmtKind::CREATE_DATABASE:
        return "CREATE DATABASE " + name;
      case HyleonCatalogStmtKind::DROP_DATABASE:
        return "DROP DATABASE " + name;
      case HyleonCatalogStmtKind::CREATE_TABLE_LOCATION:
        return "CREATE TABLE " + schema + "." + table + " LOCATION '" + location + "'";
      case HyleonCatalogStmtKind::SET_TABLE_SCHEMA:
        return "ALTER TABLE " + schema + "." + table + " SET SCHEMA " + target_schema;
      case HyleonCatalogStmtKind::SET_TABLE_LOCATION:
        return "ALTER TABLE " + schema + "." + table + " SET LOCATION '" + location + "'";
      case HyleonCatalogStmtKind::SWAP_TABLES:
        return "ALTER TABLE " + schema + "." + table + " SWAP WITH " + target_schema + "." +
               target_table;
      case HyleonCatalogStmtKind::PURGE_TABLE:
        return "PURGE TABLE " + schema + "." + table;
      case HyleonCatalogStmtKind::RESTORE_TABLE:
        return "RESTORE TABLE " + schema + "." + table +
               (new_name.empty() ? string() : " AS " + new_name);
      case HyleonCatalogStmtKind::PURGE_SCHEMA:
        return "PURGE SCHEMA " + (catalog.empty() ? string() : catalog + ".") + schema;
      case HyleonCatalogStmtKind::PURGE_DATABASE:
        return "PURGE DATABASE " + name;
      case HyleonCatalogStmtKind::RESTORE_SCHEMA:
        return "RESTORE SCHEMA " + (catalog.empty() ? string() : catalog + ".") + schema +
               (new_name.empty() ? string() : " AS " + new_name);
      case HyleonCatalogStmtKind::RESTORE_DATABASE:
        return "RESTORE DATABASE " + name + (new_name.empty() ? string() : " AS " + new_name);
      case HyleonCatalogStmtKind::SET_STATISTICS_RETENTION:
        return "ALTER TABLE " + schema + "." + table +
               " SET (statistics_retention = " + std::to_string(retention) + ")";
      case HyleonCatalogStmtKind::ADD_PARTITION:
        return "ALTER TABLE " + schema + "." + table + " ADD PARTITION " + partition_name;
      case HyleonCatalogStmtKind::ENABLE_MEM_WAL:
        return "ALTER TABLE " + schema + "." + table + " ENABLE MEM_WAL";
      default:
        return "HYLEON CATALOG";
    }
  }
};

struct HyleonCreateDatabaseBindData final : public TableFunctionData {
  string name;
  string uri;
  bool read_only = false;
  bool if_not_exists = false;
  string endpoint;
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

void EnsureStorageLocationIsUnclaimed(hyleon::metadata::MetadataStore& store,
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

struct SubtreeTableRow {
  hyleon::metadata::TableInfo table;
  string schema_name;
  string schema_location;
};

LanceRegistryCatalog RegistryCatalogOf(ClientContext& context,
                                       const hyleon::metadata::CatalogInfo& info) {
  return LanceRegistryCatalogOf(info, &GetMetadataStore(context));
}

std::vector<hyleon::metadata::SchemaInfo> AllSchemasOf(hyleon::metadata::MetadataStore& store,
                                                       int64_t catalog_id) {
  auto schemas = store.ListSchemas(catalog_id);
  auto dropped = store.ListDroppedSchemas(catalog_id);
  schemas.insert(schemas.end(), dropped.begin(), dropped.end());
  return schemas;
}

std::vector<SubtreeTableRow> CatalogTableRows(hyleon::metadata::MetadataStore& store,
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

std::vector<SubtreeTableRow> SchemaTableRows(hyleon::metadata::MetadataStore& store,
                                             int64_t schema_id, const string& schema_name,
                                             const string& schema_location) {
  std::vector<SubtreeTableRow> rows;
  for (auto& table : store.ListTables(schema_id)) {
    rows.push_back({table, schema_name, schema_location});
  }
  for (auto& table : store.ListDroppedTables(schema_id)) {
    rows.push_back({table, schema_name, schema_location});
  }
  return rows;
}

string SubtreeDatasetPath(const string& catalog_location, const SubtreeTableRow& row) {
  return LanceResolveRegistryLocation(catalog_location, row.table.location);
}

void EnsurePurgeDatasetsAreNotRoots(hyleon::metadata::MetadataStore& store,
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
    hyleon::metadata::MetadataStore& store, const std::string& object_phrase,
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
      auto check = [&](const hyleon::metadata::TableInfo& table) {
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

std::set<std::string> DatasetPathsOutside(hyleon::metadata::MetadataStore& store,
                                          const std::set<int64_t>& target_ids) {
  std::set<std::string> paths;
  auto add = [&](const string& catalog_location, const hyleon::metadata::TableInfo& table) {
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
  if (!hyleon::pgwire::UriHasScheme(path)) {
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

void AttachRegisteredCatalog(ClientContext& context, const hyleon::metadata::CatalogInfo& catalog) {
  auto& manager = DatabaseManager::Get(context);
  if (manager.GetDatabase(Identifier(catalog.name))) {
    return;
  }
  AttachInfo info;
  info.name = Identifier(catalog.name);
  info.path = catalog.location;
  if (catalog.storage == hyleon::metadata::CatalogStorage::Remote) {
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
  bind_data->name = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->uri = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->read_only = physical_ai::ArgumentBool(input, 2, "bind");
  bind_data->if_not_exists = physical_ai::ArgumentBool(input, 3, "bind");
  bind_data->endpoint = physical_ai::ArgumentString(input, 4, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

unique_ptr<GlobalTableFunctionState> HyleonCatalogStatementInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<HyleonCatalogStatementState>();
}

bool PrepareCreateDatabaseLocation(const HyleonCreateDatabaseBindData& bind, const string& uri,
                                   bool remote) {
  if (remote || hyleon::pgwire::UriHasScheme(uri)) {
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
                            const hyleon::metadata::CatalogInfo& catalog, const string& uri) {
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

hyleon::metadata::CatalogStorage StorageOf(bool remote) {
  return remote ? hyleon::metadata::CatalogStorage::Remote
                : hyleon::metadata::CatalogStorage::Local;
}

hyleon::metadata::CatalogOwnership OwnershipOf(const HyleonCreateDatabaseBindData& bind,
                                               bool remote) {
  if (bind.read_only) {
    return hyleon::metadata::CatalogOwnership::ReadOnly;
  }
  return remote ? hyleon::metadata::CatalogOwnership::ReadWrite
                : hyleon::metadata::CatalogOwnership::Managed;
}

void CreateAndAttachDatabase(ClientContext& context, const HyleonCreateDatabaseBindData& bind,
                             const string& uri, bool remote, bool created_location,
                             hyleon::metadata::CatalogInfo& catalog) {
  auto& store = GetMetadataStore(context);
  const int64_t owner_id = hyleon::auth::CurrentRoleId(context).value_or(0);
  bool claimed = false;
  bool registered_here = false;
  HyleonRunAndRethrowFatalAsFatal([&] {
    try {
      if (!bind.read_only && !remote) {
        claimed = ClaimLanceStorageLocation(context, {uri, bind.name});
      }
      hyleon::metadata::RequireChanged(
          store.CreateCatalog(bind.name, uri, StorageOf(remote), OwnershipOf(bind, remote),
                              bind.endpoint, catalog, owner_id),
          hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kCreate, "database",
                                             bind.name});
      registered_here = true;
      AttachRegisteredCatalog(context, catalog);
    } catch (...) {
      if (registered_here) {
        hyleon::metadata::RequireNothing(store.DropCatalog(bind.name));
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
  return NormalizeLanceStorageLocation(physical_ai::JoinUrlPath(root, name));
}

void HyleonCreateDatabaseFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data =
      BeginCatalogStatement<HyleonCreateDatabaseBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }
  hyleon::auth::RequireSuperuser(context, "CREATE DATABASE");

  string requested_location = bind_data->uri;
  if (requested_location.empty()) {
    const auto root = GetDefaultStorageLocation(context);
    if (root.empty()) {
      throw InvalidInputException(
          "CREATE DATABASE %s needs a storage location: "
          "CREATE DATABASE %s LOCATION '<uri>', or set server.default_storage_location",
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
  hyleon::metadata::CatalogInfo catalog;
  if (store.GetCatalog(bind_data->name, catalog)) {
    AttachExistingDatabase(context, *bind_data, catalog, uri);
    return;
  }

  hyleon::metadata::CatalogInfo tombstone;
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
  bind_data->name = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->if_exists = physical_ai::ArgumentBool(input, 1, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonDropDatabaseFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonDropDatabaseBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  auto& store = GetMetadataStore(context);
  hyleon::metadata::CatalogInfo catalog;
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
  hyleon::auth::RequireSuperuser(context, "DROP DATABASE");

  DatabaseManager::Get(context).DetachDatabase(context, Identifier(bind_data->name),
                                               OnEntryNotFound::RETURN_NULL);
  hyleon::metadata::RequireChanged(
      store.DropCatalog(bind_data->name),
      hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kDrop, "database",
                                         bind_data->name});
}

struct HyleonAddPartitionBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string partition_name;
  int64_t lower = 0;
  int64_t upper = 0;
  string location;
};

unique_ptr<FunctionData> HyleonAddPartitionBind(ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonAddPartitionBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "catalog");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "schema");
  if (bind_data->catalog.empty() && !bind_data->schema.empty()) {
    LanceRegistryCatalog probe;
    if (TryReadLanceRegistryCatalog(context, bind_data->schema, probe)) {
      bind_data->catalog = bind_data->schema;
      bind_data->schema = LANCE_DEFAULT_SCHEMA;
    }
  }
  bind_data->table = physical_ai::ArgumentString(input, 2, "table");
  bind_data->partition_name = physical_ai::ArgumentString(input, 3, "partition_name");
  if (!IsSafeLanceDatasetName(bind_data->partition_name)) {
    ThrowUnsafeLanceNameForStatement("partition", "ADD PARTITION", bind_data->partition_name);
  }
  bind_data->lower = physical_ai::ArgumentBigInt(input, 4, "lower");
  bind_data->upper = physical_ai::ArgumentBigInt(input, 5, "upper");
  bind_data->location = physical_ai::ArgumentString(input, 6, "location");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonAddPartitionFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonAddPartitionBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }
  const auto catalog =
      ResolveStatementCatalog(context, bind_data->catalog, LanceCatalogCapability::Register);
  const auto schema = RequireRegistrySchema(catalog, bind_data->schema);
  hyleon::metadata::TableInfo table;
  if (!LanceRegistryLookupTable(catalog, schema.id, bind_data->table, table)) {
    throw CatalogException("logical table '%s.%s' is not registered", bind_data->schema.c_str(),
                           bind_data->table.c_str());
  }
  hyleon::metadata::PartitionInfo partition;
  partition.table_id = table.id;
  partition.partition_name = bind_data->partition_name;
  partition.lower_bound = bind_data->lower;
  partition.upper_bound = bind_data->upper;
  partition.location = bind_data->location.empty()
                           ? table.location + "/__partitions/" + bind_data->partition_name
                           : bind_data->location;
  const auto path = LanceResolveRegistryLocation(catalog.location, partition.location);
  auto& duck_catalog = Catalog::GetCatalog(context, Identifier(catalog.name));
  auto entry = duck_catalog.GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(schema.name),
                                     Identifier(table.name), OnEntryNotFound::THROW_EXCEPTION);
  auto* lance_table = TryAsLanceTableEntry(*entry);
  if (lance_table == nullptr) {
    throw CatalogException("logical table is not a Lance table");
  }
  RequireLanceTableOwner(context, table.id, catalog.name, schema.name, bind_data->table,
                         "ALTER TABLE ... ADD PARTITION");
  vector<string> names;
  vector<LogicalType> types;
  for (const auto& column : lance_table->GetColumns().Logical()) {
    names.push_back(column.Name().GetIdentifierName());
    types.push_back(column.Type());
  }
  LanceWriterSink sink(std::move(names), std::move(types));
  sink.BuildSchema(context);
  const LanceResolvedStorageOptions resolved(context, path);
  sink.Open(context, resolved.OpenPath(), "create", resolved.Keys(), resolved.Values(),
            {nullptr, true, false}, {});
  if (sink.Finish() != 0) {
    throw IOException("failed to create hidden partition dataset" + LanceFormatErrorSuffix());
  }
  try {
    auto result = catalog.store->AddPartition(partition);
    output.data[0].SetValue(0, Value::BOOLEAN(result != hyleon::metadata::WriteResult::NotFound));
  } catch (...) {
    try {
      RemoveLanceDatasetAt(context, path);
    } catch (...) {
      DUCKDB_LOG_WARNING(context, "hyleon: failed to clean up orphan partition leaf %s", path);
    }
    throw;
  }
}

TableFunction HyleonInternalAddPartitionTableFunction() {
  return TableFunction(
      "__hyleon_add_partition_metadata",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
       LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR},
      HyleonAddPartitionFunc, HyleonAddPartitionBind, HyleonRegisterTableInit);
}

struct HyleonRegisterTableBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string location;
  string target_catalog;
  string target_schema;
  string target_table;
};

struct HyleonRegisterTableGlobalState final : public HyleonCatalogStatementState {
  [[nodiscard]] idx_t MaxThreads() const override {
    return 1;
  }
};

unique_ptr<FunctionData> HyleonRegisterTableBind([[maybe_unused]] ClientContext& context,
                                                 TableFunctionBindInput& input,
                                                 vector<LogicalType>& return_types,
                                                 vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonRegisterTableBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->table = physical_ai::ArgumentString(input, 2, "bind");
  bind_data->location = physical_ai::ArgumentString(input, 3, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

unique_ptr<GlobalTableFunctionState> HyleonRegisterTableInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<HyleonRegisterTableGlobalState>();
}

LanceRegistryCatalog RequireRegistryCatalog(ClientContext& context, const string& name,
                                            LanceCatalogCapability needed) {
  LanceRegistryCatalog catalog;
  if (!TryReadLanceRegistryCatalog(context, name, catalog)) {
    throw CatalogException(
        "Catalog \"%s\" is not registered in the metadata store: a catalog registered by CREATE "
        "DATABASE records its tables, and only there can a table be registered or restored",
        name);
  }
  const auto capabilities = LanceCapabilitiesOf(catalog);
  if (catalog.ReadOnly()) {
    throw NotImplementedException(
        "Cannot change the tables of catalog \"%s\": it is a %s catalog over somebody else's data, "
        "so "
        "nothing about it is written here",
        catalog.name, std::string(hyleon::metadata::NameOf(catalog.ownership)).c_str());
  }
  bool allowed = capabilities.can_write;
  if (needed == LanceCatalogCapability::Register) {
    allowed = capabilities.can_register;
  } else if (needed == LanceCatalogCapability::Rename) {
    allowed = capabilities.can_rename;
  }
  if (!allowed) {
    throw NotImplementedException(
        "Cannot change the tables of catalog \"%s\": it is declared storage = %s, ownership = %s, "
        "and that combination does not give this deployment the operation",
        catalog.name, std::string(hyleon::metadata::NameOf(catalog.storage)).c_str(),
        std::string(hyleon::metadata::NameOf(catalog.ownership)).c_str());
  }
  return catalog;
}

string ResolvedCatalogName(ClientContext& context, const string& name) {
  if (!name.empty()) {
    return name;
  }
  return LanceDefaultCatalogName(context);
}

LanceRegistryCatalog ResolveStatementCatalog(ClientContext& context, const string& name,
                                             LanceCatalogCapability needed) {
  return RequireRegistryCatalog(context, ResolvedCatalogName(context, name), needed);
}

LanceRegistryCatalog ResolveLifecycleCatalog(ClientContext& context, const string& name) {
  const auto resolved = ResolvedCatalogName(context, name);
  LanceRegistryCatalog catalog;
  if (!TryReadLanceRegistryCatalog(context, resolved, catalog)) {
    throw CatalogException(
        "Catalog \"%s\" is not registered in the metadata store: a lifecycle statement needs a "
        "catalog registered by CREATE DATABASE, whose objects are rows of the registry",
        resolved);
  }
  return catalog;
}

hyleon::metadata::SchemaInfo RequireRegistrySchema(const LanceRegistryCatalog& catalog,
                                                   const string& name) {
  hyleon::metadata::SchemaInfo schema;
  if (!LanceRegistryFindSchema(catalog, name, schema)) {
    throw CatalogException(R"(Schema "%s" is not registered in catalog "%s")", name, catalog.name);
  }
  return schema;
}

void HyleonRegisterTableFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonRegisterTableBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  const auto catalog =
      ResolveStatementCatalog(context, bind_data->catalog, LanceCatalogCapability::Register);

  const auto schema = RequireRegistrySchema(catalog, bind_data->schema);
  RequireLanceSchemaCreate(context, schema.id, catalog.name, schema.name,
                           "CREATE TABLE ... LOCATION");
  const int64_t owner_id = hyleon::auth::CurrentRoleId(context).value_or(0);

  const auto path = LanceResolveRegistryLocation(catalog.location, bind_data->location);
  const LanceDatasetHandle dataset = LanceOpenPathDataset(context, path);
  if (!dataset) {
    throw IOException(
        "Cannot register %s as a table: it is not a Lance dataset this session can "
        "open" +
            LanceFormatErrorSuffix(),
        path);
  }

  hyleon::metadata::TableInfo existing;
  if (LanceRegistryLookupTable(catalog, schema.id, bind_data->table, existing)) {
    throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                               Identifier(bind_data->table));
  }
  hyleon::metadata::TableInfo tombstone;
  if (LanceRegistryLookupDroppedTable(catalog, schema.id, bind_data->table, tombstone)) {
    ThrowLanceTombstoneExists("table", "records the dataset at \"" + tombstone.location + "\"",
                              bind_data->table);
  }

  hyleon::metadata::TableInfo row;
  hyleon::metadata::RequireChanged(
      LanceRegistryCreateTable(catalog, schema.id, bind_data->table,
                               LanceRelativizeRegistryLocation(catalog.location, path), row,
                               owner_id),
      hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kCreate, "table",
                                         bind_data->table});
  const int64_t dataset_version = LanceDatasetLatestVersion(context, path);
  catalog.store->RecordDatasetBaseline(row.id, dataset_version, path);
  LanceSyncTableIndexMetadataRow(context, row, dataset.Handle());
  InvalidateTableDefaultsAfterWrite(context, {catalog.name, schema.name, bind_data->table});
}

struct HyleonRestoreTableBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string new_name;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonRestoreTableBind([[maybe_unused]] ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonRestoreTableBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->table = physical_ai::ArgumentString(input, 2, "bind");
  bind_data->new_name = physical_ai::ArgumentString(input, 3, "bind");
  bind_data->if_exists = physical_ai::ArgumentBool(input, 4, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonRestoreTableFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonRestoreTableBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  const auto catalog =
      ResolveStatementCatalog(context, bind_data->catalog, LanceCatalogCapability::Register);

  const auto schema = RequireRegistrySchema(catalog, bind_data->schema);

  hyleon::metadata::TableInfo dropped;
  if (!LanceRegistryLookupDroppedTable(catalog, schema.id, bind_data->table, dropped)) {
    hyleon::metadata::TableInfo live;
    if (LanceRegistryLookupTable(catalog, schema.id, bind_data->table, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                                 Identifier(bind_data->table));
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                         string());
  }
  RequireLanceTableOwner(context, dropped.id, catalog.name, schema.name, bind_data->table,
                         "RESTORE TABLE");
  EnsureNotPartiallyPurged(dropped.purge_started_at, "table", bind_data->table,
                           "PURGE TABLE " + bind_data->table);
  if (!LanceRegistryDatasetReadable(
          context, LanceResolveRegistryLocation(catalog.location, dropped.location))) {
    throw CatalogException(
        "Cannot restore table \"%s\": the dataset it recorded at \"%s\" can no longer be "
        "opened, so the table would come back without its data. Nothing was restored and the name "
        "stays dropped%s",
        bind_data->table, dropped.location,
        LanceSuccessText("", LanceErrorText(LanceConsumeLastError())));
  }

  const std::optional<string> new_name =
      bind_data->new_name.empty() ? std::nullopt : std::optional<string>(bind_data->new_name);
  const auto restored_name = new_name.value_or(bind_data->table);
  if (new_name.has_value() && *new_name != bind_data->table) {
    hyleon::metadata::TableInfo live;
    if (LanceRegistryLookupTable(catalog, schema.id, restored_name, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                                 Identifier(restored_name));
    }
  }

  hyleon::metadata::TableInfo row;
  switch (LanceRegistryRestoreTable(catalog, schema.id, bind_data->table, new_name, row)) {
    case hyleon::metadata::TableUpdateResult::Updated:
      break;
    case hyleon::metadata::TableUpdateResult::NameTaken:
      throw CatalogException::EntryAlreadyExists(CatalogType::TABLE_ENTRY,
                                                 Identifier(restored_name));
    case hyleon::metadata::TableUpdateResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                           string());
    case hyleon::metadata::TableUpdateResult::VersionConflict:
      throw SerializationException(
          "Cannot restore table \"%s\": the row of its drop moved while this statement ran; "
          "run the statement again",
          bind_data->table);
  }
  InvalidateTableDefaultsAfterWrite(context, {catalog.name, schema.name, row.name});
}

TableFunction HyleonInternalRegisterTableTableFunction() {
  return TableFunction(
      "__hyleon_register_table",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
      HyleonRegisterTableFunc, HyleonRegisterTableBind, HyleonRegisterTableInit);
}

TableFunction HyleonInternalRestoreTableTableFunction() {
  return TableFunction("__hyleon_restore_table",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                        LogicalType::VARCHAR, LogicalType::BOOLEAN},
                       HyleonRestoreTableFunc, HyleonRestoreTableBind, HyleonRegisterTableInit);
}

void HyleonSetTableLocationFunc(ClientContext& context, TableFunctionInput& data,
                                DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonRegisterTableBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }
  const auto catalog_name =
      bind_data->catalog.empty() ? LanceDefaultCatalogName(context) : bind_data->catalog;
  const auto schema_name =
      bind_data->schema.empty() ? LanceDefaultSchemaName(context, catalog_name) : bind_data->schema;
  const auto qname_text = hyleon::pgwire::QuoteDoubleQuoted(catalog_name) + "." +
                          hyleon::pgwire::QuoteDoubleQuoted(schema_name) + "." +
                          hyleon::pgwire::QuoteDoubleQuoted(bind_data->table);
  auto* lance_table = TryResolveLanceTableEntry(context, qname_text);
  if (lance_table != nullptr) {
    lance_table->CheckCatalogWritable("ALTER TABLE ... SET LOCATION");
    RequireLanceTableOwner(context, lance_table->RegistryTableId(), catalog_name, schema_name,
                           bind_data->table, "ALTER TABLE ... SET LOCATION");
  }
  throw NotImplementedException(
      "Cannot move table \"%s\" to '%s': a table's location is where its dataset was created, and "
      "moving the dataset is a copy followed by a switch of the row, which this build does not do "
      "yet. Create the table at the location you want, or CREATE TABLE ... LOCATION a dataset that "
      "is already "
      "there",
      bind_data->table, bind_data->location);
}

TableFunction HyleonInternalSetTableLocationTableFunction() {
  return TableFunction(
      "__hyleon_set_table_location",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
      HyleonSetTableLocationFunc, HyleonRegisterTableBind, HyleonRegisterTableInit);
}

struct HyleonSwapTablesBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string target_catalog;
  string target_schema;
  string target_table;
};

void HyleonSwapTablesFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonSwapTablesBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  const auto catalog_name = ResolvedCatalogName(context, bind_data->catalog);

  const auto target_catalog_name =
      bind_data->target_catalog.empty() ? catalog_name : bind_data->target_catalog;
  if (target_catalog_name != catalog_name) {
    throw NotImplementedException(
        "Cannot swap a table of catalog \"%s\" with one of catalog \"%s\": a swap exchanges two "
        "names of one catalog. Moving a table to another catalog is ALTER TABLE ... SET SCHEMA",
        catalog_name, target_catalog_name);
  }
  const auto catalog =
      ResolveStatementCatalog(context, catalog_name, LanceCatalogCapability::Register);
  const auto first_schema = RequireRegistrySchema(
      catalog, bind_data->schema.empty() ? LanceDefaultSchemaName(context, catalog_name)
                                         : bind_data->schema);
  const auto second_schema = RequireRegistrySchema(
      catalog, bind_data->target_schema.empty() ? LanceDefaultSchemaName(context, catalog_name)
                                                : bind_data->target_schema);

  hyleon::metadata::TableInfo first;
  hyleon::metadata::TableInfo second;
  if (!LanceRegistryLookupTable(catalog, first_schema.id, bind_data->table, first) ||
      !LanceRegistryLookupTable(catalog, second_schema.id, bind_data->target_table, second)) {
    throw CatalogException(
        R"(Cannot swap "%s" with "%s": both tables have to be registered in catalog "%s")",
        bind_data->table, bind_data->target_table, catalog.name);
  }
  RequireLanceTableOwner(context, first.id, catalog.name, first_schema.name, first.name,
                         "ALTER TABLE ... SWAP WITH");
  RequireLanceTableOwner(context, second.id, catalog.name, second_schema.name, second.name,
                         "ALTER TABLE ... SWAP WITH");
  switch (LanceRegistryUpdateOutcome(
      LanceRegistrySwapTables(catalog, first.id, second.id, first.version, second.version),
      bind_data->table, "ALTER TABLE ... SWAP WITH")) {
    case hyleon::metadata::TableUpdateResult::Updated:
      break;
    default:
      throw CatalogException(
          R"(Cannot swap "%s" with "%s": both tables have to be registered in catalog "%s")",
          bind_data->table, bind_data->target_table, catalog.name);
  }
  DropMaterializedTableEntry(context, {catalog.name, first_schema.name, first.name});
  DropMaterializedTableEntry(context, {catalog.name, second_schema.name, second.name});
  InvalidateTableDefaultsAfterWrite(context, {catalog.name, first_schema.name, second.name});
  InvalidateTableDefaultsAfterWrite(context, {catalog.name, second_schema.name, first.name});
}

unique_ptr<FunctionData> HyleonSwapTablesBind([[maybe_unused]] ClientContext& context,
                                              TableFunctionBindInput& input,
                                              vector<LogicalType>& return_types,
                                              vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonSwapTablesBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->table = physical_ai::ArgumentString(input, 2, "bind");
  bind_data->target_catalog = physical_ai::ArgumentString(input, 3, "bind");
  bind_data->target_schema = physical_ai::ArgumentString(input, 4, "bind");
  bind_data->target_table = physical_ai::ArgumentString(input, 5, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

TableFunction HyleonInternalSwapTablesTableFunction() {
  return TableFunction("__hyleon_swap_tables",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                        LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
                       HyleonSwapTablesFunc, HyleonSwapTablesBind, HyleonRegisterTableInit);
}

struct HyleonSetTableSchemaBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  string target_catalog;
  string target_schema;
  string target_table;
};

unique_ptr<FunctionData> HyleonSetTableSchemaBind([[maybe_unused]] ClientContext& context,
                                                  TableFunctionBindInput& input,
                                                  vector<LogicalType>& return_types,
                                                  vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonSetTableSchemaBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->table = physical_ai::ArgumentString(input, 2, "bind");
  bind_data->target_catalog = physical_ai::ArgumentString(input, 3, "bind");
  bind_data->target_schema = physical_ai::ArgumentString(input, 4, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonSetTableSchemaFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data =
      BeginCatalogStatement<HyleonSetTableSchemaBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  const auto catalog_name = ResolvedCatalogName(context, bind_data->catalog);
  const auto catalog =
      ResolveStatementCatalog(context, catalog_name, LanceCatalogCapability::Register);
  const auto source_name =
      bind_data->schema.empty() ? LanceDefaultSchemaName(context, catalog_name) : bind_data->schema;
  const auto source = RequireRegistrySchema(catalog, source_name);
  const auto target_catalog_name =
      bind_data->target_catalog.empty() ? catalog_name : bind_data->target_catalog;
  const auto target_catalog =
      RequireRegistryCatalog(context, target_catalog_name, LanceCatalogCapability::Rename);
  const auto target = RequireRegistrySchema(
      target_catalog, bind_data->target_schema.empty()
                          ? LanceDefaultSchemaName(context, target_catalog_name)
                          : bind_data->target_schema);

  hyleon::metadata::TableInfo row;
  if (!LanceRegistryLookupTable(catalog, source.id, bind_data->table, row)) {
    throw CatalogException(R"(Table "%s" is not registered in schema "%s")", bind_data->table,
                           source.name);
  }
  RequireLanceTableOwner(context, row.id, catalog.name, source.name, bind_data->table,
                         "ALTER TABLE ... SET SCHEMA");
  const auto new_location = catalog.catalog_id == target_catalog.catalog_id
                                ? row.location
                                : LanceResolveRegistryLocation(catalog.location, row.location);
  switch (LanceRegistryUpdateOutcome(
      LanceRegistryMoveTable(catalog, row.id, target.id, new_location, row.version),
      bind_data->table, "ALTER TABLE ... SET SCHEMA")) {
    case hyleon::metadata::TableUpdateResult::Updated:
      break;
    case hyleon::metadata::TableUpdateResult::NameTaken:
      throw CatalogException(R"(Schema "%s" already holds a table named "%s")", target.name,
                             bind_data->table);
    default:
      throw CatalogException(R"(Table "%s" is not registered in schema "%s")", bind_data->table,
                             source.name);
  }
  DropMaterializedTableEntry(context, {catalog.name, source.name, bind_data->table});
  InvalidateTableDefaultsAfterWrite(context, {target_catalog.name, target.name, bind_data->table});
}

TableFunction HyleonInternalSetTableSchemaTableFunction() {
  return TableFunction("__hyleon_set_table_schema",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
                        LogicalType::VARCHAR, LogicalType::VARCHAR},
                       HyleonSetTableSchemaFunc, HyleonSetTableSchemaBind, HyleonRegisterTableInit);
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
  bind_data->name = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->new_name = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->if_exists = physical_ai::ArgumentBool(input, 2, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonRestoreDatabaseFunc(ClientContext& context, TableFunctionInput& data,
                               DataChunk& output) {
  const auto* bind_data =
      BeginCatalogStatement<HyleonRestoreDatabaseBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  hyleon::auth::RequireSuperuser(context, "RESTORE DATABASE");
  auto& store = GetMetadataStore(context);
  hyleon::metadata::CatalogInfo dropped;
  if (!store.GetDeletedCatalog(bind_data->name, dropped)) {
    hyleon::metadata::CatalogInfo live;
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
    hyleon::metadata::CatalogInfo live;
    if (store.GetCatalog(restored_name, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::DATABASE_ENTRY,
                                                 Identifier(restored_name));
    }
  }

  hyleon::metadata::CatalogInfo restored;
  switch (LanceRegistryRestoreCatalog(registry, bind_data->name, new_name, restored)) {
    case hyleon::metadata::WriteResult::Changed:
      break;
    case hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException::EntryAlreadyExists(CatalogType::DATABASE_ENTRY,
                                                 Identifier(restored_name));
    case hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::DATABASE_ENTRY, Identifier(bind_data->name),
                                           string());
    case hyleon::metadata::WriteResult::Unchanged:
      throw SerializationException(
          "Cannot restore database \"%s\": the row of its drop moved while this statement ran; "
          "run the statement again",
          bind_data->name);
  }
  if (restored.storage == hyleon::metadata::CatalogStorage::Local && !restored.ReadOnly()) {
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
  bind_data->name = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->if_exists = physical_ai::ArgumentBool(input, 1, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonPurgeDatabaseFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonPurgeDatabaseBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  hyleon::auth::RequireSuperuser(context, "PURGE DATABASE");
  auto& store = GetMetadataStore(context);
  hyleon::metadata::CatalogInfo dropped;
  if (!store.GetDeletedCatalog(bind_data->name, dropped)) {
    hyleon::metadata::CatalogInfo live;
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
  if (dropped.storage == hyleon::metadata::CatalogStorage::Local && !dropped.ReadOnly()) {
    const auto location = NormalizeLanceStorageLocation(dropped.location);
    string recorded_owner;
    if (TryReadLanceCatalogOwner(context, location, recorded_owner)) {
      if (!hyleon::pgwire::EqualFold(recorded_owner, dropped.name)) {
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
          bind_data->name, location, location, LANCE_CATALOG_OWNER_FILE);
    }
  }
  const auto rows = CatalogTableRows(store, dropped.id);
  EnsurePurgeDatasetsAreNotRoots(store, dropped.location, rows, "database", bind_data->name);
  const auto target_ids = EnsureOtherObjectsDoNotNameDatasets(store, "database", bind_data->name,
                                                              dropped.location, rows);
  switch (LanceRegistryBeginPurgeCatalog(registry, bind_data->name)) {
    case hyleon::metadata::WriteResult::Changed:
    case hyleon::metadata::WriteResult::Unchanged:
      break;
    case hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException(
          "Cannot purge database \"%s\": a live database holds the name, so the tombstone this "
          "purge ends is gone",
          bind_data->name);
    case hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::DATABASE_ENTRY, Identifier(bind_data->name),
                                           string());
  }
  if (dropped.storage == hyleon::metadata::CatalogStorage::Local && !dropped.ReadOnly()) {
    RemoveSubtreeDatasets(context, dropped.location, rows);
    RemoveLanceCatalogDatasets(context, {dropped.location, dropped.name},
                               DatasetPathsOutside(store, target_ids));
  }
  hyleon::metadata::RequireChanged(
      LanceRegistryPurgeCatalog(registry, bind_data->name),
      hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kPurge, "database",
                                         bind_data->name});

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalPurgeDatabaseTableFunction() {
  return TableFunction("__hyleon_purge_database", {LogicalType::VARCHAR, LogicalType::BOOLEAN},
                       HyleonPurgeDatabaseFunc, HyleonPurgeDatabaseBind,
                       HyleonCatalogStatementInit);
}

struct HyleonRestoreSchemaBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string new_name;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonRestoreSchemaBind([[maybe_unused]] ClientContext& context,
                                                 TableFunctionBindInput& input,
                                                 vector<LogicalType>& return_types,
                                                 vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonRestoreSchemaBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->new_name = physical_ai::ArgumentString(input, 2, "bind");
  bind_data->if_exists = physical_ai::ArgumentBool(input, 3, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonRestoreSchemaFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonRestoreSchemaBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  auto& store = GetMetadataStore(context);
  const auto registry = ResolveLifecycleCatalog(context, bind_data->catalog);
  hyleon::auth::RequireSuperuser(context, "RESTORE SCHEMA");
  hyleon::metadata::SchemaInfo dropped;
  if (!LanceRegistryGetDeletedSchema(registry, registry.catalog_id, bind_data->schema, dropped)) {
    hyleon::metadata::SchemaInfo live;
    if (LanceRegistryFindSchema(registry, bind_data->schema, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY,
                                                 Identifier(bind_data->schema));
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(bind_data->schema),
                                         string());
  }
  EnsureNotPartiallyPurged(dropped.purge_started_at, "schema", bind_data->schema,
                           "PURGE SCHEMA " + bind_data->schema);
  EnsureSubtreeDatasetsReadable(context, registry.location,
                                SchemaTableRows(store, dropped.id, dropped.name, dropped.location),
                                "schema", bind_data->schema);

  const std::optional<string> new_name =
      bind_data->new_name.empty() ? std::nullopt : std::optional<string>(bind_data->new_name);
  const auto restored_name = new_name.value_or(dropped.name);
  if (new_name.has_value() && *new_name != dropped.name) {
    hyleon::metadata::SchemaInfo live;
    if (LanceRegistryFindSchema(registry, restored_name, live)) {
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY,
                                                 Identifier(restored_name));
    }
  }

  hyleon::metadata::SchemaInfo restored;
  switch (LanceRegistryRestoreSchema(registry, registry.catalog_id, bind_data->schema, new_name,
                                     restored)) {
    case hyleon::metadata::WriteResult::Changed:
      break;
    case hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException::EntryAlreadyExists(CatalogType::SCHEMA_ENTRY,
                                                 Identifier(restored_name));
    case hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(bind_data->schema),
                                           string());
    case hyleon::metadata::WriteResult::Unchanged:
      throw SerializationException(
          "Cannot restore schema \"%s\": the row of its drop moved while this statement ran; "
          "run the statement again",
          bind_data->schema);
  }
  if (!registry.ReadOnly()) {
    LanceRegistryMaterializeSchema(context, registry.name, restored);
  }

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalRestoreSchemaTableFunction() {
  return TableFunction(
      "__hyleon_restore_schema",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
      HyleonRestoreSchemaFunc, HyleonRestoreSchemaBind, HyleonCatalogStatementInit);
}

struct HyleonPurgeSchemaBindData final : public TableFunctionData {
  string catalog;
  string schema;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonPurgeSchemaBind([[maybe_unused]] ClientContext& context,
                                               TableFunctionBindInput& input,
                                               vector<LogicalType>& return_types,
                                               vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonPurgeSchemaBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->if_exists = physical_ai::ArgumentBool(input, 2, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonPurgeSchemaFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonPurgeSchemaBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  auto& store = GetMetadataStore(context);
  const auto registry = ResolveLifecycleCatalog(context, bind_data->catalog);
  hyleon::auth::RequireSuperuser(context, "PURGE SCHEMA");
  hyleon::metadata::SchemaInfo dropped;
  if (!LanceRegistryGetDeletedSchema(registry, registry.catalog_id, bind_data->schema, dropped)) {
    hyleon::metadata::SchemaInfo live;
    if (LanceRegistryFindSchema(registry, bind_data->schema, live)) {
      throw CatalogException(
          "Cannot purge schema \"%s\": it is a live schema. DROP SCHEMA records the tombstone a "
          "purge ends, and only what a drop left behind is a purge's to delete",
          bind_data->schema);
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(bind_data->schema),
                                         string());
  }

  const auto rows = SchemaTableRows(store, dropped.id, dropped.name, dropped.location);
  EnsurePurgeDatasetsAreNotRoots(store, registry.location, rows, "schema", bind_data->schema);
  EnsureOtherObjectsDoNotNameDatasets(store, "schema", bind_data->schema, registry.location, rows);
  switch (LanceRegistryBeginPurgeSchema(registry, registry.catalog_id, bind_data->schema)) {
    case hyleon::metadata::WriteResult::Changed:
    case hyleon::metadata::WriteResult::Unchanged:
      break;
    case hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException(
          "Cannot purge schema \"%s\": a live schema holds the name, so the tombstone this "
          "purge ends is gone",
          bind_data->schema);
    case hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(bind_data->schema),
                                           string());
  }
  if (registry.storage == hyleon::metadata::CatalogStorage::Local && !registry.ReadOnly()) {
    RemoveSubtreeDatasets(context, registry.location, rows);
    if (!hyleon::pgwire::UriHasScheme(registry.location)) {
      std::error_code error;
      std::filesystem::remove(NormalizeLanceStorageLocation(LanceResolveRegistryLocation(
                                  registry.location, dropped.location)),
                              error);
    }
  }
  hyleon::metadata::RequireChanged(
      LanceRegistryPurgeSchema(registry, registry.catalog_id, bind_data->schema),
      hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kPurge, "schema",
                                         bind_data->schema});

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalPurgeSchemaTableFunction() {
  return TableFunction("__hyleon_purge_schema",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
                       HyleonPurgeSchemaFunc, HyleonPurgeSchemaBind, HyleonCatalogStatementInit);
}

struct HyleonPurgeTableBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  bool if_exists = false;
};

unique_ptr<FunctionData> HyleonPurgeTableBind([[maybe_unused]] ClientContext& context,
                                              TableFunctionBindInput& input,
                                              vector<LogicalType>& return_types,
                                              vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonPurgeTableBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->table = physical_ai::ArgumentString(input, 2, "bind");
  bind_data->if_exists = physical_ai::ArgumentBool(input, 3, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonPurgeTableFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonPurgeTableBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  auto& store = GetMetadataStore(context);
  const auto registry = ResolveLifecycleCatalog(context, bind_data->catalog);
  const auto schema_name = bind_data->schema.empty()
                               ? LanceDefaultSchemaName(context, registry.name)
                               : bind_data->schema;
  hyleon::metadata::SchemaInfo schema;
  if (!LanceRegistryFindSchema(registry, schema_name, schema)) {
    for (auto& candidate : LanceRegistryListDroppedSchemas(registry)) {
      if (candidate.name == schema_name) {
        schema = candidate;
        break;
      }
    }
  }
  if (schema.id == 0) {
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(schema_name),
                                         string());
  }

  hyleon::metadata::TableInfo dropped;
  if (!LanceRegistryLookupDroppedTable(registry, schema.id, bind_data->table, dropped)) {
    hyleon::metadata::TableInfo live;
    if (LanceRegistryLookupTable(registry, schema.id, bind_data->table, live)) {
      throw CatalogException(
          "Cannot purge table \"%s\": it is a live table. DROP TABLE records the tombstone a "
          "purge ends, and only what a drop left behind is a purge's to delete",
          bind_data->table);
    }
    if (bind_data->if_exists) {
      output.SetChildCardinality(0);
      return;
    }
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                         string());
  }
  RequireLanceTableOwner(context, dropped.id, registry.name, schema.name, bind_data->table,
                         "PURGE TABLE");

  const std::vector<SubtreeTableRow> rows{{dropped, schema.name, schema.location}};
  for (const auto& row : rows) {
    const auto path = SubtreeDatasetPath(registry.location, row);
    if (!path.empty()) {
      LanceInvalidateDatasetCacheForPath(context, path);
    }
  }
  EnsurePurgeDatasetsAreNotRoots(store, registry.location, rows, "table", bind_data->table);
  EnsureOtherObjectsDoNotNameDatasets(store, "table", bind_data->table, registry.location, rows);
  switch (LanceRegistryBeginPurgeTable(registry, schema.id, bind_data->table)) {
    case hyleon::metadata::WriteResult::Changed:
    case hyleon::metadata::WriteResult::Unchanged:
      break;
    case hyleon::metadata::WriteResult::Duplicate:
      throw CatalogException(
          "Cannot purge table \"%s\": a live table holds the name, so the tombstone this purge "
          "ends is gone",
          bind_data->table);
    case hyleon::metadata::WriteResult::NotFound:
      throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                           string());
  }
  if (registry.storage == hyleon::metadata::CatalogStorage::Local && !registry.ReadOnly()) {
    RemoveSubtreeDatasets(context, registry.location, rows);
  }
  hyleon::metadata::RequireChanged(
      LanceRegistryPurgeTable(registry, schema.id, bind_data->table),
      hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kPurge, "table",
                                         bind_data->table});

  output.SetChildCardinality(0);
}

TableFunction HyleonInternalPurgeTableTableFunction() {
  return TableFunction(
      "__hyleon_purge_table",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
      HyleonPurgeTableFunc, HyleonPurgeTableBind, HyleonCatalogStatementInit);
}

struct HyleonSetStatisticsRetentionBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
  int64_t retention = 0;
};

unique_ptr<FunctionData> HyleonSetStatisticsRetentionBind([[maybe_unused]] ClientContext& context,
                                                          TableFunctionBindInput& input,
                                                          vector<LogicalType>& return_types,
                                                          vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonSetStatisticsRetentionBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "bind");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "bind");
  bind_data->table = physical_ai::ArgumentString(input, 2, "bind");
  bind_data->retention = physical_ai::ArgumentInt(input, 3, "bind");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonSetStatisticsRetentionFunc(ClientContext& context, TableFunctionInput& data,
                                      DataChunk& output) {
  const auto* bind_data =
      BeginCatalogStatement<HyleonSetStatisticsRetentionBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }

  if (bind_data->retention < 0 ||
      bind_data->retention > hyleon::metadata::kMaximumStatisticsRetention) {
    throw InvalidConfigurationException(
        "statistics_retention needs a number between 0 and 100, not %lld", bind_data->retention);
  }
  const auto catalog =
      ResolveStatementCatalog(context, bind_data->catalog, LanceCatalogCapability::Write);
  const auto schema = RequireRegistrySchema(catalog, bind_data->schema);
  hyleon::metadata::TableInfo table;
  if (!LanceRegistryLookupTable(catalog, schema.id, bind_data->table, table)) {
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                         string());
  }
  RequireLanceTableOwner(context, table.id, catalog.name, schema.name, bind_data->table,
                         "ALTER TABLE ... SET (statistics_retention)");
  switch (LanceRegistryUpdateOutcome(
      LanceRegistrySetStatisticsRetention(catalog, table.id, bind_data->retention, table.version),
      bind_data->table, "ALTER TABLE ... SET (statistics_retention = ...)")) {
    case hyleon::metadata::TableUpdateResult::Updated:
      break;
    default:
      throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                           string());
  }
}

struct HyleonEnableMemWalBindData final : public TableFunctionData {
  string catalog;
  string schema;
  string table;
};

unique_ptr<FunctionData> HyleonEnableMemWalBind([[maybe_unused]] ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  auto bind_data = make_uniq<HyleonEnableMemWalBindData>();
  bind_data->catalog = physical_ai::ArgumentString(input, 0, "catalog");
  bind_data->schema = physical_ai::ArgumentString(input, 1, "schema");
  bind_data->table = physical_ai::ArgumentString(input, 2, "table");
  return FinishCatalogStatementBind(std::move(bind_data), return_types, names);
}

void HyleonEnableMemWalFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  const auto* bind_data = BeginCatalogStatement<HyleonEnableMemWalBindData>(context, data, output);
  if (bind_data == nullptr) {
    return;
  }
  const auto catalog_name =
      bind_data->catalog.empty() ? LanceDefaultCatalogName(context) : bind_data->catalog;
  const auto schema_name =
      bind_data->schema.empty() ? LanceDefaultSchemaName(context, catalog_name) : bind_data->schema;
  const auto qname_text = hyleon::pgwire::QuoteDoubleQuoted(catalog_name) + "." +
                          hyleon::pgwire::QuoteDoubleQuoted(schema_name) + "." +
                          hyleon::pgwire::QuoteDoubleQuoted(bind_data->table);
  auto* lance_table = TryResolveLanceTableEntry(context, qname_text);
  if (lance_table != nullptr) {
    lance_table->CheckCatalogWritable("ALTER TABLE ... ENABLE MEM_WAL");
    RequireLanceTableOwner(context, lance_table->RegistryTableId(), catalog_name, schema_name,
                           bind_data->table, "ALTER TABLE ... ENABLE MEM_WAL");
  }
  LanceEnableMemWalForTable(context, bind_data->catalog, bind_data->schema, bind_data->table);
}

TableFunction HyleonInternalEnableMemWalTableFunction() {
  return TableFunction("__hyleon_enable_mem_wal",
                       {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
                       HyleonEnableMemWalFunc, HyleonEnableMemWalBind, HyleonRegisterTableInit);
}

TableFunction HyleonInternalSetStatisticsRetentionTableFunction() {
  return TableFunction(
      "__hyleon_set_statistics_retention",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT},
      HyleonSetStatisticsRetentionFunc, HyleonSetStatisticsRetentionBind,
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

ParserExtensionPlanResult HyleonCatalogPlan([[maybe_unused]] ParserExtensionInfo* info,
                                            ClientContext& context,
                                            unique_ptr<ParserExtensionParseData> parse_data_p) {
  (void)context;
  auto* parse_data = dynamic_cast<HyleonCatalogParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("HyleonCatalogPlan received unexpected parse data");
  }

  ParserExtensionPlanResult result;
  switch (parse_data->kind) {
    case HyleonCatalogStmtKind::CREATE_DATABASE:
      result.function = HyleonInternalCreateDatabaseTableFunction();
      result.parameters = {Value(parse_data->name), Value(parse_data->uri),
                           Value::BOOLEAN(parse_data->read_only),
                           Value::BOOLEAN(parse_data->if_not_exists), Value(parse_data->endpoint)};
      break;
    case HyleonCatalogStmtKind::DROP_DATABASE:
      result.function = HyleonInternalDropDatabaseTableFunction();
      result.parameters = {Value(parse_data->name), Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::RESTORE_DATABASE:
      result.function = HyleonInternalRestoreDatabaseTableFunction();
      result.parameters = {Value(parse_data->name), Value(parse_data->new_name),
                           Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::PURGE_DATABASE:
      result.function = HyleonInternalPurgeDatabaseTableFunction();
      result.parameters = {Value(parse_data->name), Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::CREATE_TABLE_LOCATION:
      result.function = HyleonInternalRegisterTableTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value(parse_data->location)};
      break;
    case HyleonCatalogStmtKind::RESTORE_TABLE:
      result.function = HyleonInternalRestoreTableTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value(parse_data->new_name),
                           Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::PURGE_TABLE:
      result.function = HyleonInternalPurgeTableTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::RESTORE_SCHEMA:
      result.function = HyleonInternalRestoreSchemaTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->new_name), Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::PURGE_SCHEMA:
      result.function = HyleonInternalPurgeSchemaTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::SWAP_TABLES:
      result.function = HyleonInternalSwapTablesTableFunction();
      result.parameters = {Value(parse_data->catalog),       Value(parse_data->schema),
                           Value(parse_data->table),         Value(parse_data->target_catalog),
                           Value(parse_data->target_schema), Value(parse_data->target_table)};
      break;
    case HyleonCatalogStmtKind::SET_TABLE_LOCATION:
      result.function = HyleonInternalSetTableLocationTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value(parse_data->location)};
      break;
    case HyleonCatalogStmtKind::SET_TABLE_SCHEMA:
      result.function = HyleonInternalSetTableSchemaTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value(parse_data->target_catalog),
                           Value(parse_data->target_schema)};
      break;
    case HyleonCatalogStmtKind::SET_STATISTICS_RETENTION:
      result.function = HyleonInternalSetStatisticsRetentionTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value::BIGINT(parse_data->retention)};
      break;
    case HyleonCatalogStmtKind::ADD_PARTITION:
      result.function = HyleonInternalAddPartitionTableFunction();
      result.parameters = {Value(parse_data->catalog),
                           Value(parse_data->schema),
                           Value(parse_data->table),
                           Value(parse_data->partition_name),
                           Value::BIGINT(parse_data->partition_lower),
                           Value::BIGINT(parse_data->partition_upper),
                           Value("")};
      break;
    case HyleonCatalogStmtKind::ENABLE_MEM_WAL:
      result.function = HyleonInternalEnableMemWalTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table)};
      break;
    default:
      throw InternalException("unknown hyleon catalog statement kind");
  }
  result.return_type = StatementReturnType::NOTHING;
  return result;
}

}

struct HyleonDatabaseRowsGlobalState final : public GlobalTableFunctionState {
  vector<vector<Value>> rows;
  idx_t offset = 0;
};

unique_ptr<FunctionData> HyleonDatabaseListBind([[maybe_unused]] ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  if (!input.inputs.empty()) {
    throw BinderException("__hyleon_database_list takes no inputs");
  }
  if (!MetadataStoreConfigured(context)) {
    throw CatalogException("__hyleon_database_list requires the metadata store to be configured");
  }
  return_types = {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::VARCHAR};
  names = {Identifier("database_name"), Identifier("id"), Identifier("location")};
  return nullptr;
}

unique_ptr<GlobalTableFunctionState> HyleonDatabaseListInit(
    ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  auto state = make_uniq<HyleonDatabaseRowsGlobalState>();
  auto& store = GetMetadataStore(context);
  for (const auto& catalog : store.ListCatalogs()) {
    state->rows.push_back(
        {Value(catalog.name), Value::BIGINT(catalog.id), Value(catalog.location)});
  }
  return state;
}

void HyleonDatabaseRowsFunc([[maybe_unused]] ClientContext& context, TableFunctionInput& data,
                            DataChunk& output) {
  auto& state = data.global_state->Cast<HyleonDatabaseRowsGlobalState>();
  physical_ai::EmitValueRows(output, state.rows, state.offset, "__hyleon_database_list");
}

TableFunction HyleonDatabaseListTableFunction() {
  auto function = TableFunction("__hyleon_database_list", {}, HyleonDatabaseRowsFunc,
                                HyleonDatabaseListBind, HyleonDatabaseListInit);
  function.projection_pushdown = false;
  return function;
}

void RegisterHyleonCatalogStatements(ExtensionLoader& loader) {
  loader.RegisterFunction(HyleonDatabaseListTableFunction());
  loader.RegisterFunction(HyleonInternalCreateDatabaseTableFunction());
  loader.RegisterFunction(HyleonInternalDropDatabaseTableFunction());
  loader.RegisterFunction(HyleonInternalRestoreDatabaseTableFunction());
  loader.RegisterFunction(HyleonInternalPurgeDatabaseTableFunction());
  loader.RegisterFunction(HyleonInternalRegisterTableTableFunction());
  loader.RegisterFunction(HyleonInternalAddPartitionTableFunction());
  loader.RegisterFunction(HyleonInternalRestoreTableTableFunction());
  loader.RegisterFunction(HyleonInternalPurgeTableTableFunction());
  loader.RegisterFunction(HyleonInternalRestoreSchemaTableFunction());
  loader.RegisterFunction(HyleonInternalPurgeSchemaTableFunction());
  loader.RegisterFunction(HyleonInternalSetTableSchemaTableFunction());
  loader.RegisterFunction(HyleonInternalSetTableLocationTableFunction());
  loader.RegisterFunction(HyleonInternalSwapTablesTableFunction());
  loader.RegisterFunction(HyleonInternalSetStatisticsRetentionTableFunction());
  loader.RegisterFunction(HyleonInternalEnableMemWalTableFunction());
}

void InitializeHyleonCatalogPlan() {
  physical_ai::InstallStatementParserExtension(
      physical_ai::StatementParserExtension(HyleonCatalogPlan), HyleonCatalogPlan);
}

namespace {

ParserExtension HyleonCatalogParserExtension() {
  return physical_ai::StatementParserExtension(HyleonCatalogPlan);
}

}

namespace {

void AssignCatalogTableName(const QualifiedName& name, string& catalog, string& schema,
                            string& table) {
  const auto& path = name.Path();
  if (path.size() >= 3) {
    catalog = path[path.size() - 3].GetIdentifierName();
    schema = path[path.size() - 2].GetIdentifierName();
    table = path.back().GetIdentifierName();
    return;
  }
  if (path.size() == 2) {
    schema = path[0].GetIdentifierName();
    table = path[1].GetIdentifierName();
    return;
  }
  table = path.back().GetIdentifierName();
}

void AssignCatalogSchemaName(const QualifiedName& name, string& catalog, string& schema) {
  const auto& path = name.Path();
  if (path.size() == 2) {
    catalog = path[0].GetIdentifierName();
    schema = path[1].GetIdentifierName();
    return;
  }
  schema = path.back().GetIdentifierName();
}

void RequireNameParts(const QualifiedName& name, size_t max_parts, const char* statement) {
  if (name.Path().size() > max_parts) {
    throw ParserException("expected a name with at most %llu parts after %s, got %llu parts",
                          static_cast<idx_t>(max_parts), statement,
                          static_cast<idx_t>(name.Path().size()));
  }
}

Value CatalogOptionValue(unique_ptr<ParsedExpression>& expression) {
  if (expression->GetExpressionClass() != ExpressionClass::CONSTANT) {
    throw ParserException("CREATE DATABASE options must be constants");
  }
  return expression->Cast<ConstantExpression>().GetLiteral().ToValue();
}

void ApplyCreateDatabaseOptions(case_insensitive_map_t<unique_ptr<ParsedExpression>>& options,
                                HyleonCatalogParseData& data) {
  for (auto& entry : options) {
    const auto& key = entry.first;
    auto value = CatalogOptionValue(entry.second);
    const auto option = hyleon::pgwire::UnfoldAscii(key);
    if (option == "READ_ONLY") {
      if (value.type().id() == LogicalTypeId::BOOLEAN) {
        data.read_only = value.GetValue<bool>();
        continue;
      }
      const auto parsed = hyleon::pgwire::ParseBoolTextOption(value.ToString());
      if (!parsed.has_value()) {
        throw ParserException("READ_ONLY needs true or false");
      }
      data.read_only = *parsed;
      continue;
    }
    if (option == "ENDPOINT") {
      if (value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR) {
        throw ParserException(
            "ENDPOINT needs a single-quoted string literal, for example "
            "ENDPOINT 'https://host:50051'");
      }
      data.endpoint = value.GetValue<string>();
      continue;
    }
    throw ParserException("unknown CREATE DATABASE option: " + key +
                          "; expected READ_ONLY or ENDPOINT");
  }
}

arena_ptr<TransformResultValue> FinalizeHyleonCreateDatabase(PEGTransformer& transformer,
                                                             ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::CREATE_DATABASE);
  transformer.TransformOptional(list, 2, data->if_not_exists);
  data->name = transformer.Transform<string>(list.GetChild(3));
  auto& location = list.Child<OptionalParseResult>(4);
  if (location.HasResult()) {
    data->uri =
        transformer.Transform<string>(location.GetResult().Cast<ListParseResult>().GetChild(1));
  }
  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(list, 5, options);
  ApplyCreateDatabaseOptions(options, *data);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonCreateTableLocation(PEGTransformer& transformer,
                                                                  ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  bool or_replace = false;
  transformer.TransformOptional(list, 1, or_replace);
  bool if_not_exists = false;
  transformer.TransformOptional(list, 3, if_not_exists);
  const auto name = transformer.Transform<QualifiedName>(list.GetChild(4));
  auto location = transformer.Transform<string>(list.GetChild(7));
  auto& columns = list.Child<OptionalParseResult>(5);
  if (columns.HasResult()) {
    if (or_replace && if_not_exists) {
      throw ParserException(
          "Cannot specify both OR REPLACE and IF NOT EXISTS within single create statement");
    }
    auto elements = transformer.Transform<ColumnElements>(
        PEGTransformerFactory::ExtractResultFromParens(columns.GetResult()));
    if (elements.columns.LogicalColumnCount() == 0) {
      throw ParserException("Table must have at least one column!");
    }
    auto info = make_uniq<CreateTableInfo>(name);
    OnCreateConflict on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
    if (or_replace) {
      on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
    } else if (if_not_exists) {
      on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
    }
    info->on_conflict = on_conflict;
    info->columns = std::move(elements.columns);
    info->constraints = std::move(elements.constraints);
    info->options["location"] = ConstantExpression::String(std::move(location));
    auto statement = make_uniq<CreateStatement>();
    statement->info = std::move(info);
    return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statement));
  }
  if (or_replace) {
    throw ParserException("OR REPLACE is not supported for CREATE TABLE ... LOCATION");
  }
  if (if_not_exists) {
    throw ParserException("IF NOT EXISTS is not supported for CREATE TABLE ... LOCATION");
  }
  if (name.Path().size() < 2) {
    throw ParserException(
        "expected <schema>.<table> or <catalog>.<schema>.<table> after CREATE TABLE");
  }
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::CREATE_TABLE_LOCATION);
  AssignCatalogTableName(name, data->catalog, data->schema, data->table);
  data->location = std::move(location);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonDropDatabase(PEGTransformer& transformer,
                                                           ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::DROP_DATABASE);
  transformer.TransformOptional(list, 2, data->if_exists);
  data->name = transformer.Transform<string>(list.GetChild(3));
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonRestoreDatabase(PEGTransformer& transformer,
                                                              ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::RESTORE_DATABASE);
  transformer.TransformOptional(list, 2, data->if_exists);
  data->name = transformer.Transform<string>(list.GetChild(3));
  auto& new_name = list.Child<OptionalParseResult>(4);
  if (new_name.HasResult()) {
    data->new_name =
        transformer.Transform<string>(new_name.GetResult().Cast<ListParseResult>().GetChild(1));
  }
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonRestoreSchema(PEGTransformer& transformer,
                                                            ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::RESTORE_SCHEMA);
  transformer.TransformOptional(list, 2, data->if_exists);
  const auto name = transformer.Transform<QualifiedName>(list.GetChild(3));
  RequireNameParts(name, 2, "RESTORE SCHEMA");
  AssignCatalogSchemaName(name, data->catalog, data->schema);
  auto& new_name = list.Child<OptionalParseResult>(4);
  if (new_name.HasResult()) {
    data->new_name =
        transformer.Transform<string>(new_name.GetResult().Cast<ListParseResult>().GetChild(1));
  }
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonRestoreTable(PEGTransformer& transformer,
                                                           ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::RESTORE_TABLE);
  transformer.TransformOptional(list, 2, data->if_exists);
  const auto name = transformer.Transform<QualifiedName>(list.GetChild(3));
  RequireNameParts(name, 3, "RESTORE TABLE");
  AssignCatalogTableName(name, data->catalog, data->schema, data->table);
  auto& new_name = list.Child<OptionalParseResult>(4);
  if (new_name.HasResult()) {
    data->new_name =
        transformer.Transform<string>(new_name.GetResult().Cast<ListParseResult>().GetChild(1));
  }
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonPurgeDatabase(PEGTransformer& transformer,
                                                            ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::PURGE_DATABASE);
  transformer.TransformOptional(list, 2, data->if_exists);
  data->name = transformer.Transform<string>(list.GetChild(3));
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonPurgeSchema(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::PURGE_SCHEMA);
  transformer.TransformOptional(list, 2, data->if_exists);
  const auto name = transformer.Transform<QualifiedName>(list.GetChild(3));
  RequireNameParts(name, 2, "PURGE SCHEMA");
  AssignCatalogSchemaName(name, data->catalog, data->schema);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonPurgeTable(PEGTransformer& transformer,
                                                         ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::PURGE_TABLE);
  transformer.TransformOptional(list, 2, data->if_exists);
  const auto name = transformer.Transform<QualifiedName>(list.GetChild(3));
  RequireNameParts(name, 3, "PURGE TABLE");
  AssignCatalogTableName(name, data->catalog, data->schema, data->table);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonPurgeLocation(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw ParserException(
      "PURGE LOCATION is gone: a storage location is not an object. DROP DATABASE records the "
      "tombstone of the whole database, and PURGE DATABASE deletes the datasets it owned");
}

int64_t PartitionBoundOf(const ParsedExpression& bound) {
  if (bound.GetExpressionClass() != ExpressionClass::CONSTANT) {
    throw ParserException("ADD PARTITION bounds must be integer literals");
  }
  int64_t value = 0;
  if (!bound.Cast<ConstantExpression>().GetLiteral().TryGetInt64(value)) {
    throw ParserException("ADD PARTITION bounds must be integer literals that fit a BIGINT");
  }
  return value;
}

arena_ptr<TransformResultValue> FinalizeHyleonAlterTableAddPartition(PEGTransformer& transformer,
                                                                     ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto table = transformer.Transform<QualifiedName>(list.GetChild(2));
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::ADD_PARTITION);
  RequireNameParts(table, 3, "ALTER TABLE");
  AssignCatalogTableName(table, data->catalog, data->schema, data->table);
  data->partition_name = transformer.Transform<string>(list.GetChild(5));
  auto lower = transformer.Transform<unique_ptr<ParsedExpression>>(list.GetChild(9));
  auto upper = transformer.Transform<unique_ptr<ParsedExpression>>(list.GetChild(13));
  data->partition_lower = PartitionBoundOf(*lower);
  data->partition_upper = PartitionBoundOf(*upper);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonAlterTableSetSchema(PEGTransformer& transformer,
                                                                  ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::SET_TABLE_SCHEMA);
  const auto table = transformer.Transform<QualifiedName>(list.GetChild(2));
  const auto schema = transformer.Transform<QualifiedName>(list.GetChild(5));
  RequireNameParts(table, 3, "ALTER TABLE");
  RequireNameParts(schema, 2, "SET SCHEMA");
  AssignCatalogTableName(table, data->catalog, data->schema, data->table);
  AssignCatalogSchemaName(schema, data->target_catalog, data->target_schema);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonAlterTableSetLocation(PEGTransformer& transformer,
                                                                    ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::SET_TABLE_LOCATION);
  const auto table = transformer.Transform<QualifiedName>(list.GetChild(2));
  RequireNameParts(table, 3, "ALTER TABLE");
  AssignCatalogTableName(table, data->catalog, data->schema, data->table);
  data->location = transformer.Transform<string>(list.GetChild(5));
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonAlterTableSwapWith(PEGTransformer& transformer,
                                                                 ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::SWAP_TABLES);
  const auto table = transformer.Transform<QualifiedName>(list.GetChild(2));
  const auto target = transformer.Transform<QualifiedName>(list.GetChild(5));
  RequireNameParts(table, 3, "SWAP WITH");
  RequireNameParts(target, 3, "SWAP WITH");
  AssignCatalogTableName(table, data->catalog, data->schema, data->table);
  AssignCatalogTableName(target, data->target_catalog, data->target_schema, data->target_table);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonAlterTableEnableMemWal(PEGTransformer& transformer,
                                                                     ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::ENABLE_MEM_WAL);
  const auto table = transformer.Transform<QualifiedName>(list.GetChild(2));
  RequireNameParts(table, 3, "ALTER TABLE");
  AssignCatalogTableName(table, data->catalog, data->schema, data->table);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonAlterTableReset(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw ParserException("ALTER TABLE RESET is not supported");
}

arena_ptr<TransformResultValue> FinalizeHyleonAlterTableSetOptions(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw ParserException("ALTER TABLE SET (...) is not supported");
}

}

vector<GrammarChange> HyleonCatalogGrammarChanges() {
  vector<GrammarChange> changes;
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateDatabaseStatement <- 'CREATE' 'DATABASE' IfNotExists? Identifier ('LOCATION' "
      "StringLiteral)? WithList?",
      StartHyleonRule<FinalizeHyleonCreateDatabase>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateTableLocationStatement <- 'CREATE' OrReplace? 'TABLE' IfNotExists? "
      "QualifiedName Parens(CreateTableColumnList)? 'LOCATION' StringLiteral",
      StartHyleonRule<FinalizeHyleonCreateTableLocation>));

  changes.push_back(GrammarChange::AddRule(
      "HyleonDropDatabaseStatement <- 'DROP' 'DATABASE' IfExists? Identifier",
      StartHyleonRule<FinalizeHyleonDropDatabase>));

  changes.push_back(GrammarChange::AddRule(
      "HyleonRestoreDatabaseStatement <- 'RESTORE' 'DATABASE' IfExists? Identifier ('AS' "
      "Identifier)?",
      StartHyleonRule<FinalizeHyleonRestoreDatabase>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonRestoreSchemaStatement <- 'RESTORE' 'SCHEMA' IfExists? QualifiedName ('AS' "
      "Identifier)?",
      StartHyleonRule<FinalizeHyleonRestoreSchema>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonRestoreTableStatement <- 'RESTORE' 'TABLE' IfExists? QualifiedName ('AS' Identifier)?",
      StartHyleonRule<FinalizeHyleonRestoreTable>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonPurgeDatabaseStatement <- 'PURGE' 'DATABASE' IfExists? Identifier",
      StartHyleonRule<FinalizeHyleonPurgeDatabase>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonPurgeSchemaStatement <- 'PURGE' 'SCHEMA' IfExists? QualifiedName",
      StartHyleonRule<FinalizeHyleonPurgeSchema>));
  changes.push_back(
      GrammarChange::AddRule("HyleonPurgeTableStatement <- 'PURGE' 'TABLE' IfExists? QualifiedName",
                             StartHyleonRule<FinalizeHyleonPurgeTable>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonPurgeLocationStatement <- 'PURGE' 'LOCATION' HyleonPurgeLocationTarget?",
      StartHyleonRule<FinalizeHyleonPurgeLocation>));
  changes.push_back(GrammarChange::AddRule("HyleonPurgeLocationTarget <- StringLiteral / ColId"));

  changes.push_back(
      GrammarChange::AddRule("HyleonAlterTableAddPartitionStatement <- 'ALTER' 'TABLE' "
                             "QualifiedName 'ADD' 'PARTITION' Identifier "
                             "'VALUES' 'FROM' '(' NumberLiteral ')' 'TO' '(' NumberLiteral ')'",
                             StartHyleonRule<FinalizeHyleonAlterTableAddPartition>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterTableSetSchemaStatement <- 'ALTER' 'TABLE' QualifiedName 'SET' 'SCHEMA' "
      "QualifiedName",
      StartHyleonRule<FinalizeHyleonAlterTableSetSchema>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterTableSetLocationStatement <- 'ALTER' 'TABLE' QualifiedName 'SET' 'LOCATION' "
      "StringLiteral",
      StartHyleonRule<FinalizeHyleonAlterTableSetLocation>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterTableSwapWithStatement <- 'ALTER' 'TABLE' QualifiedName 'SWAP' 'WITH' "
      "QualifiedName",
      StartHyleonRule<FinalizeHyleonAlterTableSwapWith>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterTableEnableMemWalStatement <- 'ALTER' 'TABLE' QualifiedName 'ENABLE' 'MEM_WAL'",
      StartHyleonRule<FinalizeHyleonAlterTableEnableMemWal>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterTableSetOptionsStatement <- 'ALTER' 'TABLE' QualifiedName 'SET' RelOptionList",
      StartHyleonRule<FinalizeHyleonAlterTableSetOptions>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterTableResetStatement <- 'ALTER' 'TABLE' QualifiedName 'RESET' RelOptionList",
      StartHyleonRule<FinalizeHyleonAlterTableReset>));

  for (const auto& statement_rule :
       {"HyleonCreateTableLocationStatement", "HyleonAlterTableAddPartitionStatement",
        "HyleonAlterTableSetSchemaStatement", "HyleonAlterTableSetLocationStatement",
        "HyleonAlterTableSwapWithStatement", "HyleonAlterTableEnableMemWalStatement",
        "HyleonAlterTableSetOptionsStatement", "HyleonAlterTableResetStatement",
        "HyleonCreateDatabaseStatement", "HyleonDropDatabaseStatement",
        "HyleonRestoreDatabaseStatement", "HyleonRestoreSchemaStatement",
        "HyleonRestoreTableStatement", "HyleonPurgeDatabaseStatement", "HyleonPurgeSchemaStatement",
        "HyleonPurgeTableStatement", "HyleonPurgeLocationStatement"}) {
    changes.push_back(GrammarChange::PrependChoice("Statement", statement_rule));
  }
  return changes;
}

void EnsureLanceOwnedDatasetsRemovable(ClientContext& context,
                                       hyleon::metadata::MetadataStore& store,
                                       const std::vector<OwnedLanceDataset>& datasets) {
  (void)context;
  std::map<int64_t, std::vector<SubtreeTableRow>> grouped;
  std::map<int64_t, string> locations;
  for (const auto& item : datasets) {
    grouped[item.catalog.id].push_back({item.table, item.schema.name, item.schema.location});
    locations[item.catalog.id] = item.catalog.location;
  }
  for (const auto& [catalog_id, rows] : grouped) {
    const auto& location = locations[catalog_id];
    EnsurePurgeDatasetsAreNotRoots(store, location, rows, "drop owned", "role");
    (void)EnsureOtherObjectsDoNotNameDatasets(store, "drop owned", "role", location, rows);
  }
}

void RemoveLanceOwnedDatasets(ClientContext& context,
                              const std::vector<OwnedLanceDataset>& datasets) {
  std::map<int64_t, std::vector<SubtreeTableRow>> grouped;
  std::map<int64_t, hyleon::metadata::CatalogInfo> catalogs;
  for (const auto& item : datasets) {
    grouped[item.catalog.id].push_back({item.table, item.schema.name, item.schema.location});
    catalogs[item.catalog.id] = item.catalog;
  }
  for (const auto& [catalog_id, rows] : grouped) {
    const auto& catalog = catalogs[catalog_id];
    for (const auto& row : rows) {
      const auto path = SubtreeDatasetPath(catalog.location, row);
      if (!path.empty()) {
        LanceInvalidateDatasetCacheForPath(context, path);
        LanceInvalidateColumnStatsForPath(path);
      }
    }
    if (catalog.storage == hyleon::metadata::CatalogStorage::Local && !catalog.ReadOnly()) {
      RemoveSubtreeDatasets(context, catalog.location, rows);
    }
  }
}

}
