#include <cstdint>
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
#include <cstddef>
#include <cstring>
#include <optional>
#include <ranges>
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

namespace duckdb::hyleon::operators::lance {

bool TryParseConstantLimitOffset(const LogicalLimit& limit_op, optional_idx& out_limit,
                                 idx_t& out_offset) {
  auto limit_type = limit_op.limit_val.Type();
  switch (limit_type) {
    case LimitNodeType::UNSET:
      out_limit.SetInvalid();
      break;
    case LimitNodeType::CONSTANT_VALUE:
      out_limit = optional_idx(limit_op.limit_val.GetConstantValue());
      break;
    default:
      return false;
  }

  auto offset_type = limit_op.offset_val.Type();
  switch (offset_type) {
    case LimitNodeType::UNSET:
      out_offset = 0;
      break;
    case LimitNodeType::CONSTANT_VALUE:
      out_offset = limit_op.offset_val.GetConstantValue();
      break;
    default:
      return false;
  }
  return true;
}

bool IsLanceScanTableFunction(const BoundTableFunction& fn) {
  return fn.GetName() == "__lance_scan" || fn.GetName() == "__lance_table_scan" ||
         fn.GetName() == "__lance_namespace_scan";
}

bool IsLanceRowIdScanColumn(const LogicalGet& get, idx_t column_index) {
  const auto& col_ids = get.GetColumnIds();
  if (column_index >= col_ids.size()) {
    return false;
  }
  auto col_id = col_ids[column_index].GetPrimaryIndex();
  return col_id == COLUMN_IDENTIFIER_ROW_ID || IsLanceVirtualRowIdColumnId(col_id);
}

bool IsLanceRowIdExpression(const LogicalGet& get, const Expression& candidate) {
  switch (candidate.GetExpressionClass()) {
    case ExpressionClass::BOUND_COLUMN_REF: {
      const auto& binding = candidate.Cast<BoundColumnRefExpression>().Binding();
      return binding.table_index == get.table_index &&
             IsLanceRowIdScanColumn(get, binding.column_index);
    }
    case ExpressionClass::BOUND_REF:
      return IsLanceRowIdScanColumn(get, candidate.Cast<BoundReferenceExpression>().Index());
    default:
      return false;
  }
}

uint64_t ParseLanceRowId(const Value& value) {
  uint64_t row_id = 0;
  if (!TryParseRowIdValue(value, row_id)) {
    throw InvalidInputException(kLanceRowidPointLookupError);
  }
  return row_id;
}

bool ExtractRowIdList(const LogicalGet& get, const BoundOperatorExpression& op,
                      vector<uint64_t>& out_row_ids) {
  const auto& children = op.GetChildren();
  if (children.size() <= 1 || !children[0] || !IsLanceRowIdExpression(get, *children[0])) {
    return false;
  }
  out_row_ids.clear();
  out_row_ids.reserve(children.size() - 1);
  for (idx_t i = 1; i < children.size(); i++) {
    const auto& child = children[i];
    if (!child || child->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
      return false;
    }
    out_row_ids.push_back(ParseLanceRowId(child->Cast<BoundConstantExpression>().GetValue()));
  }
  return true;
}

std::optional<uint64_t> ExtractEqualityRowId(const LogicalGet& get, const Expression& candidate) {
  if (candidate.GetExpressionType() != ExpressionType::COMPARE_EQUAL ||
      !BoundComparisonExpression::IsComparison(candidate)) {
    return std::nullopt;
  }
  const auto& cmp = candidate.Cast<BoundFunctionExpression>();
  const auto& left = BoundComparisonExpression::Left(cmp);
  const auto& right = BoundComparisonExpression::Right(cmp);
  const auto* constant = static_cast<const Expression*>(nullptr);
  if (IsLanceRowIdExpression(get, left) &&
      right.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
    constant = &right;
  } else if (IsLanceRowIdExpression(get, right) &&
             left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
    constant = &left;
  }
  if (constant == nullptr) {
    return std::nullopt;
  }
  return ParseLanceRowId(constant->Cast<BoundConstantExpression>().GetValue());
}

bool ExtractDisjunctionRowIds(const LogicalGet& get, const Expression& expr,
                              vector<uint64_t>& out_row_ids) {
  out_row_ids.clear();
  vector<const Expression*> stack;
  stack.push_back(&expr);
  while (!stack.empty()) {
    const auto* current = stack.back();
    stack.pop_back();
    if (current == nullptr) {
      continue;
    }
    if (current->GetExpressionType() == ExpressionType::CONJUNCTION_OR &&
        current->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
      const auto& children = current->Cast<BoundConjunctionExpression>().GetChildren();
      for (const auto& child : std::ranges::reverse_view(children)) {
        stack.push_back(child.get());
      }
      continue;
    }
    const auto row_id = ExtractEqualityRowId(get, *current);
    if (!row_id) {
      return false;
    }
    out_row_ids.push_back(*row_id);
  }
  return !out_row_ids.empty();
}

bool TryExtractTakeRowIdsFromExpression(const LogicalGet& get, const Expression& expr,
                                        vector<uint64_t>& out_row_ids) {
  if (expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
      expr.GetExpressionType() == ExpressionType::COMPARE_IN) {
    return ExtractRowIdList(get, expr.Cast<BoundOperatorExpression>(), out_row_ids);
  }
  if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
      expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
    return ExtractDisjunctionRowIds(get, expr, out_row_ids);
  }
  return false;
}

