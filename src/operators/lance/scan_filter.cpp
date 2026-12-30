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
#include <cstring>
#include <functional>
#include <optional>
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

bool ExpressionReferencesLanceRowId(const LogicalGet& get, unique_ptr<Expression>& expr) {
  const auto& col_ids = get.GetColumnIds();
  bool references_row_id = false;
  ExpressionIterator::EnumerateExpression(expr, [&](Expression& node) {
    if (node.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
      return;
    }
    const auto& binding = node.Cast<BoundColumnRefExpression>().Binding();
    if (binding.table_index != get.table_index || binding.column_index >= col_ids.size()) {
      return;
    }
    auto col_id = col_ids[binding.column_index].GetPrimaryIndex();
    if (col_id == COLUMN_IDENTIFIER_ROW_ID || IsLanceVirtualRowIdColumnId(col_id)) {
      references_row_id = true;
    }
  });
  return references_row_id;
}

bool LanceSupportsPushdownType(const FunctionData& bind_data, idx_t col_idx) {
  const auto& scan_bind = bind_data.Cast<LanceScanBindData>();
  if (col_idx >= scan_bind.types.size()) {
    return false;
  }
  return LanceFilterIRSupportsLogicalType(scan_bind.types[col_idx]);
}

bool TryParseRowIdValue(const Value& value, uint64_t& out) {
  const auto row_id = duckdb::hyleon::extension::TryReadUnsignedIntegerValue(value);
  if (!row_id) {
    return false;
  }
  out = *row_id;
  return true;
}

bool TryExtractTakeRowIdsFromFilter(const TableFilter& filter, vector<uint64_t>& out_row_ids) {
  switch (filter.filter_type) {
    case TableFilterType::LEGACY_IN_FILTER: {
      const auto& in = filter.Cast<LegacyInFilter>();
      out_row_ids.reserve(out_row_ids.size() + in.values.size());
      for (const auto& v : in.values) {
        uint64_t row_id = 0;
        if (!TryParseRowIdValue(v, row_id)) {
          throw InvalidInputException(kLanceRowidPointLookupError);
        }
        out_row_ids.push_back(row_id);
      }
      return true;
    }
    case TableFilterType::LEGACY_CONSTANT_COMPARISON: {
      const auto& cmp = filter.Cast<LegacyConstantFilter>();
      if (cmp.comparison_type != ExpressionType::COMPARE_EQUAL) {
        return false;
      }
      uint64_t row_id = 0;
      if (!TryParseRowIdValue(cmp.constant, row_id)) {
        throw InvalidInputException(kLanceRowidPointLookupError);
      }
      out_row_ids.push_back(row_id);
      return true;
    }
    case TableFilterType::LEGACY_OPTIONAL_FILTER: {
      const auto& opt = filter.Cast<LegacyOptionalFilter>();
      if (!opt.child_filter) {
        return false;
      }
      return TryExtractTakeRowIdsFromFilter(*opt.child_filter, out_row_ids);
    }
    default:
      return false;
  }
}

bool IsTakeRowIdFilter(const TableFilter& filter) {
  switch (filter.filter_type) {
    case TableFilterType::LEGACY_IN_FILTER:
      return true;
    case TableFilterType::LEGACY_CONSTANT_COMPARISON: {
      const auto& cmp = filter.Cast<LegacyConstantFilter>();
      return cmp.comparison_type == ExpressionType::COMPARE_EQUAL;
    }
    case TableFilterType::LEGACY_OPTIONAL_FILTER: {
      const auto& opt = filter.Cast<LegacyOptionalFilter>();
      if (!opt.child_filter) {
        return false;
      }
      return IsTakeRowIdFilter(*opt.child_filter);
    }
    default:
      return false;
  }
}

bool TryExtractTakeRowIdsFromFilters(const TableFilterSet& filters, const idx_t row_id_col_idx,
                                     vector<uint64_t>& out_row_ids) {
  auto filter = filters.TryGetFilterByColumnIndex(ProjectionIndex(row_id_col_idx));
  if (!filter) {
    return false;
  }
  return TryExtractTakeRowIdsFromFilter(*filter, out_row_ids);
}

