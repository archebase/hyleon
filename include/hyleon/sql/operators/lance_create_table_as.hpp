#pragma once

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
#include "hyleon/sql/operators/lance_sink_operator.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/registry.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/index/column_stats.hpp"
#include "hyleon/storage/index/index_incremental.hpp"
#include "hyleon/storage/io/storage_path.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/location/dataset_name.hpp"
#include "hyleon/storage/location/location_relative.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "hyleon/storage/transaction/delete.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/storage/transaction/merge.hpp"
#include "hyleon/storage/transaction/pending_transaction_entries.hpp"
#include "hyleon/storage/transaction/update.hpp"
#include "hyleon/storage/transaction/write.hpp"
#include "hyleon/storage/transaction/writer_sink.hpp"
#include "storage/catalog/catalog_helpers.hpp"
#include "storage/catalog/catalog_state.hpp"
#include "storage/catalog/lance_catalog.hpp"
#include "storage/catalog/schema_entry.hpp"

#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>

using namespace hyleon::storage;
using namespace ::hyleon::metadata;
using namespace ::duckdb;

namespace hyleon::storage {

class PhysicalLanceCreateTableAs final : public LanceSinkOperator<PhysicalLanceCreateTableAs> {
public:
  PhysicalLanceCreateTableAs(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                             LanceRestNamespaceConfig namespace_config, string table_name,
                             string writer_mode, string data_storage_version,
                             vector<string> column_names_p, vector<LogicalType> column_types_p,
                             idx_t estimated_cardinality)
      : LanceSinkOperator(physical_plan, std::move(types_p), estimated_cardinality),
        namespace_config(std::move(namespace_config)),
        table_name(std::move(table_name)),
        writer_mode(std::move(writer_mode)),
        data_storage_version(std::move(data_storage_version)),
        column_names(std::move(column_names_p)),
        column_types(std::move(column_types_p)) {}

  struct GlobalState final : public GlobalSinkState {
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
}  // namespace hyleon::storage