LanceScanBindData* LanceScanBindOf(LogicalGet& get) {
  if (!IsLanceScanTableFunction(get.function) || !get.bind_data) {
    return nullptr;
  }
  return &get.bind_data->Cast<LanceScanBindData>();
}

LanceScanUnder FindLanceScanUnder(LogicalOperator& top, bool through_filters) {
  LanceScanUnder result;
  auto* node = &top;
  while (node->type == LogicalOperatorType::LOGICAL_PROJECTION ||
         (through_filters && node->type == LogicalOperatorType::LOGICAL_FILTER)) {
    if (node->children.size() != 1 || !node->children[0]) {
      return result;
    }
    if (node->type == LogicalOperatorType::LOGICAL_FILTER) {
      result.filters.push_back(&node->Cast<LogicalFilter>());
    } else {
      result.projections.push_back(&node->Cast<LogicalProjection>().expressions);
    }
    node = node->children[0].get();
  }
  if (node->type != LogicalOperatorType::LOGICAL_GET) {
    return result;
  }
  auto& get = node->Cast<LogicalGet>();
  result.bind = LanceScanBindOf(get);
  if (result.bind == nullptr) {
    return result;
  }
  result.get = &get;
  return result;
}

unique_ptr<LogicalOperator> RewriteLanceRowIdInGet(unique_ptr<LogicalOperator> op) {
  auto& get = op->Cast<LogicalGet>();
  auto* scan_bind = LanceScanBindOf(get);
  if (scan_bind == nullptr || scan_bind->mem_wal_enabled) {
    return op;
  }

  column_t filter_col_id = kLanceColumnIdentifierRowId;
  auto filter_index = ProjectionIndex(filter_col_id);
  auto filter_ptr = get.table_filters.TryGetFilterByColumnIndex(filter_index);
  if (!filter_ptr) {
    for (auto& entry : get.table_filters) {
      if (entry.GetIndex().GetIndexUnsafe() == COLUMN_IDENTIFIER_ROW_ID) {
        filter_col_id = COLUMN_IDENTIFIER_ROW_ID;
        filter_index = entry.GetIndex();
        filter_ptr = &entry.Filter();
        break;
      }
    }
  }
  if (!filter_ptr) {
    return op;
  }

  vector<uint64_t> row_ids;
  bool const can_take = scan_bind->take_row_ids.empty() &&
                        TryExtractTakeRowIdsFromFilter(*filter_ptr, row_ids) && !row_ids.empty();
  if (can_take) {
    scan_bind->take_row_ids = std::move(row_ids);
    get.table_filters.RemoveFilterByColumnIndex(filter_index);
    return op;
  }

  const auto& col_ids = get.GetColumnIds();
  optional_idx col_pos = optional_idx::Invalid();
  for (idx_t i = 0; i < col_ids.size(); i++) {
    if (col_ids[i].GetPrimaryIndex() == filter_col_id) {
      col_pos = optional_idx(i);
      break;
    }
  }
  if (!col_pos.IsValid()) {
    throw InternalException("Lance scan found a rowid table filter without a rowid column");
  }

  auto col_type =
      filter_col_id == COLUMN_IDENTIFIER_ROW_ID ? LogicalType::ROW_TYPE : LogicalType::UBIGINT;
  auto colref = make_uniq<BoundColumnRefExpression>(
      col_type, ColumnBinding(get.table_index, ProjectionIndex(col_pos.GetIndex())));
  auto filter_expr = filter_ptr->ToExpression(*colref);
  get.table_filters.RemoveFilterByColumnIndex(filter_index);

  auto estimated = op->estimated_cardinality;
  auto filter = make_uniq<LogicalFilter>();
  filter->expressions.push_back(std::move(filter_expr));
  filter->children.push_back(std::move(op));
  filter->estimated_cardinality = estimated;
  return filter;
}

