#include "catch.hpp"

#include <array>

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "hyleon/sql/optimizer/lance_expr_ir.hpp"
#include "hyleon/sql/optimizer/lance_filter_ir.hpp"
#include "hyleon/sql/optimizer/pushdown_guard.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace hyleon::sql;

namespace {

using duckdb::BoundConstantExpression;
using duckdb::BoundFunctionExpression;
using duckdb::BoundReferenceExpression;
using duckdb::BoundScalarFunction;
using duckdb::BoundTableFunction;
using duckdb::LogicalGet;
using duckdb::LogicalType;
using duckdb::ScalarFunction;
using duckdb::TableFunction;
using duckdb::Value;
using ::hyleon::sql::LanceLikeOperatorFlags;
using ::hyleon::sql::LancePushdownColumnResolver;
using ::hyleon::sql::LancePushdownTarget;
using ::hyleon::sql::LancePushdownVerdict;
using ::hyleon::sql::LanceRegexpPatternSupported;
using ::hyleon::sql::TryBuildLanceExprFilterIR;
using ::hyleon::sql::TryEncodeLanceExprIRColumnRef;
using ::hyleon::sql::TryEncodeLanceExprIRLike;
using ::hyleon::sql::TryEncodeLanceExprIRLiteral;

const std::array<const char*, 4> kLikeOperators = {"~~", "~~*", "like_escape", "ilike_escape"};
const std::array<const char*, 1> kEscapeChars = {"\\"};
const std::array<const char*, 5> kRejectedEscapeChars = {"", "!!", "!", "$", "#"};
const std::array<const char*, 3> kGateRefusedEscapeChars = {"!", "$", "#"};

LancePushdownColumnResolver ResolveColumnS() {
  return [](const duckdb::Expression& expr, std::vector<std::string>& segments, LogicalType& leaf) {
    if (expr.GetExpressionClass() != duckdb::ExpressionClass::BOUND_REF) {
      return false;
    }
    segments = {"s"};
    leaf = LogicalType::VARCHAR;
    return true;
  };
}

struct LanceLikeFixture {
  LogicalGet get;

  LanceLikeFixture()
      : get(duckdb::TableIndex(0), BoundTableFunction(TableFunction()), nullptr,
            {LogicalType::VARCHAR}, {duckdb::Identifier("s")}) {
    get.SetColumnIds({duckdb::ColumnIndex(0)});
  }

  [[nodiscard]] std::string Encode(const BoundFunctionExpression& like) const {
    std::string ir;
    REQUIRE(TryBuildLanceExprFilterIR(get, {"s"}, {LogicalType::VARCHAR}, false, like, ir,
                                      {LancePushdownTarget::ScanFilter, nullptr}));
    REQUIRE_FALSE(ir.empty());
    return ir;
  }
};

duckdb::unique_ptr<BoundFunctionExpression> MakeLike(const std::string& name,
                                                     const std::string& pattern,
                                                     const std::string* escape) {
  std::vector<duckdb::unique_ptr<duckdb::Expression>> children;
  children.emplace_back(duckdb::make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0));
  children.emplace_back(duckdb::make_uniq<BoundConstantExpression>(Value(pattern)));
  if (escape != nullptr) {
    children.emplace_back(duckdb::make_uniq<BoundConstantExpression>(Value(*escape)));
  }
  return duckdb::make_uniq<BoundFunctionExpression>(
      BoundScalarFunction(duckdb::make_shared_ptr<ScalarFunction>(
          duckdb::Identifier(name), std::vector<LogicalType>{}, LogicalType::BOOLEAN, nullptr)),
      std::move(children), nullptr);
}

std::string ExpectedLikeIR(const LanceLikeOperatorFlags& flags, const std::string& pattern,
                           const std::string& escape) {
  std::string pattern_ir;
  REQUIRE(TryEncodeLanceExprIRLiteral(Value(pattern), pattern_ir));
  std::string column_ir;
  REQUIRE(TryEncodeLanceExprIRColumnRef({"s"}, column_ir));
  uint8_t const escape_char =
      flags.has_escape ? static_cast<uint8_t>(escape[0]) : static_cast<uint8_t>(0);
  std::string ir;
  REQUIRE(TryEncodeLanceExprIRLike(flags.case_insensitive, flags.has_escape, escape_char, column_ir,
                                   pattern_ir, ir));
  return ir;
}

std::string TranslatedLikeEscape(const std::string& pattern, const std::string& escape) {
  if (escape == "\\") {
    return pattern;
  }
  const char escape_char = escape[0];
  std::string translated;
  for (size_t index = 0; index < pattern.size(); index++) {
    const char current = pattern[index];
    if (current == escape_char && index + 1 < pattern.size()) {
      translated.push_back('\\');
      translated.push_back(pattern[++index]);
    } else if (current == '\\') {
      translated += "\\\\";
    } else {
      translated.push_back(current);
    }
  }
  return translated;
}

}

