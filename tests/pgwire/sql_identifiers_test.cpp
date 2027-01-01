#include "hyleon/common/text/sql_quote.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/types.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "copy_test_support.hpp"
#include "pg_compat_fixture.hpp"
#include "session_settings.hpp"
#include "sql_escapes.hpp"

using namespace ::hyleon::common;
using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::common::AppendDoubleQuoted;
using ::hyleon::common::AppendQuoteDoubled;
using ::hyleon::pgwire::AppendQuotedIdentifier;
using ::hyleon::pgwire::RewritePostgresSql;
using ::hyleon::pgwire::RewriteScope;
using ::hyleon::testing::CatalogCompatFixture;
using ::hyleon::testing::CopyInSession;
using ::hyleon::testing::CopyInto;
using ::hyleon::testing::Query;
using CopyOptions = ::hyleon::pgwire::CopyOptions;
using CopyTargetColumn = ::hyleon::pgwire::CopyTargetColumn;
using CopyTempFiles = ::hyleon::pgwire::CopyTempFiles;

std::string Doubled(std::string_view value, char quote) {
  std::string out;
  AppendQuoteDoubled(value, quote, out);
  return out;
}

std::string DoubleQuoted(std::string_view value) {
  std::string out;
  AppendDoubleQuoted(value, out);
  return out;
}

std::string QuotedIdentifier(std::string_view value) {
  std::string out;
  AppendQuotedIdentifier(value, out);
  return out;
}

std::string Sqled(std::string_view value) {
  std::string out;
  AppendQuoteDoubled(value, '\'', out);
  return out;
}

std::string QuoteIdent(duckdb::Connection& connection, std::string_view value) {
  const std::string sql = "SELECT pg_catalog.quote_ident(" + Sqled(value) + "::VARCHAR)";
  auto result = connection.Query(sql);
  REQUIRE((result != nullptr));
  if (result->HasError()) {
    INFO(sql);
    INFO(result->GetError());
  }
  REQUIRE((!result->HasError()));
  REQUIRE((result->RowCount() == 1));
  auto chunk = result->Fetch();
  REQUIRE((chunk != nullptr));
  return chunk->GetValue(0, 0).ToString();
}

RewriteScope TwoColumnScope() {
  RewriteScope scope{"hyleon"};
  scope.table_columns = [](const std::string& target) {
    if (target == "t") {
      return std::vector<std::string>{"id", "a\"b"};
    }
    return std::vector<std::string>{};
  };
  return scope;
}

std::string MergeRewrite(std::string_view insert_sql) {
  return RewritePostgresSql(insert_sql, TwoColumnScope());
}

std::vector<CopyTargetColumn> QuotedNameColumns() {
  CopyTargetColumn id;
  id.name = "id";
  id.type = duckdb::LogicalType::INTEGER;
  id.type_oid = ::hyleon::pgwire::pg_oid::kInt4;
  CopyTargetColumn payload;
  payload.name = "a\"b";
  payload.type = duckdb::LogicalType::VARCHAR;
  payload.type_oid = ::hyleon::pgwire::pg_oid::kText;
  return {std::move(id), std::move(payload)};
}

std::string CopyRoundTrip(std::string_view value) {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon-identifiers-copy";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  std::string stored;
  {
    CopyInSession session(CopyInto("t", CopyOptions::Format::Text), QuotedNameColumns(),
                          R"SQL(CREATE TABLE t (id INTEGER, "a""b" VARCHAR))SQL",
                          CopyTempFiles{directory.string(), "hyleon-identifiers-copy"});
    std::string payload = "1\t";
    payload += value;
    payload += "\n";
    session.Write(payload);
    session.Load(1);
    auto result = session.Query(R"SQL(SELECT "a""b" FROM t)SQL");
    REQUIRE((result->RowCount() == 1));
    stored = result->Collection().GetValue(0, 0).ToString();
  }
  std::filesystem::remove_all(directory);
  return stored;
}

}

TEST_CASE("a doubled quote wraps the text and repeats the inner quote", "[pgwire_identifiers]") {
  REQUIRE((Doubled("", '"') == "\"\""));
  REQUIRE((Doubled("plain", '"') == "\"plain\""));
  REQUIRE((Doubled("a\"b", '"') == "\"a\"\"b\""));
  REQUIRE((Doubled("\"\"", '"') == "\"\"\"\"\"\""));
  REQUIRE((Doubled("it's", '\'') == "'it''s'"));
  REQUIRE((Doubled("", '\'') == "''"));
  REQUIRE((Doubled("q\"r", '"') == "\"q\"\"r\""));
}

TEST_CASE("the value returning quote helpers agree with the appending form",
          "[pgwire_identifiers]") {
  for (const char* const value : {"", "plain", "a\"b", "\"", "\"\"", "a b", "a.b", "it's"}) {
    INFO(value);
    REQUIRE((QuoteDoubleQuoted(value) == Doubled(value, '"')));
    REQUIRE((QuoteDoubled(value, '\'') == Doubled(value, '\'')));
    REQUIRE((QuoteDoubleQuoted(value) == DoubleQuoted(value)));
    REQUIRE((QuoteDoubled(value, '"') == QuoteDoubleQuoted(value)));
    REQUIRE((QuoteDoubled(value, '\'') == Sqled(value)));
  }
  REQUIRE((QuoteDoubleQuoted("q\"r") == "\"q\"\"r\""));
  REQUIRE((QuoteDoubled("it's", '\'') == "'it''s'"));
}

