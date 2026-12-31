#include "hyleon/extension/positional_arguments.hpp"
#include "hyleon/sql/parser/statement_grammar.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/registry.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/exception_runner.hpp"
#include "hyleon/storage/index/column_stats.hpp"
#include "hyleon/storage/index/index_incremental.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/location/dataset_name.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
#include "hyleon/storage/transaction/writer_sink.hpp"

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

#include "hyleon/auth/access_control.hpp"

#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/sql/parser/parser_extension_plan.hpp"

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

using namespace hyleon::storage;
using namespace ::duckdb;
using namespace hyleon::sql;
using namespace hyleon::auth;
using namespace hyleon::extension;
using namespace ::hyleon::common;
using namespace ::hyleon::metadata;
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "statements_internal.hpp"

namespace hyleon::storage {

unique_ptr<GlobalTableFunctionState> HyleonCatalogStatementInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<HyleonCatalogStatementState>();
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
        catalog.name, std::string(::hyleon::metadata::NameOf(catalog.ownership)).c_str());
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
        catalog.name, std::string(::hyleon::metadata::NameOf(catalog.storage)).c_str(),
        std::string(::hyleon::metadata::NameOf(catalog.ownership)).c_str());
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

::hyleon::metadata::SchemaInfo RequireRegistrySchema(const LanceRegistryCatalog& catalog,
                                                     const string& name) {
  ::hyleon::metadata::SchemaInfo schema;
  if (!LanceRegistryFindSchema(catalog, name, schema)) {
    throw CatalogException(R"(Schema "%s" is not registered in catalog "%s")", name, catalog.name);
  }
  return schema;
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
  bind_data->catalog = hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->table = hyleon::extension::ArgumentString(input, 2, "bind");
  bind_data->retention = hyleon::extension::ArgumentInt(input, 3, "bind");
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
      bind_data->retention > ::hyleon::metadata::kMaximumStatisticsRetention) {
    throw InvalidConfigurationException(
        "statistics_retention needs a number between 0 and 100, not %lld", bind_data->retention);
  }
  const auto catalog =
      ResolveStatementCatalog(context, bind_data->catalog, LanceCatalogCapability::Write);
  const auto schema = RequireRegistrySchema(catalog, bind_data->schema);
  ::hyleon::metadata::TableInfo table;
  if (!LanceRegistryLookupTable(catalog, schema.id, bind_data->table, table)) {
    throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                         string());
  }
  RequireLanceTableOwner(context, table.id, catalog.name, schema.name, bind_data->table,
                         "ALTER TABLE ... SET (statistics_retention)");
  switch (LanceRegistryUpdateOutcome(
      LanceRegistrySetStatisticsRetention(catalog, table.id, bind_data->retention, table.version),
      bind_data->table, "ALTER TABLE ... SET (statistics_retention = ...)")) {
    case ::hyleon::metadata::TableUpdateResult::Updated:
      break;
    default:
      throw CatalogException::MissingEntry(CatalogType::TABLE_ENTRY, Identifier(bind_data->table),
                                           string());
  }
}

TableFunction HyleonInternalSetStatisticsRetentionTableFunction() {
  return TableFunction(
      "__hyleon_set_statistics_retention",
      {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT},
      HyleonSetStatisticsRetentionFunc, HyleonSetStatisticsRetentionBind,
      HyleonCatalogStatementInit);
}
}  // namespace hyleon::storage
