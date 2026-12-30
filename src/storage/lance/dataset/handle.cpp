#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/sql/uri_scheme.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/hyleon/auth/access_control.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/identifier_char.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/metadata/metadata_store.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/metadata/metadata_types.hpp"

using namespace ::hyleon::common::failure;
using namespace ::duckdb::hyleon::storage::lance::ffi;
using namespace ::duckdb::hyleon::storage::lance::sql;

namespace duckdb::hyleon::storage::lance {

void LanceRequireDataset(void* dataset, const string& display_uri) {
  if (dataset == nullptr) {
    throw IOException("Failed to open Lance dataset: " + display_uri + LanceFormatErrorSuffix());
  }
}

LanceDatasetHandle::LanceDatasetHandle(void* dataset_p, string display_uri_p)
    : dataset_(dataset_p), display_uri_(std::move(display_uri_p)) {
  LanceRequireDataset(dataset_, display_uri_);
}

LanceDatasetHandle LanceDatasetHandle::Adopt(void* dataset_p, string display_uri_p) {
  LanceDatasetHandle handle;
  handle.dataset_ = dataset_p;
  handle.display_uri_ = std::move(display_uri_p);
  return handle;
}

LanceDatasetHandle::~LanceDatasetHandle() {
  if (dataset_ != nullptr) {
    lance_close_dataset(dataset_);
  }
}

LanceDatasetHandle::LanceDatasetHandle(LanceDatasetHandle&& other) noexcept
    : dataset_(other.dataset_), display_uri_(std::move(other.display_uri_)) {
  other.dataset_ = nullptr;
}

LanceDatasetHandle& LanceDatasetHandle::operator=(LanceDatasetHandle&& other) noexcept {
  if (this != &other) {
    if (dataset_ != nullptr) {
      lance_close_dataset(dataset_);
    }
    dataset_ = other.dataset_;
    display_uri_ = std::move(other.display_uri_);
    other.dataset_ = nullptr;
  }
  return *this;
}

string UnreadableLanceDatasetError(const string& table_name, const string& error) {
  return "Table \"" + table_name +
         "\" is taken by a Lance dataset that cannot be opened: " + error +
         ". Nothing is read from it; DROP TABLE removes the dataset below the "
         "name and CREATE OR "
         "REPLACE TABLE replaces it with the table the statement describes.";
}

void AddLanceKeywordParameter(FunctionSignature& signature, const char* name, LogicalType type) {
  signature.AddKeywordOnly(Identifier(name), std::move(type), Value());
}

bool IsComputedSearchColumn(const string& name) {
  return name == "_distance" || name == "_score" || name == "_hybrid_score";
}

bool LanceFieldPathSegmentNeedsQuoting(const string& segment) {
  if (segment.empty()) {
    return true;
  }
  return std::ranges::any_of(segment,
                             [](char c) { return ::hyleon::common::text::IsIdentifierByte(c); });
}

string FormatLanceFieldPath(const vector<string>& segments) {
  if (segments.empty()) {
    throw InternalException("field path has no segments");
  }

  string out;
  for (idx_t i = 0; i < segments.size(); i++) {
    if (i > 0) {
      out.push_back('.');
    }

    const auto& segment = segments[i];
    if (!LanceFieldPathSegmentNeedsQuoting(segment)) {
      out += segment;
      continue;
    }

    out.push_back('`');
    for (auto c : segment) {
      if (c == '`') {
        out += "``";
      } else {
        out.push_back(c);
      }
    }
    out.push_back('`');
  }
  return out;
}

void CheckLanceStatementIsAutoCommit(ClientContext& context) {
  if (!context.transaction.IsAutoCommit()) {
    throw NotImplementedException("catalog DDL does not support explicit transactions yet");
  }
}

string LanceDefaultCatalogName(ClientContext& context) {
  return DatabaseManager::GetDefaultDatabase(context).GetIdentifierName();
}

string LanceDefaultSchemaName(ClientContext& context, const string& catalog) {
  auto& catalog_entry = Catalog::GetCatalog(context, Identifier(catalog));
  auto default_schema = catalog_entry.GetDefaultSchema();
  if (default_schema) {
    return default_schema->GetIdentifierName();
  }
  return {kLanceDefaultSchema};
}

QualifiedName LanceQualifyTableName(ClientContext& context, const QualifiedName& name) {
  QualifiedName qualified = name;
  if (qualified.Catalog().empty()) {
    qualified = QualifiedName(Identifier(LanceDefaultCatalogName(context)), qualified.Schema(),
                              qualified.Name());
  }
  if (qualified.Schema().empty()) {
    const CatalogEntryRetriever retriever(context);
    const Identifier& catalog = qualified.Catalog();
    const bool default_catalog = catalog.GetIdentifierName() == LanceDefaultCatalogName(context);
    Identifier schema;
    for (const auto& entry : retriever.GetSearchPath().Get()) {
      if (entry.GetSchema().empty()) {
        continue;
      }
      const bool implicit_default_database = entry.GetCatalog().empty() && default_catalog;
      if (entry.GetCatalog() != catalog && !implicit_default_database) {
        continue;
      }
      schema = entry.GetSchema();
      break;
    }
    if (schema.empty()) {
      schema = Identifier(LanceDefaultSchemaName(context, catalog.GetIdentifierName()));
    }
    qualified = QualifiedName(catalog, schema, qualified.Name());
  }
  return qualified;
}

string LanceQualifiedNameText(const QualifiedName& name) {
  return name.Catalog().GetIdentifierName() + "." + name.Schema().GetIdentifierName() + "." +
         name.Name().GetIdentifierName();
}

LanceDatasetHandle LanceOpenResolvedDataset(ClientContext& context, const string& open_path,
                                            const vector<string>& option_keys,
                                            const vector<string>& option_values) {
  auto* session = LanceGetSessionHandle(context);
  if (option_keys.empty()) {
    return LanceDatasetHandle::Adopt(lance_open_dataset_with_session(open_path.c_str(), session),
                                     open_path);
  }

  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  return LanceDatasetHandle::Adopt(lance_open_dataset_with_storage_options_and_session(
                                       open_path.c_str(), option_pointers.Keys(),
                                       option_pointers.Values(), option_pointers.Count(), session),
                                   open_path);
}

LanceDatasetHandle LanceOpenPathDataset(ClientContext& context, const string& path) {
  const LanceResolvedStorageOptions resolved(context, path);
  return LanceOpenResolvedDataset(context, resolved.OpenPath(), resolved.Keys(), resolved.Values());
}

LanceDatasetHandle LanceOpenResolvedDatasetAtVersion(ClientContext& context,
                                                     const string& open_path, uint64_t version,
                                                     const vector<string>& option_keys,
                                                     const vector<string>& option_values) {
  auto* session = LanceGetSessionHandle(context);
  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  return LanceDatasetHandle::Adopt(lance_open_dataset_at_version_with_storage_options_and_session(
                                       open_path.c_str(), version, option_pointers.Keys(),
                                       option_pointers.Values(), option_pointers.Count(), session),
                                   open_path);
}

int64_t LanceResolveTableSnapshotVersion(ClientContext& context, const LanceTableEntry& table) {
  auto* store = table.RegistryStore();
  if (table.RegistryTableId() <= 0 || store == nullptr) {
    return 0;
  }
  const int64_t snapshot_tsn = LanceEnsureTransactionSnapshot(context, table.catalog, *store);
  int64_t version =
      LanceResolveTransactionTableVersion(context, table.catalog, *store, table.RegistryTableId());
  if (version > 0) {
    return version;
  }
  if (store->VisibleDatasetVersion(table.RegistryTableId(), snapshot_tsn, version)) {
    return version;
  }
  return 0;
}

int64_t LanceDatasetLatestVersion(ClientContext& context, const string& path) {
  const LanceResolvedStorageOptions resolved(context, path);
  LanceStorageOptionPointers option_pointers(resolved.Keys(), resolved.Values());
  return lance_dataset_latest_version_with_storage_options(
      resolved.OpenPath().c_str(), option_pointers.Keys(), option_pointers.Values(),
      option_pointers.Count());
}

LanceTableEntry* TryResolveLanceTableEntry(ClientContext& context, const string& input) {
  if (input.empty() || input.find('/') != string::npos || input.find('\\') != string::npos ||
      ::hyleon::common::text::UriHasScheme(input)) {
    return nullptr;
  }

  QualifiedName qname;
  try {
    qname = QualifiedName::Parse(input);
  } catch (ParserException&) {
    return nullptr;
  } catch (...) {
    HyleonRethrowNonStandard();
  }

  EntryLookupInfo const lookup_info(CatalogType::TABLE_ENTRY, qname);
  auto entry = Catalog::GetEntry(context, lookup_info, OnEntryNotFound::RETURN_NULL);
  if (!entry) {
    return nullptr;
  }
  auto* table_entry = dynamic_cast<TableCatalogEntry*>(entry.get());
  if (table_entry == nullptr) {
    return nullptr;
  }
  return TryAsLanceTableEntry(*table_entry);
}

LanceTableEntry* TryAsLanceTableEntry(CatalogEntry& entry) {
  return dynamic_cast<LanceTableEntry*>(&entry);
}

LanceTableEntry& RequireLanceTableEntry(TableCatalogEntry& table, const char* caller) {
  auto* lance_entry = TryAsLanceTableEntry(table);
  if (lance_entry == nullptr) {
    throw InternalException("%s called for a non-Lance table", caller);
  }
  return *lance_entry;
}

void CheckLanceTableWritable(ClientContext& context, const string& input, const char* operation) {
  auto* entry = TryResolveLanceTableEntry(context, input);
  if (entry == nullptr) {
    return;
  }
  entry->CheckCatalogWritable(operation);
  RequireLanceTableOwner(
      context, entry->RegistryTableId(), entry->catalog.GetName().GetIdentifierName(),
      entry->ParentSchema().name.GetIdentifierName(), entry->name.GetIdentifierName(), operation);
}

int64_t ResolveLanceMetadataCatalogId(ClientContext& context, const string& catalog_name) {
  if (!MetadataStoreConfigured(context)) {
    return 0;
  }
  ::hyleon::metadata::CatalogInfo catalog;
  if (!GetMetadataStore(context).GetCatalog(catalog_name, catalog)) {
    return 0;
  }
  return catalog.id;
}

int64_t ResolveLanceMetadataSchemaId(ClientContext& context, const string& catalog_name,
                                     const string& schema_name) {
  if (!MetadataStoreConfigured(context)) {
    return 0;
  }
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalog(catalog_name, catalog)) {
    return 0;
  }
  ::hyleon::metadata::SchemaInfo schema;
  if (!store.GetSchema(catalog.id, schema_name, schema)) {
    return 0;
  }
  return schema.id;
}

