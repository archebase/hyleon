#pragma once

#include "duckdb.hpp"

#include "hyleon/sql/optimizer/lance_scan_schema.hpp"

namespace duckdb {
class LogicalGet;
class LogicalOperator;
}  // namespace duckdb

namespace hyleon::sql {

using duckdb::Expression;
using duckdb::ExpressionType;
using duckdb::LogicalGet;
using duckdb::LogicalOperator;
using duckdb::LogicalType;
using duckdb::Value;
using duckdb::vector;
using std::string;

bool LanceExprIRSupportsLogicalType(const LogicalType& type);

bool TryEncodeLanceExprIRColumnRef(const vector<string>& segments, string& out_ir);
bool TryEncodeLanceExprIRCast(const string& child, const LogicalType& target_type, string& out_ir);
bool TryEncodeLanceExprIRLiteral(const Value& value, string& out_ir);
bool TryEncodeLanceExprIRComparisonOp(ExpressionType type, uint8_t& out_op);
bool TryEncodeLanceExprIRBinaryOp(const string& name, uint8_t& out_op);
bool TryEncodeLanceExprIRAnd(const vector<string>& children, string& out_ir);
bool TryEncodeLanceExprIROr(const vector<string>& children, string& out_ir);
bool TryEncodeLanceExprIRNot(const string& child, string& out_ir);
bool TryEncodeLanceExprIRIsNull(const string& child, string& out_ir);
bool TryEncodeLanceExprIRIsNotNull(const string& child, string& out_ir);
bool TryEncodeLanceExprIRComparison(uint8_t op, const string& left, const string& right,
                                    string& out_ir);
bool TryEncodeLanceExprIRInList(bool negated, const string& expr, const vector<string>& list,
                                string& out_ir);
bool TryEncodeLanceExprIRScalarFunction(const string& name, const vector<string>& args,
                                        string& out_ir);
bool TryEncodeLanceExprIRLike(bool case_insensitive, bool has_escape, uint8_t escape_char,
                              const string& expr, const string& pattern, string& out_ir);
bool TryEncodeLanceExprIRRegexp(uint8_t mode, bool has_flags, const string& expr,
                                const string& pattern, const string& flags, string& out_ir);

static constexpr uint8_t kLanceExprIrRegexpModePartialMatch = 0;
static constexpr uint8_t kLanceExprIrRegexpModeFullMatch = 1;

static constexpr uint32_t kLanceExprIrMaxNestingDepth = 256;
static constexpr uint32_t kLanceExprIrMaxArraySize = 100000;

void LanceCheckExprIRNestingDepth(int64_t depth, const char* ir_name);

void EncodeLanceExprIR(const LogicalGet& scan_get, const LanceScanSchema& scan_bind,
                       const LogicalOperator& expression_scope, const Expression& expr,
                       string& out_ir);

LogicalOperator& LanceSingleChildOperator(LogicalOperator& op, const char* missing_message);

const LogicalOperator& LanceSingleChildOperator(const LogicalOperator& op,
                                                const char* missing_message);

}  // namespace hyleon::sql
