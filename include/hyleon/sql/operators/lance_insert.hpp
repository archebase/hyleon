#pragma once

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

#include "hyleon/extension/session_option.hpp"
#include "hyleon/sql/operators/lance_sink_operator.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/arrow_compat.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/storage/transaction/writer_sink.hpp"

#include <cstdint>
#include <utility>

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::extension;

namespace hyleon::storage {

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

class PhysicalLanceInsert final : public LanceSinkOperator<PhysicalLanceInsert> {
public:
  static constexpr const PhysicalOperatorType kType = PhysicalOperatorType::EXTENSION;
  using GlobalState = LanceInsertGlobalState;

  PhysicalLanceInsert(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                      LanceTableEntry& table_p, vector<string> column_names_p,
                      vector<LogicalType> column_types_p, idx_t estimated_cardinality)
      : LanceSinkOperator(physical_plan, std::move(types_p), estimated_cardinality),
        table(table_p),
        column_names(std::move(column_names_p)),
        column_types(std::move(column_types_p)) {}

  unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext& context) const override {
    LanceAuthorizeTableWrite(context, table, "INSERT", "INSERT");
    return make_uniq<LanceInsertGlobalState>(table, column_names, column_types);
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

  [[nodiscard]] string GetName() const override {
    return "LanceInsert";
  }

private:
  LanceTableEntry& table;
  vector<string> column_names;
  vector<LogicalType> column_types;
};

}  // namespace hyleon::storage
