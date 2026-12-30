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
#include "hyleon/common/detail/statement_grammar.hpp"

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
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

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
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "statements_internal.hpp"

namespace duckdb::hyleon::storage::lance::catalog {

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
  bind_data->catalog = duckdb::hyleon::extension::ArgumentString(input, 0, "bind");
  bind_data->schema = duckdb::hyleon::extension::ArgumentString(input, 1, "bind");
  bind_data->table = duckdb::hyleon::extension::ArgumentString(input, 2, "bind");
  bind_data->retention = duckdb::hyleon::extension::ArgumentInt(input, 3, "bind");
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

namespace {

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
    case HyleonCatalogStmtKind::CreateDatabase:
      result.function = HyleonInternalCreateDatabaseTableFunction();
      result.parameters = {Value(parse_data->name), Value(parse_data->uri),
                           Value::BOOLEAN(parse_data->read_only),
                           Value::BOOLEAN(parse_data->if_not_exists), Value(parse_data->endpoint)};
      break;
    case HyleonCatalogStmtKind::DropDatabase:
      result.function = HyleonInternalDropDatabaseTableFunction();
      result.parameters = {Value(parse_data->name), Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::RestoreDatabase:
      result.function = HyleonInternalRestoreDatabaseTableFunction();
      result.parameters = {Value(parse_data->name), Value(parse_data->new_name),
                           Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::PurgeDatabase:
      result.function = HyleonInternalPurgeDatabaseTableFunction();
      result.parameters = {Value(parse_data->name), Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::CreateTableLocation:
      result.function = HyleonInternalRegisterTableTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value(parse_data->location)};
      break;
    case HyleonCatalogStmtKind::RestoreTable:
      result.function = HyleonInternalRestoreTableTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value(parse_data->new_name),
                           Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::PurgeTable:
      result.function = HyleonInternalPurgeTableTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::RestoreSchema:
      result.function = HyleonInternalRestoreSchemaTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->new_name), Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::PurgeSchema:
      result.function = HyleonInternalPurgeSchemaTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value::BOOLEAN(parse_data->if_exists)};
      break;
    case HyleonCatalogStmtKind::SwapTables:
      result.function = HyleonInternalSwapTablesTableFunction();
      result.parameters = {Value(parse_data->catalog),       Value(parse_data->schema),
                           Value(parse_data->table),         Value(parse_data->target_catalog),
                           Value(parse_data->target_schema), Value(parse_data->target_table)};
      break;
    case HyleonCatalogStmtKind::SetTableLocation:
      result.function = HyleonInternalSetTableLocationTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value(parse_data->location)};
      break;
    case HyleonCatalogStmtKind::SetTableSchema:
      result.function = HyleonInternalSetTableSchemaTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value(parse_data->target_catalog),
                           Value(parse_data->target_schema)};
      break;
    case HyleonCatalogStmtKind::SetStatisticsRetention:
      result.function = HyleonInternalSetStatisticsRetentionTableFunction();
      result.parameters = {Value(parse_data->catalog), Value(parse_data->schema),
                           Value(parse_data->table), Value::BIGINT(parse_data->retention)};
      break;
    case HyleonCatalogStmtKind::AddPartition:
      result.function = HyleonInternalAddPartitionTableFunction();
      result.parameters = {Value(parse_data->catalog),
                           Value(parse_data->schema),
                           Value(parse_data->table),
                           Value(parse_data->partition_name),
                           Value::BIGINT(parse_data->partition_lower),
                           Value::BIGINT(parse_data->partition_upper),
                           Value("")};
      break;
    case HyleonCatalogStmtKind::EnableMemWal:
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

void InitializeHyleonCatalogPlan() {
  duckdb::hyleon::extension::InstallStatementParserExtension(
      duckdb::hyleon::extension::StatementParserExtension(HyleonCatalogPlan), HyleonCatalogPlan);
}

namespace {

ParserExtension HyleonCatalogParserExtension() {
  return duckdb::hyleon::extension::StatementParserExtension(HyleonCatalogPlan);
}

}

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
    const auto option = ::hyleon::common::text::UnfoldAscii(key);
    if (option == "READ_ONLY") {
      if (value.type().id() == LogicalTypeId::BOOLEAN) {
        data.read_only = value.GetValue<bool>();
        continue;
      }
      const auto parsed = ::hyleon::common::text::ParseBoolTextOption(value.ToString());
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::CreateDatabase);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::CreateTableLocation);
  AssignCatalogTableName(name, data->catalog, data->schema, data->table);
  data->location = std::move(location);
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonDropDatabase(PEGTransformer& transformer,
                                                           ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::DropDatabase);
  transformer.TransformOptional(list, 2, data->if_exists);
  data->name = transformer.Transform<string>(list.GetChild(3));
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonRestoreDatabase(PEGTransformer& transformer,
                                                              ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::RestoreDatabase);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::RestoreSchema);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::RestoreTable);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::PurgeDatabase);
  transformer.TransformOptional(list, 2, data->if_exists);
  data->name = transformer.Transform<string>(list.GetChild(3));
  return HyleonExtensionStatementResult(transformer, HyleonCatalogParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonPurgeSchema(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::PurgeSchema);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::PurgeTable);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::AddPartition);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::SetTableSchema);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::SetTableLocation);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::SwapTables);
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
  auto data = make_uniq<HyleonCatalogParseData>(HyleonCatalogStmtKind::EnableMemWal);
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

}  // namespace duckdb::hyleon::storage::lance::catalog

namespace hyleon::common::detail {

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

}  // namespace hyleon::common::detail
