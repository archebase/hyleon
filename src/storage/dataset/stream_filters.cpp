#include "hyleon/storage/lance_common.hpp"

#include <algorithm>
#include <cstdint>
#include <span>
#include <utility>

#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "hyleon/sql/operators/filter_ir.hpp"

using namespace ::duckdb;
namespace hyleon::storage {
using hyleon::sql::TryEncodeLanceFilterIRMessage;

void LanceAssignNames(vector<Identifier>& out, const vector<string>& names) {
  out.clear();
  out.reserve(names.size());
  for (const auto& name : names) {
    out.emplace_back(name);
  }
}

bool LanceIsTableFilterHint(const TableFilter& filter) {
  if (filter.filter_type == TableFilterType::LEGACY_OPTIONAL_FILTER ||
      filter.filter_type == TableFilterType::LEGACY_DYNAMIC_FILTER) {
    return true;
  }
  if (filter.filter_type != TableFilterType::EXPRESSION_FILTER) {
    return false;
  }
  const auto& expr_filter = filter.Cast<ExpressionFilter>();
  if (!expr_filter.expr) {
    return false;
  }
  return ExpressionFilter::IsOptionalFilter(filter);
}

void ApplyDuckDBFilters(ClientContext& context, TableFilterSet& filters, DataChunk& chunk,
                        SelectionVector& sel) {
  if (chunk.size() == 0) {
    return;
  }
  unique_ptr<Expression> combined;
  for (auto& it : filters) {
    if (LanceIsTableFilterHint(it.Filter())) {
      continue;
    }
    auto scan_col_idx = it.GetIndex();
    if (scan_col_idx >= chunk.ColumnCount()) {
      continue;
    }
    BoundReferenceExpression const col_expr(chunk.data[scan_col_idx].GetType(),
                                            NumericCast<storage_t>(scan_col_idx.GetIndex()));
    auto expr = it.Filter().ToExpression(col_expr);
    if (!combined) {
      combined = std::move(expr);
    } else {
      auto conj = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
      conj->GetChildrenMutable().push_back(std::move(combined));
      conj->GetChildrenMutable().push_back(std::move(expr));
      combined = std::move(conj);
    }
  }
  if (!combined) {
    return;
  }
  ExpressionExecutor executor(context, *combined);
  auto selected = executor.SelectExpression(chunk, sel);
  if (selected != chunk.size()) {
    chunk.Slice(sel, selected);
  }
}

bool TryExtractLanceRowIds(Vector& rowid_vec, idx_t count, vector<uint64_t>& out_row_ids,
                           string& out_error) {
  out_row_ids.clear();
  out_error.clear();

  UnifiedVectorFormat format;
  rowid_vec.ToUnifiedFormat(format);
  const std::span<const int64_t> row_ids(UnifiedVectorFormat::GetData<int64_t>(format),
                                         STANDARD_VECTOR_SIZE);

  out_row_ids.reserve(count);
  for (idx_t i = 0; i < count; i++) {
    auto idx = format.sel->get_index(i);
    if (!format.validity.RowIsValid(idx)) {
      out_error = "target rowid is NULL for a mutating action";
      return false;
    }
    auto rowid = row_ids[idx];
    if (rowid < 0) {
      out_error = "target rowid must be non-negative";
      return false;
    }
    out_row_ids.push_back(NumericCast<uint64_t>(rowid));
  }

  return true;
}

void LanceStreamInitGlobalProjection(const TableFunctionInitInput& input,
                                     const vector<LogicalType>& types,
                                     LanceStreamGlobalState& global) {
  global.projection_ids = input.projection_ids;
  if (input.projection_ids.empty()) {
    return;
  }
  global.scanned_types.reserve(input.column_ids.size());
  for (auto col_id : input.column_ids) {
    if (col_id >= types.size()) {
      throw IOException("Invalid column id in projection");
    }
    global.scanned_types.push_back(types[col_id]);
  }
}

void LanceStreamApplyFilterIR(const LanceFilterIRBuildResult& table_filters,
                              const vector<string>& extra_parts, bool prefilter,
                              string& out_filter_ir, bool& out_filter_pushed_down) {
  auto filter_parts = table_filters.parts;
  if (!extra_parts.empty()) {
    filter_parts.reserve(filter_parts.size() + extra_parts.size());
    for (const auto& part : extra_parts) {
      filter_parts.push_back(part);
    }
  }
  vector<string> unique_parts;
  unique_parts.reserve(filter_parts.size());
  for (auto& part : filter_parts) {
    if (part.empty() ||
        std::find(unique_parts.begin(), unique_parts.end(), part) != unique_parts.end()) {
      continue;
    }
    unique_parts.push_back(std::move(part));
  }
  filter_parts = std::move(unique_parts);

  string filter_ir_msg;
  if (!filter_parts.empty()) {
    if (!hyleon::sql::TryEncodeLanceFilterIRMessage(filter_parts, filter_ir_msg)) {
      filter_ir_msg.clear();
    }
    out_filter_ir = std::move(filter_ir_msg);
  }
  if (prefilter && !table_filters.parts.empty() && out_filter_ir.empty()) {
    throw IOException("Failed to encode Lance filter IR");
  }
  out_filter_pushed_down = table_filters.all_filters_pushed && !out_filter_ir.empty();
}

unique_ptr<LanceStreamLocalState> LanceStreamInitLocalState(ExecutionContext& context,
                                                            TableFunctionInitInput& input,
                                                            LanceStreamGlobalState& global) {
  auto chunk = make_uniq<ArrowArrayWrapper>();
  auto result = make_uniq<LanceStreamLocalState>(std::move(chunk), context.client);
  result->column_ids = input.column_ids;
  result->filters = input.filters.get();
  result->filter_pushed_down = global.filter_pushed_down;
  if (global.CanRemoveFilterColumns()) {
    result->all_columns.Initialize(context.client, global.scanned_types);
  }
  return result;
}

}