unique_ptr<LogicalOperator> RewriteLanceRowIdInFilter(unique_ptr<LogicalOperator> op) {
  auto& filter_op = op->Cast<LogicalFilter>();
  auto scan = FindLanceScanUnder(*op->children[0], false);
  if (scan.get == nullptr) {
    return op;
  }

  auto& get = *scan.get;
  auto& scan_bind = *scan.bind;
  if (scan_bind.mem_wal_enabled) {
    return op;
  }

  vector<uint64_t> row_ids;
  idx_t idx = 0;
  bool found = false;
  for (idx_t i = 0; i < filter_op.expressions.size(); i++) {
    auto* expr = filter_op.expressions[i].get();
    if (expr == nullptr) {
      continue;
    }
    if (TryExtractTakeRowIdsFromExpression(get, *expr, row_ids)) {
      found = true;
      idx = i;
      break;
    }
  }
  if (!found) {
    return op;
  }

  scan_bind.take_row_ids = row_ids;
  filter_op.expressions.erase(filter_op.expressions.begin() + NumericCast<std::ptrdiff_t>(idx));
  if (filter_op.expressions.empty()) {
    auto child = std::move(op->children[0]);
    child->estimated_cardinality = op->estimated_cardinality;
    return child;
  }
  return op;
}

unique_ptr<LogicalOperator> LanceRowIdInRewrite(unique_ptr<LogicalOperator> op) {
  for (auto& child : op->children) {
    child = LanceRowIdInRewrite(std::move(child));
  }

  if (op->type == LogicalOperatorType::LOGICAL_GET) {
    return RewriteLanceRowIdInGet(std::move(op));
  }

  if (op->type != LogicalOperatorType::LOGICAL_FILTER || op->children.size() != 1 ||
      !op->children[0]) {
    return op;
  }

  return RewriteLanceRowIdInFilter(std::move(op));
}

void PushDownLanceSampleOptions(LogicalGet& get, LanceScanBindData& scan_bind) {
  scan_bind.sampling_pushed_down = false;
  scan_bind.sample_percentage = 0.0;
  scan_bind.sample_seed = -1;
  scan_bind.sample_repeatable = false;

  if (scan_bind.mem_wal_enabled) {
    return;
  }
  if (get.extra_info.sample_options &&
      get.extra_info.sample_options->method == SampleMethod::SYSTEM_SAMPLE &&
      get.extra_info.sample_options->is_percentage) {
    scan_bind.sampling_pushed_down = true;
    scan_bind.sample_percentage =
        get.extra_info.sample_options->sample_size.DefaultCastAs(LogicalType::DOUBLE)
            .GetValue<double>();
    scan_bind.sample_seed = get.extra_info.sample_options->GetSeed();
    scan_bind.sample_repeatable = get.extra_info.sample_options->repeatable;
  }
}