TEST_CASE("the double quoted form is the doubled form with a double quote",
          "[pgwire_identifiers]") {
  for (const char* const value : {"", "plain", "a\"b", "\"", "\"\"", "a b", "a.b"}) {
    INFO(value);
    REQUIRE((DoubleQuoted(value) == Doubled(value, '"')));
  }
}

TEST_CASE("a quoted identifier decodes the quoting it is given before doubling it",
          "[pgwire_identifiers]") {
  REQUIRE((QuotedIdentifier("") == "\"\""));
  REQUIRE((QuotedIdentifier("plain") == "\"plain\""));
  REQUIRE((QuotedIdentifier("a b") == "\"a b\""));
  REQUIRE((QuotedIdentifier("a\"b") == "\"a\"\"b\""));
  REQUIRE((QuotedIdentifier("\"plain\"") == "\"plain\""));
  REQUIRE((QuotedIdentifier("\"a\"\"b\"") == "\"a\"\"b\""));
  REQUIRE((QuotedIdentifier("\"\"") == "\"\""));
  REQUIRE((QuotedIdentifier("\"unterminated") == "\"unterminated\""));
  REQUIRE((QuotedIdentifier("a\"") == "\"a\"\"\""));
}

TEST_CASE("a setting value is quoted with the same doubling as an identifier",
          "[pgwire_identifiers]") {
  REQUIRE((QuoteSettingValue("") == "''"));
  REQUIRE((QuoteSettingValue("plain") == "'plain'"));
  REQUIRE((QuoteSettingValue("it's") == "'it''s'"));
  for (const char* const value : {"", "plain", "it's", "'", "''"}) {
    INFO(value);
    REQUIRE((QuoteSettingValue(value) == Doubled(value, '\'')));
  }
}

TEST_CASE("a setting list round trips through its encoding", "[pgwire_identifiers]") {
  const std::vector<std::vector<std::string>> lists = {
      {"public"}, {"$user", "public"},        {"my schema"}, {"a,b"}, {"a.b"},
      {R"(q"r)"}, {"a,b", R"(q"r)", "plain"},
  };
  for (const auto& list : lists) {
    const std::string encoded = EncodeSettingList(list);
    INFO(encoded);
    std::vector<std::string> decoded;
    REQUIRE(SplitSettingList(encoded, decoded));
    REQUIRE((decoded == list));
  }
}

TEST_CASE("quote_ident and the identifier encoder double quotes through one implementation",
          "[pgwire_identifiers][pgwire_catalog_compat]") {
  CatalogCompatFixture fixture;
  for (const char* const value :
       {"", "plain", "a b", "a\"b", "\"", "\"\"", "a\"b\"c", R"("plain")", R"("a""b")"}) {
    INFO(value);
    REQUIRE((QuoteIdent(fixture.connection, value) == DoubleQuoted(value)));
  }
}

TEST_CASE("quote_ident keeps a null and doubles the quotes it is given",
          "[pgwire_identifiers][pgwire_catalog_compat]") {
  CatalogCompatFixture fixture;
  auto result = Query(fixture.connection, "SELECT pg_catalog.quote_ident(NULL)");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).IsNull()));

  result = Query(fixture.connection, R"SQL(SELECT pg_catalog.quote_ident('q"r'))SQL");
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("\"q\"\"r\"")));
}

TEST_CASE("the copy rewrite and the merge rewrite quote a column name the same way",
          "[pgwire_identifiers][pgwire_copy_text]") {
  const std::string merge = MergeRewrite(
      R"sql(INSERT INTO t ("id", "a""b") VALUES (1, 'x') ON CONFLICT ("id") DO NOTHING)sql");
  REQUIRE((
      merge ==
      R"sql(MERGE INTO t USING (VALUES (1, 'x')) AS hyleon_src ("id", "a""b") ON (t."id" = hyleon_src."id") WHEN MATCHED THEN DO NOTHING WHEN NOT MATCHED THEN INSERT ("id", "a""b") VALUES (hyleon_src."id", hyleon_src."a""b"))sql"));

  const std::string merge_spaced =
      MergeRewrite(R"sql(INSERT INTO t ("id") VALUES (1) ON CONFLICT ("id") DO NOTHING)sql");
  REQUIRE((
      merge_spaced ==
      R"sql(MERGE INTO t USING (VALUES (1)) AS hyleon_src ("id") ON (t."id" = hyleon_src."id") WHEN MATCHED THEN DO NOTHING WHEN NOT MATCHED THEN INSERT ("id") VALUES (hyleon_src."id"))sql"));

  REQUIRE((CopyRoundTrip("plain") == "plain"));
  REQUIRE((CopyRoundTrip("a\"b") == "a\"b"));
  REQUIRE((CopyRoundTrip("\"q\"\"r\"") == "\"q\"\"r\""));
  REQUIRE((CopyRoundTrip("\"q\"") == "\"q\""));
  REQUIRE((CopyRoundTrip("\"q") == "\"q"));
  REQUIRE((CopyRoundTrip("\"") == "\""));
  REQUIRE(CopyRoundTrip("").empty());
  REQUIRE((CopyRoundTrip("two words") == "two words"));
}
