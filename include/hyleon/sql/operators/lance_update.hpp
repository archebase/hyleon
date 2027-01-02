#pragma once

#include "duckdb.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception_format_value.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_update.hpp"

#include "hyleon/sql/optimizer/lance_expr_ir.hpp"
#include "hyleon/sql/optimizer/lance_filter_ir.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/scan/lance_scan_bind_data.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/storage/transaction/update.hpp"

#include <cstddef>
#include <cstdint>
#include <utility>

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::sql;

namespace hyleon::storage {

class PhysicalLanceUpdateOverwrite final : public PhysicalOperator {
public:
  static constexpr const PhysicalOperatorType kType = PhysicalOperatorType::EXTENSION;

  PhysicalLanceUpdateOverwrite(PhysicalPlan& physical_plan, vector<LogicalType> types_p,
                               LanceTableEntry& table_p, string predicate_ir_p,
                               vector<string> set_columns_p, vector<string> set_expr_irs_p,
                               idx_t estimated_cardinality)
      : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types_p),
                         estimated_cardinality),
        table(table_p),
        predicate_ir(std::move(predicate_ir_p)),
        set_columns(std::move(set_columns_p)),
        set_expr_irs(std::move(set_expr_irs_p)) {}

  [[nodiscard]] bool IsSource() const override {
    return true;
  }

  class UpdateSourceState : public GlobalSourceState {
  public:
    bool emitted = false;
    uint64_t rows_updated = 0;
  };

  unique_ptr<GlobalSourceState> GetGlobalSourceState(
      [[maybe_unused]] ClientContext& context) const override {
    return make_uniq<UpdateSourceState>();
  }

  SourceResultType GetDataInternal(ExecutionContext& context, DataChunk& chunk,
                                   OperatorSourceInput& input) const override {
    auto& state = input.global_state.Cast<UpdateSourceState>();
    if (state.emitted) {
      return SourceResultType::FINISHED;
    }
    state.emitted = true;

    LanceAuthorizeTableWrite(context.client, table, "UPDATE", "UPDATE");

    if (set_columns.size() != set_expr_irs.size()) {
      throw InternalException("Lance UPDATE has mismatched SET columns/values");
    }

    LanceReserveAppendOnlyMemWalBase(context.client, table);

    const LanceResolvedStorageOptions resolved =
        LanceResolvedStorageOptions::ForTable(context.client, table);
    string open_path = resolved.OpenPath();
    vector<string> option_keys = resolved.Keys();
    vector<string> option_values = resolved.Values();

    LanceStorageOptionPointers option_pointers(option_keys, option_values);

    vector<const char*> set_col_ptrs = LanceStringPointerArray(set_columns);
    vector<const uint8_t*> set_expr_ir_ptrs;
    vector<size_t> set_expr_ir_lens;
    set_expr_ir_ptrs.reserve(set_expr_irs.size());
    set_expr_ir_lens.reserve(set_expr_irs.size());
    for (const auto& set_expr_ir : set_expr_irs) {
      set_expr_ir_ptrs.push_back(const_data_ptr_cast(set_expr_ir.data()));
      set_expr_ir_lens.push_back(set_expr_ir.size());
    }

    void* txn = nullptr;
    uint64_t rows_updated = 0;
    const auto* predicate_ptr =
        predicate_ir.empty() ? nullptr : const_data_ptr_cast(predicate_ir.data());
    auto rc = lance_overwrite_update_transaction_with_irs_and_storage_options(
        open_path.c_str(), option_pointers.Keys(), option_pointers.Values(),
        option_pointers.Count(), predicate_ptr, predicate_ir.size(), set_col_ptrs.data(),
        set_expr_ir_ptrs.data(), set_expr_ir_lens.data(), set_columns.size(),
        kLanceDefaultMaxRowsPerFile, kLanceDefaultMaxRowsPerGroup, kLanceDefaultMaxBytesPerFile,
        LanceGetSessionHandle(context.client), &txn, &rows_updated);
    string updated_context;
    if (rows_updated != 0) {
      updated_context = StringUtil::Format(" (%llu rows updated)", rows_updated);
    }
    auto outcome = FinishLanceAppend(rc, txn, open_path, "UPDATE", updated_context);
    if (!outcome.error.empty()) {
      LanceThrowIfOptimisticConflict(outcome.error);
      throw IOException(outcome.error);
    }
    CommitOrRegisterLanceAppend(context.client, table, std::move(open_path), std::move(option_keys),
                                std::move(option_values), outcome, "modify_existing");

    state.rows_updated = rows_updated;

    LanceEmitRowCount(chunk, NumericCast<int64_t>(state.rows_updated));
    return SourceResultType::FINISHED;
  }

  [[nodiscard]] string GetName() const override {
    return "LanceUpdateOverwrite";
  }

  [[nodiscard]] InsertionOrderPreservingMap<string> ParamsToString() const override {
    InsertionOrderPreservingMap<string> result;
    result["Predicate IR Bytes"] = predicate_ir.empty() ? "0" : to_string(predicate_ir.size());
    result["SET Columns"] = StringUtil::Join(set_columns, "\n");
    result["SET Expr IR Count"] = to_string(set_expr_irs.size());
    return result;
  }

private:
  LanceTableEntry& table;
  string predicate_ir;
  vector<string> set_columns;
  vector<string> set_expr_irs;
};

}  // namespace hyleon::storage
