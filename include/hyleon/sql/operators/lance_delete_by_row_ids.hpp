#pragma once

#include "duckdb.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <cstdint>
#include <utility>
#include "hyleon/auth/access_control.hpp"
#include "hyleon/sql/optimizer/lance_filter_ir.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "hyleon/storage/transaction/delete.hpp"
#include "hyleon/storage/transaction/insert.hpp"

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::sql;

namespace hyleon::storage {

class LanceDeleteByRowIdsGlobalState : public GlobalSinkState {
public:
  LanceDeleteByRowIdsGlobalState() = default;

  ~LanceDeleteByRowIdsGlobalState() override {
    if (row_id_handle != nullptr) {
      lance_merge_abort(row_id_handle);
      row_id_handle = nullptr;
    }
  }

  LanceDeleteByRowIdsGlobalState(const LanceDeleteByRowIdsGlobalState&) = delete;
  LanceDeleteByRowIdsGlobalState& operator=(const LanceDeleteByRowIdsGlobalState&) = delete;
  LanceDeleteByRowIdsGlobalState(LanceDeleteByRowIdsGlobalState&&) = delete;
  LanceDeleteByRowIdsGlobalState& operator=(LanceDeleteByRowIdsGlobalState&&) = delete;

  void EnsureHandle(ClientContext& client, const LanceTableEntry& table);

public:
  mutex lock;
  string open_path;
  vector<string> option_keys;
  vector<string> option_values;
  void* row_id_handle = nullptr;
  uint64_t deleted_rows = 0;
};

struct LanceDeleteByRowIdsLocalState : public LocalSinkState {};

struct LanceDeleteByRowIdsSourceState : public GlobalSourceState {
  bool emitted = false;
};

class PhysicalLanceDeleteByRowIds final : public PhysicalOperator {
public:
  static constexpr const PhysicalOperatorType kType = PhysicalOperatorType::EXTENSION;

  PhysicalLanceDeleteByRowIds(PhysicalPlan& physical_plan, idx_t row_id_index_p,
                              vector<LogicalType> types_p, LanceTableEntry& table_p,
                              idx_t estimated_cardinality)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        table(table_p),
        row_id_index(row_id_index_p) {}

  [[nodiscard]] bool IsSink() const override {
    return true;
  }
  [[nodiscard]] bool IsSource() const override {
    return true;
  }
  [[nodiscard]] bool ParallelSink() const override {
    return true;
  }

  unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext& context) const override {
    LanceAuthorizeTableWrite(context, table, hyleon::auth::DeletePrivilege(context), "DELETE");
    return make_uniq<LanceDeleteByRowIdsGlobalState>();
  }

  unique_ptr<LocalSinkState> GetLocalSinkState(
      [[maybe_unused]] ExecutionContext& context) const override {
    return make_uniq<LanceDeleteByRowIdsLocalState>();
  }

  SinkResultType Sink(ExecutionContext& context, DataChunk& chunk,
                      OperatorSinkInput& input) const override;

  SinkCombineResultType Combine([[maybe_unused]] ExecutionContext& context,
                                [[maybe_unused]] OperatorSinkCombineInput& input) const override {
    return SinkCombineResultType::FINISHED;
  }

  SinkFinalizeType Finalize(Pipeline& pipeline, Event& event, ClientContext& context,
                            OperatorSinkFinalizeInput& input) const override;

  unique_ptr<GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] ClientContext& context) const override {
    return make_uniq<LanceDeleteByRowIdsSourceState>();
  }

  SourceResultType GetDataInternal(ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override;

  [[nodiscard]] string GetName() const override {
    return "LanceDeleteByRowIds";
  }

private:
  LanceTableEntry& table;
  idx_t row_id_index;
};

PhysicalOperator* PlanLanceDeleteByRowIds(PhysicalPlanGenerator& planner, LogicalDelete& op,
                                          LanceTableEntry& table, PhysicalOperator* prebuilt_child);

}  // namespace hyleon::storage
