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

struct LanceDeleteSourceState : public GlobalSourceState {
  bool emitted = false;
};

class PhysicalLanceDelete final : public PhysicalOperator {
public:
  static constexpr const PhysicalOperatorType kType = PhysicalOperatorType::EXTENSION;

  PhysicalLanceDelete(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                      LanceTableEntry& table_p, string filter_ir_p, idx_t estimated_cardinality)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        table(table_p),
        filter_ir(std::move(filter_ir_p)) {}

  [[nodiscard]] bool IsSource() const override {
    return true;
  }

  unique_ptr<GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] ClientContext& context) const override {
    return make_uniq<LanceDeleteSourceState>();
  }

  SourceResultType GetDataInternal(ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override {
    auto& state = input.global_state.Cast<LanceDeleteSourceState>();
    if (state.emitted) {
      return SourceResultType::FINISHED;
    }

    state.emitted = true;

    LanceAuthorizeTableWrite(context.client, table, hyleon::auth::DeletePrivilege(context.client),
                             "DELETE");

    LanceReserveAppendOnlyMemWalBase(context.client, table);

    const LanceResolvedStorageOptions resolved =
        LanceResolvedStorageOptions::ForTable(context.client, table);
    string open_path = resolved.OpenPath();
    vector<string> option_keys = resolved.Keys();
    vector<string> option_values = resolved.Values();

    LanceStorageOptionPointers option_pointers(option_keys, option_values);

    void* txn = nullptr;
    int64_t deleted_rows = 0;
    const auto* filter_ptr = filter_ir.empty() ? nullptr : const_data_ptr_cast(filter_ir.data());
    auto rc = lance_delete_transaction_with_storage_options(
        open_path.c_str(), option_pointers.Keys(), option_pointers.Values(),
        option_pointers.Count(), filter_ptr, filter_ir.size(),
        LanceGetSessionHandle(context.client), &txn, &deleted_rows);
    string deleted_context;
    if (deleted_rows != 0) {
      deleted_context = StringUtil::Format(" (%lld rows deleted)", deleted_rows);
    }

    auto outcome = FinishLanceAppend(rc, txn, open_path, "DELETE", deleted_context);
    LanceThrowIfOptimisticConflict(outcome.error);
    if (!outcome.error.empty()) {
      throw IOException(outcome.error);
    }
    CommitOrRegisterLanceAppend(context.client, table, std::move(open_path), std::move(option_keys),
                                std::move(option_values), outcome, "modify_existing");

    LanceEmitRowCount(chunk, deleted_rows);
    return SourceResultType::FINISHED;
  }

  [[nodiscard]] string GetName() const override {
    return "LanceDelete";
  }

private:
  LanceTableEntry& table;
  string filter_ir;
};
PhysicalOperator& PlanLanceDelete(ClientContext& context, PhysicalPlanGenerator& planner,
                                  LogicalDelete& op, PhysicalOperator* prebuilt_child);

}  // namespace hyleon::storage
