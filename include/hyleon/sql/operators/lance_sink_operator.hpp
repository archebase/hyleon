#pragma once

#include "duckdb/execution/physical_operator.hpp"
#include "hyleon/storage/lance_common.hpp"

namespace hyleon::storage {

template <class Derived>
class LanceSinkOperator : public duckdb::PhysicalOperator {
public:
  LanceSinkOperator(duckdb::PhysicalPlan& plan, duckdb::vector<duckdb::LogicalType> types,
                    duckdb::idx_t estimated_cardinality)
      : duckdb::PhysicalOperator(plan, duckdb::PhysicalOperatorType::EXTENSION, std::move(types),
                                 estimated_cardinality) {}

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

protected:
  struct SourceState : public duckdb::GlobalSourceState {
    bool emitted = false;
  };

  struct LocalState final : public duckdb::LocalSinkState {};

  duckdb::unique_ptr<duckdb::LocalSinkState> GetLocalSinkState(
      [[maybe_unused]] duckdb::ExecutionContext& context) const override {
    return duckdb::make_uniq<LocalState>();
  }

  duckdb::SinkCombineResultType Combine(
      [[maybe_unused]] duckdb::ExecutionContext& context,
      [[maybe_unused]] duckdb::OperatorSinkCombineInput& input) const override {
    return duckdb::SinkCombineResultType::FINISHED;
  }

  duckdb::unique_ptr<duckdb::GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] duckdb::ClientContext& context) const override {
    return duckdb::make_uniq<SourceState>();
  }

  duckdb::SourceResultType GetDataInternal([[maybe_unused]] duckdb::ExecutionContext& context,
                                           duckdb::DataChunk& chunk,
                                           duckdb::OperatorSourceInput& input) const override {
    auto& state = input.global_state.Cast<SourceState>();
    if (state.emitted) {
      return duckdb::SourceResultType::FINISHED;
    }
    state.emitted = true;

    auto& gstate = sink_state->Cast<typename Derived::GlobalState>();
    LanceEmitRowCount(chunk, duckdb::NumericCast<int64_t>(gstate.sink.RowCount()));
    return duckdb::SourceResultType::FINISHED;
  }
};

}  // namespace hyleon::storage
