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
#include "hyleon/metadata/metadata_types.hpp"
#include "lance_catalog.hpp"
#include "schema_entry.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>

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

namespace {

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
  ::hyleon::metadata::TableInfo existing_row;
  if (!LanceRegistryLookupTable(registry, lance_schema.RegistrySchemaId(), table_name,
                                existing_row)) {
    ::hyleon::metadata::TableInfo tombstone;
    if (!LanceRegistryLookupDroppedTable(registry, lance_schema.RegistrySchemaId(), table_name,
                                         tombstone)) {
      return LanceCreateTableAsOutcome::CONTINUE;
    }
    if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      return LanceCreateTableAsOutcome::ReturnEmpty;
    }
    if (create_info.on_conflict != OnCreateConflict::REPLACE_ON_CONFLICT) {
      ThrowLanceTombstoneExists("table", "records the dataset at \"" + tombstone.location + "\"",
                                table_name);
    }
    existing_row = tombstone;
  } else {
    if (create_info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
      return LanceCreateTableAsOutcome::ReturnEmpty;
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
  target.dataset_path = duckdb::hyleon::storage::JoinStoragePath(
      namespace_root.root, LanceDatasetDirectoryName(table_name));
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
    return LanceCreateTableAsOutcome::ReturnEmpty;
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
}  // namespace duckdb::hyleon::storage::lance::catalog
