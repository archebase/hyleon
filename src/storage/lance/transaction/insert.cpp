#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"

#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/storage/lance/catalog/authorization.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/writer_sink.hpp"

#include <cstdint>
#include <utility>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::transaction {}
using namespace duckdb::hyleon::storage::lance::transaction;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::storage::lance::transaction {

LanceFinishOutcome FinishLanceAppend(int32_t rc, void* transaction, const string& dataset_uri,
                                     const string& statement, const string& error_context) {
  if (rc == LANCE_STATUS_EMPTY) {
    return {};
  }
  if (rc != 0) {
    return {nullptr, "Failed to finish Lance " + statement + " transaction for '" + dataset_uri +
                         "'" + LanceFormatErrorSuffix()};
  }
  if (transaction == nullptr) {
    return {nullptr, "Failed to finish Lance " + statement + " transaction for '" + dataset_uri +
                         "': no pending transaction" + error_context};
  }
  return {transaction, string()};
}

void CommitOrRegisterLanceAppend(ClientContext& context, const LanceTableEntry& table,
                                 string dataset_uri, vector<string> option_keys,
                                 vector<string> option_values, const LanceFinishOutcome& outcome,
                                 const string& write_mode) {
  if (outcome.transaction == nullptr) {
    return;
  }
  auto cache_key = LanceBuildDatasetCacheKeyForTable(context, table);
  if (!context.transaction.IsAutoCommit() && table.RegistryTableId() > 0 &&
      table.RegistryStore() != nullptr) {
    PublishLanceExplicitAppend(context, table.catalog, std::move(dataset_uri),
                               std::move(option_keys), std::move(option_values),
                               std::move(cache_key), outcome.transaction, table.RegistryTableId(),
                               table.RegistryStore(), write_mode, table.DisplayUri());
    return;
  }
  RegisterLancePendingAppend(context, table.catalog, std::move(dataset_uri), std::move(option_keys),
                             std::move(option_values), std::move(cache_key), outcome.transaction,
                             table.RegistryTableId(), table.RegistryStore(), write_mode,
                             table.DisplayUri());
}

struct LanceInsertGlobalState : public GlobalSinkState {
  explicit LanceInsertGlobalState(const LanceTableEntry& table_p, vector<string> column_names_p,
                                  vector<LogicalType> column_types_p)
      : table(&table_p), sink(std::move(column_names_p), std::move(column_types_p)) {}

  mutex lock;

  const LanceTableEntry* table = nullptr;
  string display_uri;
  string open_path;
  vector<string> option_keys;
  vector<string> option_values;

  LanceWriterSink sink;

  ~LanceInsertGlobalState() override = default;

  LanceInsertGlobalState(const LanceInsertGlobalState&) = delete;
  LanceInsertGlobalState& operator=(const LanceInsertGlobalState&) = delete;
  LanceInsertGlobalState(LanceInsertGlobalState&&) = delete;
  LanceInsertGlobalState& operator=(LanceInsertGlobalState&&) = delete;
};

struct LanceInsertLocalState : public LocalSinkState {};

class PhysicalLanceInsert final : public PhysicalOperator {
public:
  static constexpr const PhysicalOperatorType kType = PhysicalOperatorType::EXTENSION;

  PhysicalLanceInsert(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                      LanceTableEntry& table_p, vector<string> column_names_p,
                      vector<LogicalType> column_types_p, idx_t estimated_cardinality)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        table(table_p),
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

  unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext& context) const override {
    LanceAuthorizeTableWrite(context, table, "INSERT", "INSERT");
    return make_uniq<LanceInsertGlobalState>(table, column_names, column_types);
  }

  unique_ptr<LocalSinkState> GetLocalSinkState(
      [[maybe_unused]] ExecutionContext& context) const override {
    return make_uniq<LanceInsertLocalState>();
  }

  SinkResultType Sink(ExecutionContext& context, DataChunk& chunk,
                      OperatorSinkInput& input) const override {
    if (chunk.size() == 0) {
      return SinkResultType::NEED_MORE_INPUT;
    }

    auto& gstate = input.global_state.Cast<LanceInsertGlobalState>();
    lock_guard<mutex> const guard(gstate.lock);

    if (!gstate.sink.IsOpen()) {
      gstate.sink.BuildSchema(context.client);

      if (gstate.table == nullptr) {
        throw InternalException("Lance INSERT missing table reference");
      }
      LanceApplyColumnNullability(
          gstate.sink.Schema(),
          LanceColumnNullability(gstate.table->GetColumns(), gstate.table->GetConstraints()));
      const LanceResolvedStorageOptions resolved =
          LanceResolvedStorageOptions::ForTable(context.client, *gstate.table);
      gstate.display_uri = resolved.DisplayUri();
      gstate.open_path = resolved.OpenPath();
      gstate.option_keys = resolved.Keys();
      gstate.option_values = resolved.Values();

      gstate.sink.Open(context.client, gstate.open_path, "append", gstate.option_keys,
                       gstate.option_values, {nullptr, true, true}, {});
    }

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
    auto& gstate = input.global_state.Cast<LanceInsertGlobalState>();
    LanceFinishOutcome outcome;

    {
      lock_guard<mutex> const guard(gstate.lock);
      if (!gstate.sink.IsOpen()) {
        return SinkFinalizeType::READY;
      }
      void* txn = nullptr;
      auto rc = gstate.sink.FinishUncommitted(&txn);
      outcome = FinishLanceAppend(rc, txn, gstate.open_path, "append", "");
      if (!outcome.error.empty()) {
        throw IOException(outcome.error);
      }
    }

    CommitOrRegisterLanceAppend(context, table, std::move(gstate.open_path),
                                std::move(gstate.option_keys), std::move(gstate.option_values),
                                outcome, "append_only");
    return SinkFinalizeType::READY;
  }

  class LanceInsertSourceState : public GlobalSourceState {
  public:
    bool emitted = false;
  };

  unique_ptr<GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] ClientContext& context) const override {
    return make_uniq<LanceInsertSourceState>();
  }

  SourceResultType GetDataInternal([[maybe_unused]] ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override {
    auto& state = input.global_state.Cast<LanceInsertSourceState>();
    if (state.emitted) {
      return SourceResultType::FINISHED;
    }
    state.emitted = true;

    auto& gstate = sink_state->Cast<LanceInsertGlobalState>();
    LanceEmitRowCount(chunk, NumericCast<int64_t>(gstate.sink.RowCount()));
    return SourceResultType::FINISHED;
  }

  [[nodiscard]] string GetName() const override {
    return "LanceInsert";
  }

private:
  LanceTableEntry& table;
  vector<string> column_names;
  vector<LogicalType> column_types;
};