TEST_CASE("Every Lance LIKE operator name is recognised", "[lance_like_pushdown]") {
  for (const auto* name : kLikeOperators) {
    LanceLikeOperatorFlags flags;
    REQUIRE(LanceLikeOperatorOf(name, flags));
  }
}

TEST_CASE("A name that is not a Lance LIKE operator is rejected", "[lance_like_pushdown]") {
  LanceLikeOperatorFlags flags;
  REQUIRE_FALSE(LanceLikeOperatorOf("~~!", flags));
  REQUIRE_FALSE(LanceLikeOperatorOf("lower", flags));
  REQUIRE_FALSE(LanceLikeOperatorOf("", flags));
}

TEST_CASE("The case-insensitive LIKE operators carry only their own flag",
          "[lance_like_pushdown]") {
  LanceLikeOperatorFlags flags;

  REQUIRE(LanceLikeOperatorOf("~~", flags));
  REQUIRE_FALSE(flags.case_insensitive);
  REQUIRE_FALSE(flags.has_escape);

  REQUIRE(LanceLikeOperatorOf("~~*", flags));
  REQUIRE(flags.case_insensitive);
  REQUIRE_FALSE(flags.has_escape);
}

TEST_CASE("The escaping LIKE operators carry only their own flag", "[lance_like_pushdown]") {
  LanceLikeOperatorFlags flags;

  REQUIRE(LanceLikeOperatorOf("like_escape", flags));
  REQUIRE_FALSE(flags.case_insensitive);
  REQUIRE(flags.has_escape);

  REQUIRE(LanceLikeOperatorOf("ilike_escape", flags));
  REQUIRE(flags.case_insensitive);
  REQUIRE(flags.has_escape);
}

TEST_CASE("Only the backslash escape is supported", "[lance_like_pushdown]") {
  REQUIRE(LanceLikeEscapeSupported("\\"));
  for (const auto* escape : kRejectedEscapeChars) {
    INFO("escape=" << escape);
    REQUIRE_FALSE(LanceLikeEscapeSupported(escape));
  }
}

TEST_CASE("The gate and the encoder agree on every escaped LIKE", "[lance_like_pushdown]") {
  LanceLikeFixture const fixture;
  for (const auto* name : kLikeOperators) {
    LanceLikeOperatorFlags flags;
    REQUIRE(LanceLikeOperatorOf(name, flags));
    if (!flags.has_escape) {
      continue;
    }
    for (const auto* escape : kEscapeChars) {
      const std::string escape_value = escape;
      auto like = MakeLike(name, "a!_b", &escape_value);

      const LancePushdownVerdict gate =
          CheckLancePushdown(*like, ResolveColumnS(), LancePushdownTarget::ScanFilter);
      INFO(name << " escape=" << escape_value << " verdict=" << gate.ToString());
      REQUIRE(gate.pushable);
      REQUIRE((gate.reason == LancePushdownReject::NONE));

      const std::string expected_escape = escape_value == "\\" ? escape_value : "\\";
      const std::string expected_pattern = TranslatedLikeEscape("a!_b", escape_value);
      REQUIRE((fixture.Encode(*like) == ExpectedLikeIR(flags, expected_pattern, expected_escape)));
    }
  }
}

TEST_CASE("An escape on an escape-free operator keeps its own arity", "[lance_like_pushdown]") {
  LanceLikeFixture const fixture;
  for (const auto* name : kLikeOperators) {
    LanceLikeOperatorFlags flags;
    REQUIRE(LanceLikeOperatorOf(name, flags));
    if (flags.has_escape) {
      continue;
    }
    const std::string escape_value = "!";
    auto like = MakeLike(name, "a!_b", &escape_value);

    const LancePushdownVerdict gate =
        CheckLancePushdown(*like, ResolveColumnS(), LancePushdownTarget::ScanFilter);
    REQUIRE_FALSE(gate.pushable);
    REQUIRE((gate.reason == LancePushdownReject::SHAPE));

    std::string ir;
    REQUIRE_FALSE(TryBuildLanceExprFilterIR(fixture.get, {"s"}, {LogicalType::VARCHAR}, false,
                                            *like, ir, {LancePushdownTarget::ScanFilter, nullptr}));
  }
}

TEST_CASE("The gate and the encoder agree on every bare LIKE", "[lance_like_pushdown]") {
  LanceLikeFixture const fixture;
  for (const auto* name : kLikeOperators) {
    LanceLikeOperatorFlags flags;
    REQUIRE(LanceLikeOperatorOf(name, flags));
    if (flags.has_escape) {
      continue;
    }
    auto like = MakeLike(name, "a_b", nullptr);

    const LancePushdownVerdict gate =
        CheckLancePushdown(*like, ResolveColumnS(), LancePushdownTarget::ScanFilter);
    REQUIRE(gate.pushable);

    std::string const escape;
    REQUIRE((fixture.Encode(*like) == ExpectedLikeIR(flags, "a_b", escape)));
  }
}