bool LanceIntermediateFiltersPushable(const LanceScanUnder& scan) {
  if (scan.filters.empty()) {
    return true;
  }
  auto& get = *scan.get;
  auto& scan_bind = *scan.bind;
  for (auto* filter_node : scan.filters) {
    for (auto& expr : filter_node->expressions) {
      auto* expr_ptr = expr.get();
      if (expr_ptr == nullptr) {
        continue;
      }
      string discard_ir;
      if (!TryBuildLanceExprFilterIR(get, scan_bind.names, scan_bind.types, false, *expr_ptr,
                                     discard_ir)) {
        return false;
      }
    }
  }
  return true;
}

bool LanceTakeRowIdFiltersPushable(LogicalGet& get) {
  const auto& col_ids = get.GetColumnIds();
  for (auto& entry : get.table_filters) {
    auto& filter = entry.Filter();
    auto filter_index = entry.GetIndex();
    if (filter_index >= col_ids.size()) {
      continue;
    }
    auto col_id = col_ids[filter_index].GetPrimaryIndex();
    if (col_id != COLUMN_IDENTIFIER_ROW_ID && !IsLanceVirtualRowIdColumnId(col_id)) {
      continue;
    }
    if (IsTakeRowIdFilter(filter)) {
      return false;
    }
  }
  return true;
}

unique_ptr<LogicalOperator> LanceLimitOffsetPushdown(unique_ptr<LogicalOperator> op) {
  for (auto& child : op->children) {
    child = LanceLimitOffsetPushdown(std::move(child));
  }

  if (op->type == LogicalOperatorType::LOGICAL_GET) {
    auto& get = op->Cast<LogicalGet>();
    auto* scan_bind = LanceScanBindOf(get);
    if (scan_bind == nullptr) {
      return op;
    }

    PushDownLanceSampleOptions(get, *scan_bind);
    return op;
  }

  if (op->type != LogicalOperatorType::LOGICAL_LIMIT) {
    return op;
  }

  auto& limit_op = op->Cast<LogicalLimit>();
  optional_idx pushed_limit = optional_idx::Invalid();
  idx_t pushed_offset = 0;
  if (!TryParseConstantLimitOffset(limit_op, pushed_limit, pushed_offset)) {
    return op;
  }
  if (op->children.empty() || !op->children[0]) {
    return op;
  }

  auto scan = FindLanceScanUnder(*op->children[0], true);
  if (scan.get == nullptr) {
    return op;
  }

  auto& get = *scan.get;
  if (get.extra_info.sample_options) {
    return op;
  }

  if (!LanceIntermediateFiltersPushable(scan)) {
    return op;
  }

  auto& scan_bind = *scan.bind;
  if (!scan_bind.take_row_ids.empty()) {
    return op;
  }
  if (!LanceTakeRowIdFiltersPushable(get)) {
    return op;
  }

  auto probe = ProbeLanceTableFilterIR(get, scan_bind.names, scan_bind.types);
  if (!probe.all_filters_pushed) {
    return op;
  }

  scan_bind.limit_offset_pushed_down = true;
  scan_bind.pushed_limit = pushed_limit;
  scan_bind.pushed_offset = pushed_offset;

  auto child = std::move(op->children[0]);
  child->estimated_cardinality = op->estimated_cardinality;
  return child;
}

void LanceLimitOffsetPushdownOptimizer([[maybe_unused]] OptimizerExtensionInput& input,
                                       unique_ptr<LogicalOperator>& plan) {
  plan = LanceLimitOffsetPushdown(std::move(plan));
}

void LanceRowIdInRewriteOptimizer([[maybe_unused]] OptimizerExtensionInput& input,
                                  unique_ptr<LogicalOperator>& plan) {
  plan = LanceRowIdInRewrite(std::move(plan));
}

