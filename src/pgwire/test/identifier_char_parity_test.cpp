#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "../detail/session_scan.hpp"
#include "catch.hpp"
#include "hyleon/common/text/identifier_char.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::text;

namespace {

using ::hyleon::pgwire::NextLexeme;
using ::hyleon::pgwire::SkipDollarQuoted;
using ::hyleon::pgwire::SplitTopLevel;
using ::hyleon::pgwire::SqlLexemeKind;

std::string CjkColumn() {
  return "\xE4\xB8\xAD\xE6\x96\x87";
}

void RequireWordCut(const std::string& sql, const std::string& expected_text,
                    std::size_t expected_length) {
  INFO(sql);
  std::size_t position = 0;
  const auto lexeme = NextLexeme(sql, position);
  REQUIRE((lexeme.kind == SqlLexemeKind::Word));
  REQUIRE((std::string(lexeme.text) == expected_text));
  REQUIRE((static_cast<std::size_t>(lexeme.end) == expected_length));
}

}

TEST_CASE("an unquoted identifier ends at the first byte that is not an identifier byte",
          "[pgwire_identifier_char]") {
  RequireWordCut("column_name$1 rest", "column_name$1", 13);
  RequireWordCut("abc" + CjkColumn(), "abc", 3);
  RequireWordCut("abc-def", "abc", 3);
}

TEST_CASE("a quoted name still carries the bytes that are not identifier bytes",
          "[pgwire_identifier_char]") {
  const std::string quoted_sql = "\"" + CjkColumn() + "\"";
  size_t position = 0;
  const auto quoted = NextLexeme(quoted_sql, position);
  REQUIRE((quoted.kind == SqlLexemeKind::QuotedIdentifier));
  REQUIRE((quoted.text == quoted_sql));
}

TEST_CASE("the dollar-quoted tag follows the identifier byte rule", "[pgwire_identifier_char]") {
  REQUIRE((SkipDollarQuoted("$$a$$", 0) == 5));
  REQUIRE((SkipDollarQuoted("$a$b$a$", 0) == 7));
  REQUIRE((SkipDollarQuoted("$a $_a_$", 0) == 1));
  REQUIRE((SkipDollarQuoted("$1$a$1$", 0) == 7));
  REQUIRE((SkipDollarQuoted("$a-b$a-b$", 0) == 1));
  REQUIRE((SkipDollarQuoted("$"
                            "\xE4"
                            "$x",
                            0) == 1));
  REQUIRE((SkipDollarQuoted("$a$" + CjkColumn() + "$a$x", 0) == 3 + CjkColumn().size() + 3));
  REQUIRE((SkipDollarQuoted("$a.b$a.b$", 0) == 1));

  const std::string split_sql = "a,$$b,c$$,d";
  const std::vector<std::string_view> split = SplitTopLevel(split_sql, ',');
  REQUIRE((split.size() == 3));
  REQUIRE((split[1] == "$$b,c$$"));
}

TEST_CASE("the pgwire word scan agrees with the identifier predicate", "[pgwire_identifier_char]") {
  std::vector<char> probes;
  for (int value = 0; value <= 0xFF; value++) {
    probes.push_back(static_cast<char>(static_cast<unsigned char>(value)));
  }
  for (const char byte : CjkColumn()) {
    probes.push_back(byte);
  }

  for (const char first : probes) {
    for (const char second : probes) {
      const std::string sql = {first, second};
      const bool continues = IsIdentifierChar(first) && IsIdentifierChar(second);
      size_t position = 0;
      const auto lexeme = NextLexeme(sql, position);
      INFO(static_cast<int>(static_cast<unsigned char>(first)));
      INFO(static_cast<int>(static_cast<unsigned char>(second)));
      if (IsIdentifierChar(first) && !continues && first != '$' && second != '$') {
        REQUIRE((lexeme.kind == SqlLexemeKind::Word));
        REQUIRE((lexeme.end == 1));
        REQUIRE((lexeme.text == sql.substr(0, 1)));
      }
    }
  }
}