TEST_CASE("A bare LIKE doubles literal backslashes for the escape Lance always applies",
          "[lance_like_pushdown]") {
  LanceLikeFixture const fixture;
  const std::vector<std::pair<std::string, std::string>> patterns = {
      {"a\\%c", "a\\\\%c"},
      {"a\\\\b", "a\\\\\\\\b"},
      {"end\\", "end\\\\"},
  };
  for (const auto* name : {"~~", "~~*"}) {
    for (const auto& [pattern, rewritten] : patterns) {
      INFO(name << " pattern=" << pattern);
      auto like = MakeLike(name, pattern, nullptr);
      const LancePushdownVerdict gate =
          CheckLancePushdown(*like, ResolveColumnS(), LancePushdownTarget::ScanFilter);
      REQUIRE(gate.pushable);
      LanceLikeOperatorFlags flags;
      REQUIRE(LanceLikeOperatorOf(name, flags));
      flags.has_escape = true;
      REQUIRE((fixture.Encode(*like) == ExpectedLikeIR(flags, rewritten, "\\")));
    }
  }
}

TEST_CASE("An escape that is not one character is refused by both sides", "[lance_like_pushdown]") {
  LanceLikeFixture const fixture;
  for (const auto* name : kLikeOperators) {
    LanceLikeOperatorFlags flags;
    REQUIRE(LanceLikeOperatorOf(name, flags));
    if (!flags.has_escape) {
      continue;
    }
    for (const auto* escape : kRejectedEscapeChars) {
      const std::string escape_value = escape;
      auto like = MakeLike(name, "a!_b", &escape_value);

      const LancePushdownVerdict gate =
          CheckLancePushdown(*like, ResolveColumnS(), LancePushdownTarget::ScanFilter);
      INFO(name << " escape=" << escape_value << " verdict=" << gate.ToString());
      REQUIRE_FALSE(gate.pushable);
      REQUIRE((gate.reason == LancePushdownReject::OPTIONS));

      std::string ir;
      REQUIRE_FALSE(TryBuildLanceExprFilterIR(fixture.get, {"s"}, {LogicalType::VARCHAR}, false,
                                              *like, ir,
                                              {LancePushdownTarget::ScanFilter, nullptr}));
      REQUIRE(ir.empty());
    }
  }
}

TEST_CASE("The IR encoder refuses every escape the Lance planner rejects",
          "[lance_like_pushdown]") {
  std::string column_ir;
  REQUIRE(TryEncodeLanceExprIRColumnRef({"s"}, column_ir));
  std::string pattern_ir;
  REQUIRE(TryEncodeLanceExprIRLiteral(Value("a!_b"), pattern_ir));

  std::string ir;
  REQUIRE(
      TryEncodeLanceExprIRLike(false, true, static_cast<uint8_t>('\\'), column_ir, pattern_ir, ir));
  REQUIRE_FALSE(ir.empty());

  for (const auto* escape : kGateRefusedEscapeChars) {
    INFO("escape=" << escape);
    const auto escape_char = static_cast<uint8_t>(*escape);
    std::string refused_ir;
    REQUIRE_FALSE(
        TryEncodeLanceExprIRLike(false, true, escape_char, column_ir, pattern_ir, refused_ir));
    REQUIRE(refused_ir.empty());
  }
}

TEST_CASE("An escape-free LIKE names its own arity", "[lance_like_pushdown]") {
  LanceLikeFixture const fixture;
  for (const auto* name : kLikeOperators) {
    LanceLikeOperatorFlags flags;
    REQUIRE(LanceLikeOperatorOf(name, flags));
    if (!flags.has_escape) {
      continue;
    }
    auto like = MakeLike(name, "a_b", nullptr);
    const LancePushdownVerdict gate =
        CheckLancePushdown(*like, ResolveColumnS(), LancePushdownTarget::ScanFilter);
    REQUIRE_FALSE(gate.pushable);
    REQUIRE((gate.reason == LancePushdownReject::SHAPE));
  }
}

