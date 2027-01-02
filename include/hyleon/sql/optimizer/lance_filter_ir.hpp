#pragma once

#include "duckdb.hpp"

#include "hyleon/sql/optimizer/pushdown_guard.hpp"

namespace duckdb {
class Expression;
class LogicalGet;
struct TableFunctionInitInput;
}  // namespace duckdb

namespace hyleon::sql {

using duckdb::ColumnIndex;
using duckdb::Expression;
using duckdb::LogicalGet;
using duckdb::LogicalType;
using duckdb::optional_idx;
using duckdb::TableFilterSet;
using duckdb::TableFunctionInitInput;
using duckdb::vector;
using std::string;

bool LanceFilterIRSupportsLogicalType(const LogicalType& type);

struct LanceFilterIRBuildResult {
  vector<string> parts;
  vector<idx_t> column_ids;
  vector<string> pushed_predicates;
  vector<string> rejected_predicates;
  bool all_filters_pushed = true;
  bool all_prefilterable_filters_pushed = true;
};

LanceFilterIRBuildResult BuildLanceTableFilterIRParts(const vector<string>& names,
                                                      const vector<LogicalType>& types,
                                                      const TableFunctionInitInput& input,
                                                      bool exclude_computed_columns);

LanceFilterIRBuildResult ProbeLanceTableFilterIR(LogicalGet& get, const vector<string>& names,
                                                 const vector<LogicalType>& types);

struct LanceFilterIRPushdown {
  LancePushdownTarget target = LancePushdownTarget::ScanFilter;
  LancePushdownVerdict* out_verdict = nullptr;
};

bool TryBuildLanceExprFilterIR(const LogicalGet& get, const vector<string>& names,
                               const vector<LogicalType>& types, bool exclude_computed_columns,
                               const Expression& expr, string& out_ir,
                               const LanceFilterIRPushdown& pushdown = {});

bool TryBuildLanceExprFilterIRForColumns(const vector<ColumnIndex>& column_ids,
                                         optional_idx table_index, const vector<string>& names,
                                         const vector<LogicalType>& types,
                                         bool exclude_computed_columns, const Expression& expr,
                                         string& out_ir,
                                         const LanceFilterIRPushdown& pushdown = {});

void TryBuildLanceTableFilterIRParts(const vector<ColumnIndex>& scan_column_ids,
                                     const vector<string>& names, const vector<LogicalType>& types,
                                     const TableFilterSet& filters, bool exclude_computed_columns,
                                     LanceFilterIRBuildResult& out_result);

bool TryEncodeLanceFilterIRMessage(const vector<string>& parts, string& out_msg);

}  // namespace hyleon::sql
