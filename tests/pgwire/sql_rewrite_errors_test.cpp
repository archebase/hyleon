#include "hyleon/pgwire/pg_compat.hpp"

#include <cstddef>
#include <string>
#include <string_view>

#include "catch.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parser_options.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::pgwire::RewritePostgresSql;
using ::hyleon::pgwire::RewriteScope;
using ::hyleon::pgwire::SqlBrackets;
using ::hyleon::pgwire::SqlRewriteError;
using ::hyleon::pgwire::SqlRewriteFailure;
using ::hyleon::pgwire::TokenizeSql;

constexpr std::string_view kOperandMessage =
    "PostgreSQL JSON operators require atomic or parenthesized operands; "
    "#> currently requires a constant one-dimensional text[] path";

std::string OperandChain(size_t depth) {
  std::string sql = "SELECT j";
  for (size_t level = 0; level < depth; level++) {
    sql += " #> (";
  }
  sql += " '{a}'";
  for (size_t level = 0; level < depth; level++) {
    sql += ")";
  }
  return sql;
}

std::string SiblingNumericCast(size_t count) {
  std::string sql = "SELECT 1::numeric";
  for (size_t item = 1; item < count; item++) {
    sql += " + 1::numeric";
  }
  return sql;
}

std::string NestedNumericCast(size_t depth) {
  std::string sql = "SELECT ";
  for (size_t level = 0; level < depth; level++) {
    sql += "c" + std::to_string(level) + "::numeric::numeric * 0 + (";
  }
  sql += "1";
  for (size_t level = 0; level < depth; level++) {
    sql += ")::numeric";
  }
  return sql;
}

std::string ChainedNumericCast(size_t depth) {
  std::string sql = "SELECT x";
  for (size_t level = 0; level < depth; level++) {
    sql += "::numeric";
  }
  return sql;
}

std::string IndexedNumericCast(size_t depth) {
  std::string sql = "SELECT x";
  for (size_t level = 0; level < depth; level++) {
    sql += "[1]";
  }
  sql += "::numeric";
  return sql;
}

std::string ChainedCountDivisor(size_t depth) {
  std::string sql = "SELECT round((1 / 1.0 / ";
  for (size_t level = 0; level < depth; level++) {
    sql += "nullif(";
  }
  sql += "count(*)";
  for (size_t level = 0; level < depth; level++) {
    sql += ",0)";
  }
  sql += ")::numeric, 2) FROM range(3) t";
  return sql;
}

std::string ChainedJsonCastOperand(size_t depth, const char* op) {
  std::string sql = "SELECT x";
  for (size_t level = 0; level < depth; level++) {
    sql += "::int8";
  }
  sql += " ";
  sql += op;
  sql += " '{a}'";
  return sql;
}

TEST_CASE("a JSON expression the rewrite cannot parse reports the operand contract",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  for (const char* const query :
       {"SELECT j #>> '{a}'", "SELECT j ?| ARRAY['a']", "SELECT j ?& ARRAY['a']",
        "SELECT 1 + 2 #> '{x}'", "SELECT j #> paths"}) {
    INFO(query);
    SqlRewriteError failure;
    REQUIRE(RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure).empty());
    REQUIRE(failure.has_value());
    if (failure.has_value()) {
      const SqlRewriteFailure& reported = *failure;
      REQUIRE((reported.message == std::string(kOperandMessage)));
      REQUIRE((reported.sqlstate == "0A000"));
    }
  }
  REQUIRE_FALSE(RewritePostgresSql("SELECT 1", RewriteScope{"hyleon"}).empty());
}

TEST_CASE("a JSON rewrite that keeps editing past its pass budget reports the operand contract",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  const std::string query = OperandChain(300);
  SqlRewriteError failure;
  REQUIRE(RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure).empty());
  REQUIRE(failure.has_value());
  if (failure.has_value()) {
    const SqlRewriteFailure& reported = *failure;
    REQUIRE((reported.message == std::string(kOperandMessage)));
    REQUIRE((reported.sqlstate == "0A000"));
  }
}

TEST_CASE("an unbalanced JSON expression reports a syntax error",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  const std::string query = "SELECT j #> '{a}' + (1";
  REQUIRE_FALSE(TokenizeSql(query, SqlBrackets::ParenthesesAndSquares).balanced);
  SqlRewriteError failure;
  REQUIRE(RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure).empty());
  REQUIRE(failure.has_value());
  if (failure.has_value()) {
    const SqlRewriteFailure& reported = *failure;
    REQUIRE((reported.message == "unbalanced PostgreSQL JSON expression"));
    REQUIRE((reported.sqlstate == "42601"));
  }
}