TEST_CASE("Every pushdown function name maps to its own kind", "[lance_like_pushdown]") {
  for (const auto* name : {"prefix", "suffix", "starts_with", "ends_with", "contains"}) {
    REQUIRE((LancePushdownFunctionKindOf(name) == LancePushdownFunctionKind::PREFIX));
  }
  for (const auto* name : {"regexp_matches", "regexp_full_match"}) {
    REQUIRE((LancePushdownFunctionKindOf(name) == LancePushdownFunctionKind::REGEXP));
  }
  for (const auto* name : kLikeOperators) {
    REQUIRE((LancePushdownFunctionKindOf(name) == LancePushdownFunctionKind::LIKE));
  }
  for (const auto* name : {"lower", "upper", "abs", "", "startswith", "regexp_like"}) {
    REQUIRE((LancePushdownFunctionKindOf(name) == LancePushdownFunctionKind::UNSUPPORTED));
  }
}

duckdb::unique_ptr<BoundFunctionExpression> MakeFunction(
    const std::string& name, std::vector<duckdb::unique_ptr<duckdb::Expression>> children) {
  return duckdb::make_uniq<BoundFunctionExpression>(
      BoundScalarFunction(duckdb::make_shared_ptr<ScalarFunction>(
          duckdb::Identifier(name), std::vector<LogicalType>{}, LogicalType::BOOLEAN, nullptr)),
      std::move(children), nullptr);
}

TEST_CASE("The gate and the encoder accept every supported function kind",
          "[lance_like_pushdown]") {
  LanceLikeFixture const fixture;
  const std::vector<std::pair<std::string, size_t>> shapes = {
      {"prefix", 2},   {"suffix", 2},         {"starts_with", 2},      {"ends_with", 2},
      {"contains", 2}, {"regexp_matches", 2}, {"regexp_full_match", 2}};
  for (const auto& [name, arity] : shapes) {
    std::vector<duckdb::unique_ptr<duckdb::Expression>> children;
    children.emplace_back(duckdb::make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0));
    if (arity == 2) {
      children.emplace_back(duckdb::make_uniq<BoundConstantExpression>(Value("a_b")));
    }
    auto fn = MakeFunction(name, std::move(children));
    INFO("name=" << name);
    const LancePushdownVerdict gate =
        CheckLancePushdown(*fn, ResolveColumnS(), LancePushdownTarget::ScanFilter);
    INFO(gate.ToString());
    REQUIRE(gate.pushable);
    REQUIRE_FALSE(fixture.Encode(*fn).empty());
  }
}

TEST_CASE("lower and upper stay out of the scan because DataFusion maps Unicode case differently",
          "[lance_like_pushdown]") {
  LanceLikeFixture const fixture;
  for (const auto* name : {"lower", "upper"}) {
    std::vector<duckdb::unique_ptr<duckdb::Expression>> children;
    children.emplace_back(duckdb::make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0));
    auto fn = MakeFunction(name, std::move(children));
    INFO("name=" << name);
    const LancePushdownVerdict gate =
        CheckLancePushdown(*fn, ResolveColumnS(), LancePushdownTarget::ScanFilter);
    REQUIRE_FALSE(gate.pushable);
    REQUIRE((gate.reason == LancePushdownReject::FUNCTION));
    std::string ir;
    REQUIRE_FALSE(TryBuildLanceExprFilterIR(fixture.get, {"s"}, {LogicalType::VARCHAR}, false, *fn,
                                            ir, {LancePushdownTarget::ScanFilter, nullptr}));
    REQUIRE(ir.empty());
  }
}

TEST_CASE("Regexp pushdown refuses patterns whose engine semantics differ from DuckDB",
          "[lance_like_pushdown]") {
  for (const auto* pattern : {"\\d", "\\w", "\\s", "\\babc\\b", "\\p{L}", "(?:abc)", "(?i)abc",
                              "[a-z&&b]", "[a-z--b]", "[a-z~~b]", "[[:alpha:]]", "a\\.c"}) {
    INFO("unsupported pattern: " << pattern);
    REQUIRE_FALSE(LanceRegexpPatternSupported(pattern));
  }
  for (const auto* pattern : {"", "a.c", "^ali", "[0-9]{4}", "(abc)", "a|b", "a.*?c"}) {
    INFO("supported pattern: " << pattern);
    REQUIRE(LanceRegexpPatternSupported(pattern));
  }

  LanceLikeFixture const fixture;
  for (const auto* pattern : {"\\d", "\\w", "\\s", "(?:abc)"}) {
    auto fn = MakeLike("regexp_matches", pattern, nullptr);
    INFO("pattern=" << pattern);
    const LancePushdownVerdict gate =
        CheckLancePushdown(*fn, ResolveColumnS(), LancePushdownTarget::ScanFilter);
    REQUIRE_FALSE(gate.pushable);
    REQUIRE((gate.reason == LancePushdownReject::PATTERN));
    std::string ir;
    REQUIRE_FALSE(TryBuildLanceExprFilterIR(fixture.get, {"s"}, {LogicalType::VARCHAR}, false, *fn,
                                            ir, {LancePushdownTarget::ScanFilter, nullptr}));
  }
}