int64_t ResolveLanceMetadataTableId(ClientContext& context, const string& catalog_name,
                                    const string& schema_name, const string& table_name) {
  if (!MetadataStoreConfigured(context)) {
    return 0;
  }
  auto& store = GetMetadataStore(context);
  ::hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalog(catalog_name, catalog)) {
    return 0;
  }
  ::hyleon::metadata::SchemaInfo schema;
  if (!store.GetSchema(catalog.id, schema_name, schema)) {
    return 0;
  }
  ::hyleon::metadata::TableInfo table;
  if (!store.GetTable(schema.id, table_name, table)) {
    return 0;
  }
  return table.id;
}

void RequireLanceSchemaCreate(ClientContext& context, int64_t schema_id, const string& catalog_name,
                              const string& schema_name, const char* action) {
  if (schema_id <= 0) {
    schema_id = ResolveLanceMetadataSchemaId(context, catalog_name, schema_name);
  }
  if (schema_id > 0) {
    duckdb::hyleon::auth::RequirePrivilege(context, "schema", schema_id, "CREATE", action);
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, action);
}

void RequireLanceCatalogCreate(ClientContext& context, int64_t catalog_id,
                               const string& catalog_name, const char* action) {
  if (catalog_id <= 0) {
    catalog_id = ResolveLanceMetadataCatalogId(context, catalog_name);
  }
  if (catalog_id > 0) {
    duckdb::hyleon::auth::RequirePrivilege(context, "catalog", catalog_id, "CREATE", action);
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, action);
}

