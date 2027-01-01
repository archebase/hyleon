#include "pg_compat_fixture.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"

using namespace ::hyleon::common;

namespace {

using ::hyleon::common::FoldAscii;
using ::hyleon::pgwire::SqlText;
using ::hyleon::testing::Rewrite;

void CheckTokenText(const SqlText& text) {
  const std::string_view sql = text.sql();
  REQUIRE(text.tokens().balanced);
  for (const auto& item : text.tokens().items) {
    INFO(item.text);
    REQUIRE((item.text == sql.substr(item.begin, item.end - item.begin)));
    REQUIRE((item.folded == FoldAscii(item.text)));
  }
  for (const auto& comment : text.tokens().comments) {
    INFO(comment.text);
    REQUIRE((comment.text == sql.substr(comment.begin, comment.end - comment.begin)));
  }
}

}

TEST_CASE("SQL word lookup folds mixed case input",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  const auto tokens = TokenizeSql("SeLeCt 1 fRoM tAbLe");
  REQUIRE(tokens.Word(0, "select"));
  REQUIRE(tokens.Word(0, "SELECT"));
  REQUIRE(tokens.Word(2, "from"));
  REQUIRE(tokens.Word(3, "table"));
  REQUIRE_FALSE(tokens.Word(0, "insert"));
  REQUIRE_FALSE(tokens.Word(1, "select"));
  REQUIRE_FALSE(tokens.Word(4, "table"));
}

TEST_CASE("SQL tokenization keeps unclosed, dollar-quoted and commented boundaries",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  const std::vector<std::string> statements = {
      "SELECT 'unterminated",
      "SELECT \"unterminated",
      "SELECT $$jsonb #> '{a}'$$",
      "SELECT $tag$ jsonb #> '{a}' $tag$",
      "SELECT 1 /* jsonb #> '{a}' */",
      "SELECT 1 /* create table t (a serial) */",
      "SELECT 1 -- explain select jsonb #> '{a}'\n",
  };
  for (const auto& statement : statements) {
    INFO(statement);
    const std::string rewritten = Rewrite(statement);
    REQUIRE((rewritten == statement));
  }
}

TEST_CASE("SQL tokenization rewrites operators outside quoted and commented text",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  const std::string dollar = "SELECT $$jsonb #> '{a}'$$, '{\"a\":1}'::jsonb #> '{a}'";
  const std::string dollar_rewritten = Rewrite(dollar);
  INFO(dollar_rewritten);
  REQUIRE((dollar_rewritten.find("$$jsonb #> '{a}'$$") != std::string::npos));
  REQUIRE((dollar_rewritten.find("::jsonb #>") == std::string::npos));
  REQUIRE((Rewrite(dollar_rewritten) == dollar_rewritten));

  const std::string commented = "SELECT 1 /* jsonb #> '{a}' */, '{\"a\":1}'::jsonb #> '{a}'";
  const std::string commented_rewritten = Rewrite(commented);
  INFO(commented_rewritten);
  REQUIRE((commented_rewritten.find("/* jsonb #> '{a}' */") != std::string::npos));
  REQUIRE((commented_rewritten.find("::jsonb #>") == std::string::npos));
  REQUIRE((Rewrite(commented_rewritten) == commented_rewritten));
}

TEST_CASE("SQL text keeps every token on its own buffer across a move",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][tokens]") {
  const std::string sql = "SELECT a::numeric /* kept */ FROM t WHERE b = 'x'";
  SqlText text(std::string(sql), SqlBrackets::ParenthesesAndSquares);
  CheckTokenText(text);

  SqlText moved(std::move(text));
  CheckTokenText(moved);

  SqlText assigned;
  assigned = std::move(moved);
  REQUIRE_FALSE(assigned.empty());
  REQUIRE((assigned.sql() == sql));
  REQUIRE((assigned.tokens().items.size() + assigned.tokens().comments.size() > 0));
  CheckTokenText(assigned);
}

TEST_CASE("a matching parenthesis is read off the shared bracket table",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][parens]") {
  const SqlText text(std::string("SELECT (a, (b)) FROM t"), SqlBrackets::ParenthesesAndSquares);
  const auto& tokens = text.tokens();
  REQUIRE((tokens.items.size() == 10));
  REQUIRE((tokens.CloseOf(1) == 7));
  REQUIRE((tokens.CloseOf(4) == 6));
  REQUIRE((tokens.CloseOf(0) == SqlTokens::kMissing));
  REQUIRE((tokens.CloseOf(2) == SqlTokens::kMissing));
  REQUIRE((tokens.CloseOf(tokens.items.size()) == SqlTokens::kMissing));
}

TEST_CASE("an unmatched parenthesis has no close and the table stays unbalanced",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][parens]") {
  const SqlText open(std::string("SELECT (a, b FROM t"), SqlBrackets::ParenthesesAndSquares);
  REQUIRE(!open.tokens().balanced);
  REQUIRE((open.tokens().CloseOf(1) == SqlTokens::kMissing));

  const SqlText close(std::string("SELECT a, b) FROM t"), SqlBrackets::ParenthesesAndSquares);
  REQUIRE(!close.tokens().balanced);
  REQUIRE((close.tokens().CloseOf(0) == SqlTokens::kMissing));

  const SqlText crossed(std::string("SELECT (a] FROM t"), SqlBrackets::ParenthesesAndSquares);
  REQUIRE(!crossed.tokens().balanced);
  REQUIRE((crossed.tokens().CloseOf(1) == SqlTokens::kMissing));
}

TEST_CASE("a square bracket is paired by the table but is not a parenthesis",
          "[pgwire_catalog_compat][pgwire_catalog_compat_tokens][parens]") {
  const SqlText squares(std::string("SELECT a[1]"), SqlBrackets::ParenthesesAndSquares);
  REQUIRE(squares.tokens().balanced);
  REQUIRE((squares.tokens().PairAt(2) == 4));
  REQUIRE((squares.tokens().CloseOf(2) == SqlTokens::kMissing));

  const SqlText round(std::string("SELECT a[1]"), SqlBrackets::Parentheses);
  REQUIRE((round.tokens().PairAt(2) == SqlTokens::kMissing));
}
