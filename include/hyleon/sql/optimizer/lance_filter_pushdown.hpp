#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/table_filter.hpp"
#include "duckdb/planner/table_filter_set.hpp"

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::column_t;
using duckdb::Expression;
using duckdb::FunctionData;
using duckdb::idx_t;
using duckdb::LogicalGet;
using duckdb::TableFilter;
using duckdb::TableFilterSet;
using duckdb::unique_ptr;
using duckdb::vector;
using std::string;

inline constexpr column_t kLanceColumnIdentifierRowId = uint64_t{9223372036854775900ULL};

inline constexpr const char* kLanceRowidPointLookupError =
    "Lance point lookup requires non-negative integer rowid/_rowid values";

bool LanceIsTableFilterHint(const TableFilter& filter);
bool IsLanceVirtualRowIdColumnId(column_t col_id);
bool TryParseRowIdValue(const duckdb::Value& value, uint64_t& out);
bool TryExtractTakeRowIdsFromFilter(const TableFilter& filter, vector<uint64_t>& out_row_ids);
bool IsTakeRowIdFilter(const TableFilter& filter);
bool TryExtractTakeRowIdsFromFilters(const TableFilterSet& filters, const idx_t row_id_col_idx,
                                     vector<uint64_t>& out_row_ids);

bool LancePushdownExpression(ClientContext& context, const LogicalGet& get, Expression& expr);
bool LanceSupportsPushdownType(const FunctionData& bind_data, idx_t col_idx);
void LancePushdownComplexFilter(ClientContext& context, LogicalGet& get, FunctionData* bind_data,
                                vector<unique_ptr<Expression>>& filters);

}  // namespace hyleon::sql
