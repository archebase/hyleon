#pragma once

#include "duckdb.hpp"

#include "hyleon/sql/optimizer/lance_scan_schema.hpp"

#include <cstdint>
#include <string>

namespace duckdb {
class LogicalAggregate;
class LogicalGet;
class LogicalOrder;
class LogicalProjection;
}  // namespace duckdb

namespace hyleon::sql {

using duckdb::Expression;
using duckdb::LogicalAggregate;
using duckdb::LogicalGet;
using duckdb::LogicalOrder;
using duckdb::LogicalProjection;
using duckdb::unique_ptr;
using duckdb::vector;
using std::string;

struct LanceExecIRFilterInput {
  string filter_ir_msg;
  vector<idx_t> extra_scan_col_ids;
};

struct LanceExecIRTailPlan {
  const LogicalOrder* order = nullptr;
  const LogicalProjection* post_projection = nullptr;
};

bool TryEncodeLanceExecIRv1(const LogicalGet& scan_get, const LanceScanSchema& scan_bind,
                            const LanceExecIRFilterInput& filter,
                            const vector<const vector<unique_ptr<Expression>>*>& projection_stack,
                            const LogicalAggregate& aggregate, const LanceExecIRTailPlan& tail,
                            string& out_exec_ir);

}  // namespace hyleon::sql