TEST_CASE("a JSON operator with no right operand reports the operand contract instead of throwing",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  for (const char* const query :
       {"SELECT j #>", "SELECT j #> ", "SELECT j #>\n", "SELECT '{}'::jsonb #>"}) {
    INFO(query);
    SqlRewriteError failure;
    std::string rewritten;
    REQUIRE_NOTHROW(rewritten = RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure));
    REQUIRE(rewritten.empty());
    REQUIRE(failure.has_value());
    if (failure.has_value()) {
      const SqlRewriteFailure& reported = *failure;
      REQUIRE((reported.message == std::string(kOperandMessage)));
      REQUIRE((reported.sqlstate == "0A000"));
    }
  }
}

TEST_CASE("a JSON rewrite that produces unparsable SQL is skipped instead of throwing",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  const std::string query = "SELECT jsonb_array_elements('[]'::jsonb) x";
  SqlRewriteError failure;
  std::string rewritten;
  REQUIRE_NOTHROW(rewritten = RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure));
  REQUIRE_FALSE(failure.has_value());
  REQUIRE((rewritten == query));
}

TEST_CASE("a bare numeric cast below the nesting limit rewrites without reporting a failure",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  for (const size_t depth : {3, 20, 50}) {
    const std::string query = NestedNumericCast(depth);
    SqlRewriteError failure;
    const std::string rewritten = RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure);
    INFO(depth);
    REQUIRE_FALSE(failure.has_value());
    REQUIRE((rewritten.find("__hyleon_numeric") != std::string::npos));
  }
}

TEST_CASE("a chained round divisor nested deeper than the stack rewrites instead of crashing",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  const std::string query = ChainedCountDivisor(50000);
  SqlRewriteError failure;
  std::string rewritten;
  REQUIRE_NOTHROW(rewritten = RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure));
  REQUIRE_FALSE(failure.has_value());
  REQUIRE((rewritten != query));
  REQUIRE((rewritten.find("list_transform([struct_pack(n := (1), d := (") != std::string::npos));
}

TEST_CASE("a numeric cast chain past the compatibility limit is refused at the limit",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  const std::string query = ChainedNumericCast(60000);
  SqlRewriteError failure;
  REQUIRE_NOTHROW(RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure));
  REQUIRE(failure.has_value());
  if (failure.has_value()) {
    REQUIRE((failure->sqlstate == "54000"));
    REQUIRE((failure->message == "bare numeric cast nesting exceeds the compatibility limit"));
  }
}

TEST_CASE(
    "an indexed numeric cast chain past the limit is refused instead of overflowing the stack",
    "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  const std::string query = IndexedNumericCast(80000);
  SqlRewriteError failure;
  REQUIRE_NOTHROW(RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure));
  REQUIRE(failure.has_value());
  if (failure.has_value()) {
    REQUIRE((failure->sqlstate == "54000"));
    REQUIRE((failure->message == "bare numeric cast nesting exceeds the compatibility limit"));
  }
}

TEST_CASE("a JSON operator on a long cast chain rewrites instead of overflowing the stack",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  for (const char* const op : {"?", "#>"}) {
    const std::string query = ChainedJsonCastOperand(150000, op);
    SqlRewriteError failure;
    std::string rewritten;
    INFO(op);
    REQUIRE_NOTHROW(rewritten = RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure));
    REQUIRE_FALSE(failure.has_value());
    REQUIRE((!rewritten.empty()));
  }
  for (const char* const op : {"?", "#>"}) {
    const std::string query = ChainedJsonCastOperand(5, op);
    SqlRewriteError failure;
    const std::string rewritten = RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure);
    INFO(op);
    REQUIRE_FALSE(failure.has_value());
    REQUIRE((rewritten.find("jsonb_exists(") != std::string::npos ||
             rewritten.find("json_extract(") != std::string::npos ||
             rewritten.find("__hyleon_jsonb_path(") != std::string::npos));
  }
}

TEST_CASE("a flat numeric cast chain past the stack rewrites instead of crashing",
          "[pgwire_catalog_compat][pgwire_catalog_compat_rewrite][rewrite]") {
  const std::string query = SiblingNumericCast(60000);
  SqlRewriteError failure;
  std::string rewritten;
  REQUIRE_NOTHROW(rewritten = RewritePostgresSql(query, RewriteScope{"hyleon"}, &failure));
  REQUIRE_FALSE(failure.has_value());
  size_t rewritten_casts = 0;
  for (size_t at = 0; (at = rewritten.find("__hyleon_numeric", at)) != std::string::npos; at++) {
    rewritten_casts++;
  }
  REQUIRE((rewritten_casts == 60000));
}

}