void RequireLanceTableOwner(ClientContext& context, int64_t table_id, const string& catalog_name,
                            const string& schema_name, const string& table_name,
                            const char* action) {
  if (table_id <= 0) {
    table_id = ResolveLanceMetadataTableId(context, catalog_name, schema_name, table_name);
  }
  if (table_id > 0) {
    duckdb::hyleon::auth::RequireObjectOwner(context, "table", table_id, action);
    return;
  }
  duckdb::hyleon::auth::RequireSuperuser(context, action);
}

void RefuseCoercedColumnWrite(const LanceTableEntry& table, const char* operation) {
  if (!table.HasCoercedColumns()) {
    return;
  }
  throw NotImplementedException(
      "%s Lance table '%s' is not supported: column(s) [%s] have Arrow "
      "types DuckDB cannot represent natively, so the catalog exposes a "
      "coerced type. Writing in the coerced type would silently change "
      "the on-disk storage.",
      operation, table.name.GetIdentifierName(),
      StringUtil::Join(table.CoercedColumnNames(), ", "));
}

LanceDatasetHandle LanceOpenTableDataset(ClientContext& context, const LanceTableEntry& table,
                                         string& out_display_uri, bool at_snapshot) {
  out_display_uri = table.DatasetUri();
  if (table.IsUnreadableDataset()) {
    throw IOException(UnreadableLanceDatasetError(table.name.GetIdentifierName(),
                                                  table.UnreadableDatasetError()));
  }
  if (!table.IsNamespaceBacked()) {
    const LanceResolvedStorageOptions resolved(context, table.DatasetUri());
    vector<string> option_keys = resolved.Keys();
    vector<string> option_values = resolved.Values();
    if (at_snapshot) {
      LanceAppendTableSnapshotOptions(context, table, option_keys, option_values);
    }
    return LanceOpenResolvedDataset(context, resolved.OpenPath(), option_keys, option_values);
  }

  const auto& cfg = table.NamespaceConfig();
  if (cfg.IsDirectory()) {
    string table_uri;
    auto dataset = LanceOpenDatasetInDirNamespace(context, cfg.root, cfg.table_id, cfg.option_keys,
                                                  cfg.option_values, table_uri);
    if (!table_uri.empty()) {
      out_display_uri = table_uri;
    } else if (!cfg.display_uri.empty()) {
      out_display_uri = cfg.display_uri;
    } else {
      out_display_uri = LanceDirectoryNamespaceDatasetUri(cfg);
    }
    return dataset;
  }

  const LanceNamespaceTarget target = ResolveLanceNamespaceTarget(context, cfg.endpoint_options);

  string table_uri;
  auto dataset = LanceOpenDatasetInNamespace(context, target, cfg.table_id, table_uri);
  out_display_uri = table_uri.empty() ? ::hyleon::common::text::JoinUrlPath(
                                            cfg.endpoint_options.endpoint, cfg.table_id)
                                      : table_uri;
  return dataset;
}

