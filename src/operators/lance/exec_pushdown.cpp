#include "duckdb.hpp"

#include "duckdb/hyleon/storage/lance/dataset/partition_scan.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/comment_on_column_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/table_filter.hpp"

#include "duckdb/hyleon/extension/integer_value.hpp"
#include "duckdb/hyleon/extension/named_arguments.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/operators/lance/exec_ir.hpp"
#include "duckdb/hyleon/operators/lance/filter_ir.hpp"
#include "duckdb/hyleon/operators/lance/logical_exec.hpp"
#include "duckdb/hyleon/operators/lance/pushdown_guard.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/catalog/authorization.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/ffi/probe_guard.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"

#include <cmath>
#include <cstring>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include "detail/scan_internal.hpp"

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;

namespace hyleon::testing {
void LanceScanNonStandardExecAbandon(std::string& abandon_reason);
}

namespace duckdb::hyleon::operators::lance {

struct LanceExecFilterParts {
  vector<string> parts;
  vector<string> pushed_predicates;
  vector<idx_t> extra_scan_col_ids;
  string ir_message;
  string abandon_reason;
  bool ok = false;
  bool abandoned = false;
};

LanceExecFilterParts CollectLanceExecFilterParts(LogicalGet& scan_get, LanceScanBindData& scan_bind,
                                                 vector<unique_ptr<Expression>>* filter_exprs) {
  LanceExecFilterParts result;
  if (scan_get.table_filters.HasFilters()) {
    auto table_filters = ProbeLanceTableFilterIR(scan_get, scan_bind.names, scan_bind.types);
    if (!table_filters.all_filters_pushed) {
      return result;
    }
    result.parts = std::move(table_filters.parts);
    result.pushed_predicates = std::move(table_filters.pushed_predicates);
    result.extra_scan_col_ids = std::move(table_filters.column_ids);
  }

  if ((filter_exprs != nullptr) && !filter_exprs->empty()) {
    result.parts.reserve(result.parts.size() + filter_exprs->size());
    for (auto& expr : *filter_exprs) {
      if (!expr) {
        return {};
      }
      string part;
      LancePushdownVerdict verdict;
      if (!TryBuildLanceExprFilterIR(scan_get, scan_bind.names, scan_bind.types, false, *expr, part,
                                     {LancePushdownTarget::ExecMessage, &verdict})) {
        if (verdict.pushable) {
          result.abandoned = true;
          result.abandon_reason = "the filter IR encoder refused a predicate the gate accepted (" +
                                  verdict.ToString() + ")";
        }
        return result;
      }
      result.parts.push_back(std::move(part));
      result.pushed_predicates.push_back(expr->ToString());
    }
  }

  if (!scan_bind.lance_pushed_filter_ir_parts.empty()) {
    result.parts.reserve(result.parts.size() + scan_bind.lance_pushed_filter_ir_parts.size());
    for (auto& part : scan_bind.lance_pushed_filter_ir_parts) {
      result.parts.push_back(part);
    }
    result.pushed_predicates.insert(result.pushed_predicates.end(),
                                    scan_bind.pushed_predicates.begin(),
                                    scan_bind.pushed_predicates.end());
  }

  if (!result.parts.empty() && !TryEncodeLanceFilterIRMessage(result.parts, result.ir_message)) {
    result.abandoned = true;
    result.abandon_reason = "the filter IR message could not be encoded";
    return result;
  }
  result.ok = true;
  return result;
}

unique_ptr<LanceExecBindData> BuildLanceExecBind(ClientContext& context,
                                                 const LanceScanBindData& scan_bind,
                                                 const string& exec_ir, string& abandon_reason) {
  try {
    auto exec_bind = make_uniq<LanceExecBindData>();
    exec_bind->file_path = scan_bind.file_path;
    exec_bind->exec_ir = exec_ir;
    exec_bind->authorization_table_id =
        LanceAuthorizationTableId(context, scan_bind.table_entry.get());
    const auto* lance_table = dynamic_cast<const LanceTableEntry*>(scan_bind.table_entry.get());
    if (lance_table != nullptr) {
      string display_uri;
      exec_bind->dataset_entry = LanceGetOrOpenDatasetEntryForTable(
          context, *lance_table, display_uri, &exec_bind->dataset_cache_hit);
      exec_bind->file_path = display_uri;
    } else {
      exec_bind->dataset_entry =
          LanceGetOrOpenDatasetEntry(context, exec_bind->file_path, &exec_bind->dataset_cache_hit);
    }
    exec_bind->dataset = exec_bind->dataset_entry ? exec_bind->dataset_entry->Handle() : nullptr;
    if (exec_bind->dataset == nullptr) {
      throw IOException("Failed to open Lance dataset for exec pushdown: " + exec_bind->file_path +
                        LanceFormatErrorSuffix());
    }

    auto* schema_handle = lance_get_exec_schema(
        exec_bind->dataset,
        exec_bind->exec_ir.empty() ? nullptr : const_data_ptr_cast(exec_bind->exec_ir.data()),
        exec_bind->exec_ir.size());
    vector<Identifier> exec_names;
    LanceLoadArrowSchema(context, schema_handle, "Lance exec IR", exec_bind->file_path,
                         {&exec_bind->schema_root.arrow_schema, &exec_bind->arrow_table,
                          &exec_bind->names, &exec_bind->types},
                         exec_bind->types, exec_names);
    return exec_bind;
  } catch (std::exception& ex) {
    const bool exec_ir_rejected = dynamic_cast<const IOException*>(&ex) != nullptr;
    if (!exec_ir_rejected && LanceProbeRethrows(ex)) {
      throw;
    }
    abandon_reason = ex.what();
  } catch (...) {
    ::hyleon::testing::LanceScanNonStandardExecAbandon(abandon_reason);
  }
  return nullptr;
}

bool LanceExecTypesMatch(const vector<LogicalType>& exec_types,
                         const vector<LogicalType>& expected_types, string& abandon_reason) {
  if (exec_types.size() != expected_types.size()) {
    abandon_reason = "the exec plan returns " + to_string(exec_types.size()) +
                     " columns where the plan it replaces returns " +
                     to_string(expected_types.size());
    return false;
  }
  for (idx_t i = 0; i < exec_types.size(); i++) {
    if (exec_types[i] != expected_types[i]) {
      abandon_reason = "the exec plan returns " + exec_types[i].ToString() + " for column " +
                       to_string(i) + " where the plan it replaces returns " +
                       expected_types[i].ToString();
      return false;
    }
  }
  return true;
}

unique_ptr<LogicalOperator> TryLanceExecRewrite(ClientContext& context, Optimizer& optimizer,
                                                LogicalAggregate& agg_op,
                                                const LogicalOrder* order_op,
                                                const LogicalProjection* post_projection,
                                                const vector<LogicalType>& expected_types,
                                                idx_t estimated_cardinality) {
  auto abandon = [&](const string& reason) -> unique_ptr<LogicalOperator> {
    DUCKDB_LOG_WARNING(context, "Lance exec pushdown: %s", reason);
    return nullptr;
  };

  if (agg_op.children.size() != 1 || !agg_op.children[0]) {
    return nullptr;
  }

  auto scan = FindLanceScanUnder(*agg_op.children[0], true);
  if (scan.get == nullptr || scan.filters.size() > 1) {
    return nullptr;
  }
  auto& scan_get = *scan.get;
  auto& scan_bind = *scan.bind;
  auto* const filter_exprs = scan.filters.empty() ? nullptr : &scan.filters[0]->expressions;

  if (scan_get.extra_info.sample_options) {
    return nullptr;
  }

  auto filter_parts = CollectLanceExecFilterParts(scan_get, scan_bind, filter_exprs);
  if (!filter_parts.ok) {
    if (filter_parts.abandoned) {
      return abandon(filter_parts.abandon_reason);
    }
    return nullptr;
  }

  string exec_ir;
  if (!TryEncodeLanceExecIRv1(scan_get, scan_bind,
                              {filter_parts.ir_message, filter_parts.extra_scan_col_ids},
                              scan.projections, agg_op, {order_op, post_projection}, exec_ir)) {
    return abandon("the exec IR encoder could not render the aggregate plan");
  }

  string exec_ir_without_filter;
  if (!filter_parts.ir_message.empty()) {
    TryEncodeLanceExecIRv1(scan_get, scan_bind, {}, scan.projections, agg_op,
                           {order_op, post_projection}, exec_ir_without_filter);
  }

  string bind_failure;
  auto exec_bind = BuildLanceExecBind(context, scan_bind, exec_ir, bind_failure);
  if (!exec_bind) {
    return abandon(bind_failure);
  }
  exec_bind->pushed_predicates = std::move(filter_parts.pushed_predicates);
  auto exec_names = exec_bind->arrow_table.GetNames();
  auto exec_types = exec_bind->arrow_table.GetTypes();

  string type_mismatch;
  if (!LanceExecTypesMatch(exec_types, expected_types, type_mismatch)) {
    return abandon(type_mismatch);
  }

  vector<Identifier> exec_identifiers;
  exec_identifiers.reserve(exec_names.size());
  for (auto& name : exec_names) {
    exec_identifiers.emplace_back(name);
  }
  exec_bind->filter_pushed_down = !exec_ir_without_filter.empty();
  exec_bind->exec_ir_without_filter = std::move(exec_ir_without_filter);

  auto exec_get = make_uniq<LogicalGet>(
      optimizer.binder.GenerateTableIndex(), BoundTableFunction(LanceExecFunction()),
      std::move(exec_bind), exec_types, std::move(exec_identifiers));
  exec_get->parameters.push_back(Value(exec_get->bind_data->Cast<LanceExecBindData>().file_path));
  exec_get->parameters.push_back(Value::BLOB_RAW(exec_ir));

  vector<ColumnIndex> column_ids;
  column_ids.reserve(exec_types.size());
  for (idx_t i = 0; i < exec_types.size(); i++) {
    column_ids.emplace_back(NumericCast<column_t>(i));
  }
  exec_get->SetColumnIds(std::move(column_ids));
  exec_get->SetEstimatedCardinality(estimated_cardinality);

  LogicalLanceExecBindings const exec_bindings{agg_op.group_index, agg_op.aggregate_index,
                                               agg_op.groups.size()};
  auto exec = make_uniq<LogicalLanceExec>(exec_bindings, expected_types, std::move(exec_get));
  exec->SetEstimatedCardinality(estimated_cardinality);
  return exec;
}

unique_ptr<LogicalOperator> LanceExecPushdown(ClientContext& context, Optimizer& optimizer,
                                              unique_ptr<LogicalOperator> op) {
  if (op->type == LogicalOperatorType::LOGICAL_ORDER_BY) {
    auto& order = op->Cast<LogicalOrder>();
    if (op->children.size() == 1 && op->children[0]) {
      auto* child = op->children[0].get();
      const LogicalProjection* post_projection = nullptr;
      if (child->type == LogicalOperatorType::LOGICAL_PROJECTION) {
        post_projection = &child->Cast<LogicalProjection>();
        if (child->children.size() != 1 || !child->children[0]) {
          return op;
        }
        child = child->children[0].get();
      }
      if ((child != nullptr) &&
          child->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
        auto& agg = child->Cast<LogicalAggregate>();
        if (auto rewritten = TryLanceExecRewrite(context, optimizer, agg, &order, post_projection,
                                                 op->types, child->estimated_cardinality)) {
          return rewritten;
        }
      }
    }
  }

  for (auto& child : op->children) {
    child = LanceExecPushdown(context, optimizer, std::move(child));
  }

  if (op->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
    return op;
  }
  auto& agg = op->Cast<LogicalAggregate>();
  if (auto rewritten = TryLanceExecRewrite(context, optimizer, agg, nullptr, nullptr, op->types,
                                           op->estimated_cardinality)) {
    return rewritten;
  }
  return op;
}

void LanceExecPushdownOptimizer(OptimizerExtensionInput& input, unique_ptr<LogicalOperator>& plan) {
  plan = LanceExecPushdown(input.context, input.optimizer, std::move(plan));
}

}  // namespace duckdb::hyleon::operators::lance