unique_ptr<LogicalOperator> LanceLikePushdown(unique_ptr<LogicalOperator> op) {
  for (auto& child : op->children) {
    child = LanceLikePushdown(std::move(child));
  }

  if (op->type != LogicalOperatorType::LOGICAL_FILTER || op->children.size() != 1 ||
      !op->children[0]) {
    return op;
  }

  auto& filter_op = op->Cast<LogicalFilter>();
  auto scan = FindLanceScanUnder(*op->children[0], false);
  if (scan.get == nullptr) {
    return op;
  }

  auto& get = *scan.get;
  auto& scan_bind = *scan.bind;

  for (auto& expr : filter_op.expressions) {
    if (!expr) {
      continue;
    }
    if (expr->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
      continue;
    }
    auto& func = expr->Cast<BoundFunctionExpression>();
    LanceLikeOperatorFlags like_flags;
    if (!LanceLikeOperatorOf(func.Function().GetName().GetIdentifierName(), like_flags)) {
      continue;
    }

    string filter_ir;
    if (!TryBuildLanceExprFilterIR(get, scan_bind.names, scan_bind.types, false, *expr,
                                   filter_ir)) {
      continue;
    }
    scan_bind.lance_pushed_filter_ir_parts.push_back(std::move(filter_ir));
  }

  return op;
}

void LanceLikePushdownOptimizer([[maybe_unused]] OptimizerExtensionInput& input,
                                unique_ptr<LogicalOperator>& plan) {
  plan = LanceLikePushdown(std::move(plan));
}

unique_ptr<LogicalOperator> LanceCardinalityFixup(ClientContext& context,
                                                  unique_ptr<LogicalOperator> op) {
  for (auto& child : op->children) {
    child = LanceCardinalityFixup(context, std::move(child));
  }

  if (op->type != LogicalOperatorType::LOGICAL_GET) {
    return op;
  }

  auto& get = op->Cast<LogicalGet>();
  auto* scan_bind = LanceScanBindOf(get);
  if (scan_bind == nullptr) {
    if (get.function.GetName() != "__lance_scan" || get.parameters.size() != 1 ||
        get.parameters[0].IsNull() || get.parameters[0].type() != LogicalType::VARCHAR) {
      return op;
    }

    auto path = get.parameters[0].GetValue<string>();
    auto dataset = LanceOpenPathDataset(context, path);
    if (!dataset) {
      return op;
    }
    auto rows = lance_dataset_count_rows(dataset.Handle());
    if (rows < 0) {
      return op;
    }
    get.SetEstimatedCardinality(NumericCast<idx_t>(rows));
    return op;
  }

  if (!scan_bind->take_row_ids.empty()) {
    get.SetEstimatedCardinality(scan_bind->take_row_ids.size());
    return op;
  }

  if (scan_bind->dataset == nullptr) {
    return op;
  }

  if (get.table_filters.HasFilters()) {
    return op;
  }

  auto rows = LanceScanRowCount(*scan_bind);
  if (!rows.IsValid()) {
    return op;
  }
  get.SetEstimatedCardinality(rows.GetIndex());
  return op;
}

void LanceCardinalityFixupOptimizer(OptimizerExtensionInput& input,
                                    unique_ptr<LogicalOperator>& plan) {
  plan = LanceCardinalityFixup(input.context, std::move(plan));
}

void RegisterLanceScanOptimizer(DBConfig& config) {
  OptimizerExtension exec_ext;
  exec_ext.optimize_function = LanceExecPushdownOptimizer;
  OptimizerExtension::Register(config, std::move(exec_ext));

  OptimizerExtension rowid_take_ext;
  rowid_take_ext.optimize_function = LanceRowIdInRewriteOptimizer;
  OptimizerExtension::Register(config, std::move(rowid_take_ext));

  OptimizerExtension like_ext;
  like_ext.optimize_function = LanceLikePushdownOptimizer;
  OptimizerExtension::Register(config, std::move(like_ext));

  OptimizerExtension limit_ext;
  limit_ext.optimize_function = LanceLimitOffsetPushdownOptimizer;
  OptimizerExtension::Register(config, std::move(limit_ext));

  OptimizerExtension cardinality_ext;
  cardinality_ext.optimize_function = LanceCardinalityFixupOptimizer;
  OptimizerExtension::Register(config, std::move(cardinality_ext));
}

}  // namespace duckdb::hyleon::operators::lance