namespace {

string SerializeConstraints(const vector<unique_ptr<Constraint>>& constraints) {
  string out;
  for (const auto& constraint : constraints) {
    if (constraint->type == ConstraintType::NOT_NULL) {
      continue;
    }
    if (!out.empty()) {
      out += ", ";
    }
    out += constraint->ToString();
  }
  return out;
}

void ReflectConstraints(ClientContext& context, const string& text,
                        vector<unique_ptr<Constraint>>& out_constraints) {
  if (text.empty()) {
    return;
  }
  Parser parser(context);
  parser.ParseQuery("CREATE TABLE hyleon_constraints (hyleon_dummy integer, " + text + ")");
  if (parser.statements.size() != 1 ||
      parser.statements[0]->type != StatementType::CREATE_STATEMENT) {
    throw IOException("Lance dataset stores constraints that cannot be read back: " + text);
  }
  auto& create = parser.statements[0]->Cast<CreateStatement>();
  auto& info = create.info->Cast<CreateTableInfo>();
  for (auto& constraint : info.constraints) {
    out_constraints.push_back(constraint->Copy());
  }
}

}
vector<bool> LanceColumnNullability(const ColumnList& columns,
                                    const vector<unique_ptr<Constraint>>& constraints) {
  vector<bool> nullable(columns.LogicalColumnCount(), true);
  for (const auto& constraint : constraints) {
    if (constraint->type != ConstraintType::NOT_NULL) {
      continue;
    }
    auto& not_null = constraint->Cast<NotNullConstraint>();
    if (!not_null.index.IsValid()) {
      continue;
    }
    const auto index = not_null.index.index;
    if (index < nullable.size()) {
      nullable[index] = false;
    }
  }
  return nullable;
}