struct LanceRowIdFilterExtractor {
  TableIndex table_index;
  vector<ColumnIndex> col_ids;

  [[nodiscard]] bool IsRowIdRef(const BoundColumnRefExpression& colref) const {
    const auto& binding = colref.Binding();
    if (binding.table_index != table_index || binding.column_index >= col_ids.size()) {
      return false;
    }
    auto col_id = col_ids[binding.column_index].GetPrimaryIndex();
    return col_id == COLUMN_IDENTIFIER_ROW_ID || IsLanceVirtualRowIdColumnId(col_id);
  }

  bool TryExtractEquality(const Expression& lhs, const Expression& rhs,
                          vector<uint64_t>& out) const {
    if (lhs.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
        rhs.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
      return false;
    }
    const auto& colref = lhs.Cast<BoundColumnRefExpression>();
    if (!IsRowIdRef(colref)) {
      return false;
    }
    uint64_t row_id = 0;
    const auto& v = rhs.Cast<BoundConstantExpression>().GetValue();
    if (!TryParseRowIdValue(v, row_id)) {
      throw InvalidInputException(kLanceRowidPointLookupError);
    }
    out.clear();
    out.push_back(row_id);
    return true;
  }

  bool TryExtract(const Expression& expr, vector<uint64_t>& out) const {
    if (expr.GetExpressionType() == ExpressionType::COMPARE_IN &&
        expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR) {
      const auto& op = expr.Cast<BoundOperatorExpression>();
      const auto& children = op.GetChildren();
      if (children.size() <= 1 || !children[0] ||
          children[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
        return false;
      }
      auto& colref = children[0]->Cast<BoundColumnRefExpression>();
      if (!IsRowIdRef(colref)) {
        return false;
      }
      out.clear();
      out.reserve(children.size() - 1);
      for (idx_t i = 1; i < children.size(); i++) {
        const auto& child = children[i];
        if (!child || child->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
          return false;
        }
        uint64_t row_id = 0;
        const auto& v = child->Cast<BoundConstantExpression>().GetValue();
        if (!TryParseRowIdValue(v, row_id)) {
          throw InvalidInputException(kLanceRowidPointLookupError);
        }
        out.push_back(row_id);
      }
      return true;
    }

    if (expr.GetExpressionType() == ExpressionType::COMPARE_EQUAL &&
        BoundComparisonExpression::IsComparison(expr)) {
      const auto& cmp = expr.Cast<BoundFunctionExpression>();
      const auto& left = BoundComparisonExpression::Left(cmp);
      const auto& right = BoundComparisonExpression::Right(cmp);
      if (TryExtractEquality(left, right, out)) {
        return true;
      }
      return TryExtractEquality(right, left, out);
    }

    if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR &&
        expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
      const auto& conj = expr.Cast<BoundConjunctionExpression>();
      const auto& children = conj.GetChildren();
      vector<uint64_t> child_out;
      out.clear();
      out.reserve(children.size());
      for (const auto& child : children) {
        if (!child) {
          return false;
        }
        child_out.clear();
        if (!TryExtract(*child, child_out) || child_out.empty()) {
          return false;
        }
        out.insert(out.end(), child_out.begin(), child_out.end());
      }
      return !out.empty();
    }

    return false;
  }
};

void LanceApplyPartitionBounds(LogicalGet& get, LanceScanBindData& scan_bind) {
  for (idx_t index = 0; index < scan_bind.names.size(); index++) {
    if (scan_bind.names[index] != scan_bind.partition_column) {
      continue;
    }
    auto filter = get.table_filters.TryGetFilterByColumnIndex(ProjectionIndex(index));
    auto bounds = PartitionBoundsFromFilter(filter.get());
    if (!bounds.first.has_value() && !bounds.second.has_value()) {
      break;
    }
    std::vector<LancePartitionLeaf> leaves;
    leaves.reserve(scan_bind.partition_leaves.size());
    for (const auto& leaf : scan_bind.partition_leaves) {
      leaves.push_back({leaf.range, leaf.path});
    }
    auto selection = SelectLancePartitionLeaves(leaves, bounds.first, bounds.second);
    std::vector<LanceScanBindData::PartitionLeaf> selected;
    for (const auto& chosen : selection.selected) {
      for (auto& leaf : scan_bind.partition_leaves) {
        if (leaf.path == chosen.location) {
          selected.push_back(std::move(leaf));
        }
      }
    }
    scan_bind.partition_leaves = std::move(selected);
    scan_bind.partition_leaf_paths.clear();
    for (const auto& leaf : scan_bind.partition_leaves) {
      scan_bind.partition_leaf_paths.push_back(leaf.path);
    }
    scan_bind.partition_full_scan = false;
    scan_bind.partition_selected_count = scan_bind.partition_leaves.size();
    scan_bind.partition_pruned_count = leaves.size() - scan_bind.partition_leaves.size();
    break;
  }
}

