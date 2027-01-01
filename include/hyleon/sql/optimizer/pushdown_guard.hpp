#pragma once

#include "duckdb.hpp"

#include <functional>

namespace duckdb {
class Expression;
}

namespace hyleon::sql {

using duckdb::Expression;
using duckdb::LogicalType;
using duckdb::vector;
using std::string;

enum class LancePushdownReject : uint8_t {
  NONE = 0,
  PARAMETER,
  VOLATILE,
  THROWS,
  CAST,
  COLUMN,
  TYPE,
  SHAPE,
  FUNCTION,
  OPTIONS,
  PATTERN,
};

const char* LancePushdownRejectName(LancePushdownReject reason);

struct LancePushdownVerdict {
  bool pushable = true;
  LancePushdownReject reason = LancePushdownReject::NONE;
  string shape;

  [[nodiscard]] string ToString() const;
};

using LancePushdownColumnResolver =
    std::function<bool(const Expression&, vector<string>&, LogicalType&)>;

enum class LancePushdownTarget : uint8_t {
  ScanFilter,
  ExecMessage,
};

LancePushdownVerdict CheckLancePushdown(const Expression& expr,
                                        const LancePushdownColumnResolver& resolve_column,
                                        LancePushdownTarget target);

LancePushdownVerdict CheckLanceExecValuePushdown(const Expression& expr, bool aggregate_argument);

bool LanceExecCastIsReproducible(const LogicalType& from, const LogicalType& to);

bool LanceRegexpFlagsSupported(const string& flags);

bool LanceRegexpPatternSupported(const string& pattern);

struct LanceLikeOperatorFlags {
  bool case_insensitive = false;
  bool has_escape = false;
};

bool LanceLikeOperatorOf(const string& name, LanceLikeOperatorFlags& out_flags);

enum class LancePushdownFunctionKind : uint8_t {
  UNSUPPORTED = 0,
  PREFIX,
  REGEXP,
  LIKE,
};

LancePushdownFunctionKind LancePushdownFunctionKindOf(const string& name);

bool LanceLikeEscapeSupported(const string& escape);

bool LanceTryGetNonNullVarcharConstant(const Expression& expr, string& out_value);

bool LanceComparisonIsDistinctFrom(const Expression& expr);

bool LanceDistinctFromIsColumnConstant(const Expression& expr);

}