void LanceApplyColumnNullability(ArrowSchema& schema, const vector<bool>& nullable) {
  if (schema.children == nullptr) {
    return;
  }
  const std::span<ArrowSchema* const> children(schema.children,
                                               static_cast<size_t>(nullable.size()));
  for (idx_t i = 0; i < nullable.size(); i++) {
    if (children[i] == nullptr || nullable[i]) {
      continue;
    }
    children[i]->flags = static_cast<int64_t>(static_cast<uint64_t>(children[i]->flags) &
                                              ~static_cast<uint64_t>(ARROW_FLAG_NULLABLE));
  }
}

vector<string> LancePrimaryKeyColumns(const vector<unique_ptr<Constraint>>& constraints) {
  vector<string> out;
  for (const auto& constraint : constraints) {
    if (constraint->type != ConstraintType::UNIQUE) {
      continue;
    }
    const auto& unique = constraint->Cast<UniqueConstraint>();
    if (!unique.IsPrimaryKey()) {
      continue;
    }
    for (const auto& column : unique.GetColumnNames()) {
      out.push_back(column.GetIdentifierName());
    }
  }
  return out;
}

string LanceMemWalCompactionOptionsJson(bool retain_source_sstables) {
  if (retain_source_sstables) {
    return ::hyleon::common::json::JsonObjectElements({{"mem_wal_compaction", "true"},
                                                       {"fragment_compaction", "false"},
                                                       {"index_maintenance", "false"},
                                                       {"retain_mem_wal_sstables", "true"}});
  }
  return ::hyleon::common::json::JsonObjectElements({{"mem_wal_compaction", "true"},
                                                     {"fragment_compaction", "false"},
                                                     {"index_maintenance", "false"}});
}

void LanceInitializeMemWalForNewTable(void* dataset, const vector<string>& primary_key_columns) {
  if (dataset == nullptr) {
    throw InternalException("Cannot initialize MemWAL on a missing Lance dataset");
  }
  if (LanceDatasetMemWalEnabled(dataset)) {
    return;
  }
  string options;
  if (primary_key_columns.empty()) {
    options = ::hyleon::common::json::JsonObjectElements(
        {{"sharding", ::hyleon::common::json::JsonObjectElements(
                          {{"kind", ::hyleon::common::json::JsonQuote("unsharded")}})}});
  } else {
    const auto sharding = ::hyleon::common::json::JsonObjectElements(
        {{"kind", ::hyleon::common::json::JsonQuote("bucket")},
         {"column", ::hyleon::common::json::JsonQuote(primary_key_columns[0])},
         {"num_buckets", std::to_string(kLanceMemWalPrimaryKeyBuckets)}});
    options = ::hyleon::common::json::JsonObjectElements(
        {{"sharding", sharding},
         {"primary_key_columns", ::hyleon::common::json::JsonQuotedArray(primary_key_columns)}});
  }
  if (lance_dataset_mem_wal_initialize(dataset, options.c_str()) != 0) {
    throw IOException("Failed to initialize MemWAL on the new Lance table" +
                      LanceFormatErrorSuffix());
  }
}

void LanceCompactMemWalBeforeIndex(void* dataset, bool retain_source_sstables) {
  if (dataset == nullptr || !LanceDatasetMemWalEnabled(dataset)) {
    return;
  }
  char* metrics = nullptr;
  const auto options = LanceMemWalCompactionOptionsJson(retain_source_sstables);
  const auto rc = lance_dataset_optimize_with_options(dataset, options.c_str(), &metrics);
  LanceFreeFfiString(metrics);
  if (rc != 0) {
    throw IOException("Failed to compact MemWAL generations before index operation" +
                      LanceFormatErrorSuffix());
  }
}