void LancePushdownComplexFilter([[maybe_unused]] ClientContext& context, LogicalGet& get,
                                FunctionData* bind_data, vector<unique_ptr<Expression>>& filters) {
  if ((bind_data == nullptr) || filters.empty()) {
    return;
  }
  auto& scan_bind = bind_data->Cast<LanceScanBindData>();
  if (!scan_bind.partition_column.empty() && !scan_bind.partition_leaves.empty()) {
    LanceApplyPartitionBounds(get, scan_bind);
  }

  vector<string> get_column_names;
  const auto& col_ids = get.GetColumnIds();
  get_column_names.reserve(col_ids.size());
  for (const auto& i : col_ids) {
    auto col_id = i.GetPrimaryIndex();
    if (col_id == COLUMN_IDENTIFIER_ROW_ID || col_id == COLUMN_IDENTIFIER_EMPTY) {
      get_column_names.push_back("");
      continue;
    }
    if (col_id >= scan_bind.names.size()) {
      get_column_names.push_back("");
      continue;
    }
    get_column_names.push_back(scan_bind.names[col_id]);
  }

  const LanceRowIdFilterExtractor row_id_extractor{get.table_index, col_ids};

  for (auto& expr : filters) {
    if (!expr || expr->IsVolatile()) {
      continue;
    }
    if (expr->HasParameter()) {
      if (!(scan_bind.mem_wal_enabled && ExpressionReferencesLanceRowId(get, expr))) {
        if (scan_bind.parameter_filters.empty()) {
          scan_bind.parameter_filter_column_ids = get.GetColumnIds();
          scan_bind.parameter_filter_table_index = optional_idx(get.table_index.index);
        }
        scan_bind.parameter_filters.push_back(expr->Copy());
      }
      continue;
    }
    if (scan_bind.mem_wal_enabled && ExpressionReferencesLanceRowId(get, expr)) {
      continue;
    }
    if (!scan_bind.mem_wal_enabled && scan_bind.take_row_ids.empty()) {
      vector<uint64_t> take_row_ids;
      if (row_id_extractor.TryExtract(*expr, take_row_ids) && !take_row_ids.empty()) {
        scan_bind.take_row_ids = std::move(take_row_ids);
      }
    }
    if (LanceDistinctFromIsColumnConstant(*expr)) {
      continue;
    }
    string filter_ir;
    LancePushdownVerdict verdict;
    auto pushed = TryBuildLanceExprFilterIR(get, scan_bind.names, scan_bind.types, false, *expr,
                                            filter_ir, {LancePushdownTarget::ScanFilter, &verdict});
    scan_bind.pushdown_verdicts.push_back(verdict.ToString());
    if (!pushed) {
      continue;
    }
    scan_bind.lance_pushed_filter_ir_parts.push_back(std::move(filter_ir));
    scan_bind.pushed_predicates.push_back(expr->ToString());

    auto expr_copy = expr->Copy();
    ExpressionIterator::EnumerateExpression(expr_copy, [&](Expression& node) {
      if (node.GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
        return;
      }
      const auto& binding = node.Cast<BoundColumnRefExpression>().Binding();
      if (binding.table_index != get.table_index ||
          binding.column_index >= get_column_names.size()) {
        throw NotImplementedException("Lance scan filter pushdown does not support joins");
      }
      if (get_column_names[binding.column_index].empty()) {
        throw NotImplementedException("Lance scan filter pushdown could not resolve column name");
      }
    });
  }
}

}  // namespace duckdb::hyleon::operators::lance