namespace {

bool StrictUniqueEnabled(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionFlag(context, LANCE_OPTIONS(),
                                                   kLanceStrictUniqueSetting);
}

string UniqueConstraintKeyColumns(const TableCatalogEntry& table, const UniqueConstraint& unique) {
  vector<string> names;
  for (auto index : unique.GetLogicalIndexes(table.GetColumns())) {
    names.push_back(table.GetColumns().GetColumn(index).Name().GetIdentifierName());
  }
  return StringUtil::Join(names, ", ");
}

void RefuseUncheckedAppend(ClientContext& context, const TableCatalogEntry& table) {
  if (!StrictUniqueEnabled(context)) {
    return;
  }
  for (const auto& constraint : table.GetConstraints()) {
    if (constraint->type != ConstraintType::UNIQUE) {
      continue;
    }
    auto& unique = constraint->Cast<UniqueConstraint>();
    const string key_columns = UniqueConstraintKeyColumns(table, unique);
    throw NotImplementedException(
        "INSERT into Lance table '%s' is refused while %s is on: the table declares %s (%s), which "
        "an append cannot check; state the conflict handling with ON CONFLICT (%s) DO UPDATE or DO "
        "NOTHING, or SET %s = false",
        table.name.GetIdentifierName(), kLanceStrictUniqueSetting,
        unique.IsPrimaryKey() ? "PRIMARY KEY" : "UNIQUE", key_columns, key_columns,
        kLanceStrictUniqueSetting);
  }
}

}

PhysicalOperator& PlanLanceInsertAppend(ClientContext& context, PhysicalPlanGenerator& planner,
                                        LogicalInsert& op, optional_ptr<PhysicalOperator> plan) {
  if (op.return_chunk) {
    throw NotImplementedException("Lance INSERT does not support RETURNING yet");
  }
  if (op.on_conflict_info.action_type != OnConflictAction::THROW) {
    throw NotImplementedException("Lance INSERT does not support ON CONFLICT");
  }
  if (!plan) {
    throw InternalException("Lance INSERT requires a child plan");
  }

  if (!op.column_index_map.empty()) {
    plan = planner.ResolveDefaultsProjection(op, *plan);
  }

  auto* lance_table = &RequireLanceTableEntry(op.table, "PlanLanceInsertAppend");
  RefuseCoercedColumnWrite(*lance_table, "INSERT into");
  RefuseUncheckedAppend(context, *lance_table);

  vector<string> column_names;
  vector<LogicalType> column_types;
  for (const auto& col : op.table.GetColumns().Physical()) {
    column_names.push_back(col.Name().GetIdentifierName());
    column_types.push_back(col.Type());
  }

  auto& insert =
      planner.Make<PhysicalLanceInsert>(op.types, *lance_table, std::move(column_names),
                                        std::move(column_types), op.estimated_cardinality);
  insert.children.push_back(*plan);
  return insert;
}

}