void LancePersistConstraints(void* dataset, const vector<unique_ptr<Constraint>>& constraints) {
  if (dataset == nullptr) {
    return;
  }
  const auto primary_key_columns = LancePrimaryKeyColumns(constraints);
  if (primary_key_columns.size() == 1) {
    const auto& column = primary_key_columns[0];
    const auto field_path = FormatLanceFieldPath({column});
    auto existing =
        LanceParseMetadataTsv(lance_dataset_list_field_metadata(dataset, field_path.c_str()),
                              "field metadata of primary key column \"" + column + "\"");
    const auto entry = existing.find(kLanceFieldPrimaryKeyPositionMetadataKey);
    if (entry == existing.end() || entry->second != "1") {
      if (lance_dataset_update_field_metadata(dataset, field_path.c_str(),
                                              kLanceFieldPrimaryKeyPositionMetadataKey, "1") != 0) {
        throw IOException("Failed to store the primary key position for column " + column +
                          " in the Lance dataset" + LanceFormatErrorSuffix());
      }
    }
  }
  const string text = SerializeConstraints(constraints);
  if (text.empty()) {
    return;
  }
  if (lance_dataset_update_schema_metadata(dataset, kLanceSchemaConstraintsMetadataKey,
                                           text.c_str()) != 0) {
    throw IOException("Failed to store the table constraints in the Lance dataset: " + text +
                      LanceFormatErrorSuffix());
  }
}

std::optional<string> LanceReadTableComment(void* dataset) {
  const auto table_kvs =
      LanceParseMetadataTsv(lance_dataset_list_table_metadata(dataset), "table metadata");
  const auto comment = table_kvs.find(kLanceCommentMetadataKey);
  if (comment == table_kvs.end()) {
    return std::nullopt;
  }
  return comment->second;
}

unordered_map<string, string> LanceReadColumnMetadata(void* dataset, const string& column) {
  return LanceParseMetadataTsv(lance_dataset_list_field_metadata(dataset, column.c_str()),
                               "field metadata of column \"" + column + "\"");
}

std::optional<string> LanceReadColumnComment(void* dataset, const string& column) {
  const auto kvs = LanceReadColumnMetadata(dataset, column);
  const auto comment = kvs.find(kLanceCommentMetadataKey);
  if (comment == kvs.end()) {
    return std::nullopt;
  }
  return comment->second;
}

void LanceApplyTableCommentMetadata(void* dataset, CatalogEntry& entry) {
  if (const auto comment = LanceReadTableComment(dataset)) {
    entry.comment = Value(*comment);
  }
}

namespace {

string LanceCommentText(const Value& comment) {
  if (comment.IsNull()) {
    return {};
  }
  return comment.DefaultCastAs(LogicalType::VARCHAR).GetValue<string>();
}

}
void LanceUpdateTableComment(void* dataset, const string& display_uri, const Value& comment) {
  const string text = LanceCommentText(comment);
  const int32_t rc = lance_dataset_update_table_metadata(dataset, kLanceCommentMetadataKey,
                                                         comment.IsNull() ? nullptr : text.c_str());
  if (rc != 0) {
    throw IOException("Failed to update table comment in Lance dataset: " + display_uri +
                      LanceFormatErrorSuffix());
  }
}

void LanceUpdateColumnComment(void* dataset, const string& display_uri, const string& column,
                              const Value& comment) {
  const string text = LanceCommentText(comment);
  const int32_t rc = lance_dataset_update_field_metadata(
      dataset, column.c_str(), kLanceCommentMetadataKey, comment.IsNull() ? nullptr : text.c_str());
  if (rc != 0) {
    throw IOException("Failed to update column comment in Lance dataset: " + display_uri +
                      LanceFormatErrorSuffix());
  }
}

namespace {

void PopulateColumnsFromArrowTable(ClientContext& context, ArrowTableSchema& arrow_table,
                                   ArrowSchema& schema, void* dataset, ColumnList& out_columns,
                                   vector<unique_ptr<Constraint>>* out_constraints) {
  const auto names = arrow_table.GetNames();
  const auto types = arrow_table.GetTypes();
  if (names.size() != types.size()) {
    throw InternalException("Arrow table schema returned mismatched names/types sizes");
  }

  out_columns = ColumnList();
  if (out_constraints != nullptr) {
    out_constraints->clear();
  }
  const std::span<ArrowSchema* const> children(schema.children, static_cast<size_t>(names.size()));
  for (idx_t i = 0; i < names.size(); i++) {
    if (names[i] == kLanceRowIdColumnName) {
      continue;
    }
    ColumnDefinition col(Identifier(names[i]), types[i]);
    if (dataset != nullptr) {
      auto kvs = LanceParseMetadataTsv(lance_dataset_list_field_metadata(dataset, names[i].c_str()),
                                       "field metadata of column \"" + names[i] + "\"");
      auto comment_it = kvs.find(kLanceCommentMetadataKey);
      if (comment_it != kvs.end()) {
        col.SetComment(Value(comment_it->second));
      }
      auto default_it = kvs.find(kLanceFieldDefaultExprMetadataKey);
      if (default_it != kvs.end()) {
        Parser parser(context);
        auto default_exprs = parser.ParseExpressionList(default_it->second);
        if (default_exprs.size() != 1) {
          throw IOException("Lance field '%s' stores an invalid DuckDB default expression",
                            names[i]);
        }
        col.SetDefaultValue(std::move(default_exprs[0]));
      }
    }
    out_columns.AddColumn(std::move(col));

    if (out_constraints != nullptr) {
      auto* child = children[i];
      if ((child != nullptr) &&
          (static_cast<uint64_t>(child->flags) & static_cast<uint64_t>(ARROW_FLAG_NULLABLE)) == 0) {
        out_constraints->push_back(make_uniq<NotNullConstraint>(LogicalIndex(i)));
      }
    }
  }

  if (dataset != nullptr && out_constraints != nullptr) {
    auto kvs =
        LanceParseMetadataTsv(lance_dataset_list_schema_metadata(dataset), "schema metadata");
    auto constraints = kvs.find(kLanceSchemaConstraintsMetadataKey);
    if (constraints != kvs.end()) {
      ReflectConstraints(context, constraints->second, *out_constraints);
    }
  }
}

void PopulateColumnsFromArrowSchema(ClientContext& context, ArrowSchema& schema, void* dataset,
                                    ColumnList& out_columns,
                                    vector<unique_ptr<Constraint>>* out_constraints,
                                    vector<string>* out_coerced_columns) {
  auto coerced = LanceCoerceArrowSchemaForDuckDB(schema);
  if (out_coerced_columns != nullptr) {
    *out_coerced_columns = std::move(coerced);
  }

  ArrowTableSchema arrow_table;
  ArrowTableFunction::PopulateArrowTableSchema(context, arrow_table, schema);
  PopulateColumnsFromArrowTable(context, arrow_table, schema, dataset, out_columns,
                                out_constraints);
}

}
void LancePopulateColumnsFromDataset(ClientContext& context, void* dataset, ColumnList& out_columns,
                                     vector<unique_ptr<Constraint>>* out_constraints,
                                     vector<string>* out_coerced_columns) {
  OwnedArrowSchema schema_root;
  ArrowTableSchema arrow_table;
  vector<string> column_names;
  vector<LogicalType> column_types;
  vector<Identifier> names;
  vector<string> coerced_columns;
  LanceLoadArrowSchema(context, lance_get_schema_for_scan(dataset), "Lance", {},
                       {&schema_root.arrow_schema, &arrow_table, &column_names, &column_types, true,
                        &coerced_columns},
                       column_types, names);
  if (out_coerced_columns != nullptr) {
    *out_coerced_columns = std::move(coerced_columns);
  }
  PopulateColumnsFromArrowTable(context, arrow_table, schema_root.arrow_schema, dataset,
                                out_columns, out_constraints);
}

void LancePopulateColumnsFromArrowSchema(ClientContext& context, ArrowSchema& schema,
                                         ColumnList& out_columns,
                                         vector<string>* out_coerced_columns) {
  PopulateColumnsFromArrowSchema(context, schema, nullptr, out_columns, nullptr,
                                 out_coerced_columns);
}

}
