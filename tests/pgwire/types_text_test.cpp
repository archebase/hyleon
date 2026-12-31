#include "duckdb.hpp"
#include "hyleon/pgwire/session.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "catch.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::Deployment;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::Run;
using ::hyleon::testing::SessionOptionsFor;

struct TextCase {
  const char* name;
  const char* expression;
  const char* expected;
};

constexpr auto kCases = std::to_array<TextCase>({
    {"date", "DATE '2020-02-29'", "2020-02-29"},
    {"date_bc", "DATE '-0001-12-31'", "0002-12-31 (BC)"},
    {"date_inf", "DATE 'infinity'", "infinity"},
    {"time_us", "TIME '12:34:56.789012'", "12:34:56.789012"},
    {"time_ns", "CAST('12:34:56.789012345' AS TIME_NS)", "12:34:56.789012345"},
    {"time_tz", "TIMETZ '12:34:56.789+05:30'", "12:34:56.789+05:30"},
    {"time_tz_neg", "TIMETZ '01:02:03-03:04:05'", "01:02:03-03:04:05"},
    {"timestamp", "TIMESTAMP '2020-02-29 12:34:56.789012'", "2020-02-29 12:34:56.789012"},
    {"timestamp_inf", "TIMESTAMP '-infinity'", "-infinity"},
    {"timestamp_s", "CAST('2020-02-29 12:34:56' AS TIMESTAMP_S)", "2020-02-29 12:34:56"},
    {"timestamp_ms", "CAST('2020-02-29 12:34:56.789' AS TIMESTAMP_MS)", "2020-02-29 12:34:56.789"},
    {"timestamp_ns", "CAST('2020-02-29 12:34:56.789012345' AS TIMESTAMP_NS)",
     "2020-02-29 12:34:56.789012345"},
    {"timestamptz", "TIMESTAMPTZ '2020-02-29 12:34:56.789012+05:30'",
     "2020-02-29 07:04:56.789012+00"},
    {"timestamptz_ns", "strptime('2020-02-29 12:34:56.789012345+05:30', '%Y-%m-%d %H:%M:%S.%n%z')",
     "2020-02-29 07:04:56.789012345+00"},
    {"interval", "INTERVAL '1 year 2 months 3 days 04:05:06.007008'",
     "1 year 2 months 3 days 04:05:06.007008"},
    {"interval_neg", "INTERVAL '-1 month -2 days -03:04:05'", "-1 month -2 days -03:04:05"},
    {"decimal_4_2", "-12.34::DECIMAL(4,2)", "-12.34"},
    {"decimal_9_4", "12345.6789::DECIMAL(9,4)", "12345.6789"},
    {"decimal_18_4", "-12345678901234.5678::DECIMAL(18,4)", "-12345678901234.5678"},
    {"decimal_38_6", "12345678901234567890123456789012.345678::DECIMAL(38,6)",
     "12345678901234567890123456789012.345678"},
    {"decimal_38_0", "-12345678901234567890123456789012345678::DECIMAL(38,0)",
     "-12345678901234567890123456789012345678"},
    {"hugeint", "170141183460469231731687303715884105727::HUGEINT",
     "170141183460469231731687303715884105727"},
    {"hugeint_min", "CAST('-170141183460469231731687303715884105728' AS HUGEINT)",
     "-170141183460469231731687303715884105728"},
    {"hugeint_neg", "-1234567890123456789::HUGEINT", "-1234567890123456789"},
    {"uhugeint", "340282366920938463463374607431768211455::UHUGEINT",
     "340282366920938463463374607431768211455"},
    {"bignum", "CAST('123456789012345678901234567890' AS BIGNUM)",
     "123456789012345678901234567890"},
    {"bignum_neg", "CAST('-123456789012345678901234567890' AS BIGNUM)",
     "-123456789012345678901234567890"},
    {"bignum_zero", "CAST('0' AS BIGNUM)", "0"},
    {"uuid", "UUID '12345678-1234-5678-1234-567812345678'", "12345678-1234-5678-1234-567812345678"},
    {"uuid_zero", "UUID '00000000-0000-0000-0000-000000000000'",
     "00000000-0000-0000-0000-000000000000"},
    {"enum", "CAST('happy' AS ENUM('sad', 'ok', 'happy'))", "happy"},
    {"enum_first", "CAST('sad' AS ENUM('sad', 'ok', 'happy'))", "sad"},
    {"decimal_2_2", "0.5::DECIMAL(2,2)", ".50"},
    {"decimal_4_2_small", "0.05::DECIMAL(4,2)", "0.05"},
    {"decimal_18_4_zero", "0::DECIMAL(18,4)", "0.0000"},
    {"decimal_38_10", "-0.0000000001::DECIMAL(38,10)", "-0.0000000001"},
    {"decimal_38_10_neg_int", "-1234567890123456789012345678.0123456789::DECIMAL(38,10)",
     "-1234567890123456789012345678.0123456789"},
    {"date_year_10000", "DATE '10000-01-01'", "10000-01-01"},
    {"date_year_100000", "DATE '100000-01-01'", "100000-01-01"},
    {"time_ns_zero_frac", "CAST('01:02:03' AS TIME_NS)", "01:02:03"},
    {"time_ns_trailing", "CAST('01:02:03.340000000' AS TIME_NS)", "01:02:03.34"},
    {"timestamp_ns_zero", "CAST('2020-01-01 00:00:00' AS TIMESTAMP_NS)", "2020-01-01 00:00:00"},
    {"timestamp_ns_micro", "CAST('2020-01-01 00:00:00.5' AS TIMESTAMP_NS)",
     "2020-01-01 00:00:00.5"},
    {"timestamptz_ns_zero",
     "strptime('2020-01-01 00:00:00.000000000+00', '%Y-%m-%d %H:%M:%S.%n%z')",
     "2020-01-01 00:00:00+00"},
    {"time_tz_seconds", "TIMETZ '01:02:03+03:04:05'", "01:02:03+03:04:05"},
    {"interval_zero", "INTERVAL 0 SECOND", "00:00:00"},
    {"interval_micros", "INTERVAL 0.000001 SECOND", "00:00:00.000001"},
    {"uhugeint_zero", "0::UHUGEINT", "0"},
    {"bignum_big",
     "CAST('"
     "123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123"
     "4567890' AS BIGNUM)",
     "123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123"
     "4567890"},
    {"varchar", "'plain'", "plain"},
    {"char_cast", "'plain'::CHAR", "plain"},
});

class TextSession {
public:
  explicit TextSession(const std::string& timezone = "UTC") {
    REQUIRE(Run(deployment_, "ATTACH ':memory:' AS hyleon"));
    session_ = ::hyleon::testing::StartSession(
        deployment_.database, SessionOptionsFor(deployment_.default_catalog, "hyleon", timezone),
        "hyleon_types_text", sink_);
    REQUIRE((session_ != nullptr));
  }

  void SetTimeZone(const std::string& zone) {
    sink_.Reset();
    session_->SimpleQuery("SET TimeZone = '" + zone + "'", sink_);
    REQUIRE(sink_.ErrorMessage().empty());
  }

  [[nodiscard]] std::optional<std::string> SimpleQueryValue(const std::string& expression) {
    sink_.Reset();
    session_->SimpleQuery("SELECT " + expression + " AS v", sink_);
    REQUIRE(sink_.ErrorMessage().empty());
    const std::vector<std::optional<std::string>> values = sink_.FirstColumnValues();
    REQUIRE((values.size() == 1));
    return values[0];
  }

  [[nodiscard]] std::string CopyText(const std::string& expression) {
    sink_.Reset();
    session_->SimpleQuery("COPY (SELECT " + expression + " AS v) TO STDOUT (FORMAT text)", sink_);
    REQUIRE(sink_.ErrorMessage().empty());
    return sink_.CopyData();
  }

  [[nodiscard]] std::string CopyTextQuery(const std::string& query) {
    sink_.Reset();
    session_->SimpleQuery("COPY (" + query + ") TO STDOUT (FORMAT text)", sink_);
    REQUIRE(sink_.ErrorMessage().empty());
    return sink_.CopyData();
  }

  [[nodiscard]] std::vector<std::optional<std::string>> SimpleQueryValues(
      const std::string& query) {
    sink_.Reset();
    session_->SimpleQuery(query, sink_);
    REQUIRE(sink_.ErrorMessage().empty());
    return sink_.FirstColumnValues();
  }

private:
  Deployment deployment_;
  RecordingSink sink_;
  std::unique_ptr<::hyleon::pgwire::Session> session_;
};

}

TEST_CASE("a text result renders the column types without a per-cell value", "[pgwire_session]") {
  TextSession session;
  for (const TextCase& item : kCases) {
    INFO(item.name);
    CHECK((session.SimpleQueryValue(item.expression) == std::optional<std::string>(item.expected)));
    CHECK((session.CopyText(item.expression) == std::string(item.expected) + "\n"));
  }
}

struct ZonedTextCase {
  const char* name;
  const char* expression;
  const char* utc;
  const char* shanghai;
};

constexpr auto kZonedCases = std::to_array<ZonedTextCase>({
    {"timestamptz", "TIMESTAMPTZ '2020-02-29 12:34:56.789012+05:30'",
     "2020-02-29 07:04:56.789012+00", "2020-02-29 15:04:56.789012+08"},
    {"timestamptz_ns", "strptime('2020-02-29 12:34:56.789012345+05:30', '%Y-%m-%d %H:%M:%S.%n%z')",
     "2020-02-29 07:04:56.789012345+00", "2020-02-29 15:04:56.789012345+08"},
});

TEST_CASE("a TIMESTAMPTZ text result renders in the session timezone", "[pgwire_session]") {
  TextSession utc;
  TextSession configured("Asia/Shanghai");
  TextSession switched;
  switched.SetTimeZone("Asia/Shanghai");

  for (const ZonedTextCase& item : kZonedCases) {
    INFO(item.name);
    CHECK((utc.SimpleQueryValue(item.expression) == std::optional<std::string>(item.utc)));
    CHECK((utc.CopyText(item.expression) == std::string(item.utc) + "\n"));
    CHECK((configured.SimpleQueryValue(item.expression) ==
           std::optional<std::string>(item.shanghai)));
    CHECK((configured.CopyText(item.expression) == std::string(item.shanghai) + "\n"));
    CHECK(
        (switched.SimpleQueryValue(item.expression) == std::optional<std::string>(item.shanghai)));
    CHECK((switched.CopyText(item.expression) == std::string(item.shanghai) + "\n"));
  }
}

TEST_CASE("a nested array text result keeps its braces, commas and NULLs", "[pgwire_session]") {
  TextSession session;
  CHECK((session.SimpleQueryValue("[[1, 2], [3, 4]]") ==
         std::optional<std::string>("{{1,2},{3,4}}")));
  CHECK((session.SimpleQueryValue("[[1, NULL], [NULL, 4]]") ==
         std::optional<std::string>("{{1,NULL},{NULL,4}}")));
  CHECK((session.SimpleQueryValue("['a', 'b c']") == std::optional<std::string>("{a,\"b c\"}")));
}

TEST_CASE("a deeply nested list text result renders without recursing on the stack",
          "[pgwire_session]") {
  TextSession session;
  const std::vector<std::optional<std::string>> setting =
      session.SimpleQueryValues("SET max_expression_depth = 1000000");
  CHECK(setting.empty());
  constexpr size_t kDepth = 300;
  std::string json(kDepth, '[');
  json += "1";
  json.append(kDepth, ']');
  std::string type = "INTEGER";
  for (size_t level = 0; level < kDepth; level++) {
    type += "[]";
  }
  const std::string expression = "CAST(json_extract('" + json + "', '$') AS " + type + ")";
  const std::optional<std::string> text = session.SimpleQueryValue(expression);
  REQUIRE((text == std::string("{" + std::string(kDepth - 1, '{') + "1" +
                               std::string(kDepth - 1, '}') + "}")));
}

TEST_CASE("an array element renders like the scalar column of the same value", "[pgwire_session]") {
  TextSession session;
  const std::vector<std::string> expressions = {
      "DATE '-0001-01-01'",
      "TIMESTAMP '2020-02-29 12:34:56'",
      "TIME '12:34:56'",
      "INTERVAL 1 DAY",
      "DECIMAL '123.456'",
      "HUGEINT '170141183460469231731687303715884105727'",
      "UUID '01020304-0506-0708-0900-0a0b0c0d0e0f'",
  };
  for (const auto& expression : expressions) {
    const std::string scalar = session.SimpleQueryValue(expression).value_or("<null>");
    const std::string element = session.SimpleQueryValue("[" + expression + "]").value_or("");
    INFO(expression << " scalar=" << scalar << " element=" << element);
    REQUIRE((element.size() >= 2 && element.front() == '{' && element.back() == '}'));
    const std::string payload = element.substr(1, element.size() - 2);
    REQUIRE((payload.find(scalar) != std::string::npos));
  }
}

TEST_CASE("a TIMESTAMPTZ array element renders like the scalar column of the same value",
          "[pgwire_session]") {
  const std::string scalar = "TIMESTAMPTZ '2020-02-29 12:34:56.789012+05:30'";
  TextSession utc;
  CHECK((utc.SimpleQueryValue("[" + scalar + "]") ==
         std::optional<std::string>(R"({"2020-02-29 07:04:56.789012+00"})")));

  TextSession configured("Asia/Shanghai");
  CHECK((configured.SimpleQueryValue("[" + scalar + "]") ==
         std::optional<std::string>(R"({"2020-02-29 15:04:56.789012+08"})")));

  const std::string nanos =
      "strptime('2020-02-29 12:34:56.789012345+05:30', '%Y-%m-%d %H:%M:%S.%n%z')";
  CHECK((configured.SimpleQueryValue("[" + nanos + "]") ==
         std::optional<std::string>(R"({"2020-02-29 15:04:56.789012345+08"})")));
}

TEST_CASE("a text result keeps a NULL and a second row of every column", "[pgwire_session]") {
  TextSession session;
  CHECK_FALSE(session.SimpleQueryValue("CAST(NULL AS DATE)").has_value());
  CHECK((session.CopyText("CAST(NULL AS DATE)") == "\\N\n"));

  const std::string rows =
      "SELECT DATE '2020-01-01' AS d, CAST(1.50 AS DECIMAL(5,2)) AS n, "
      "CAST('00000000-0000-0000-0000-000000000001' AS UUID) AS u, "
      "CAST('2020-01-01 00:00:00' AS TIMESTAMP) AS ts "
      "UNION ALL "
      "SELECT DATE '1999-12-31', CAST(-2.25 AS DECIMAL(5,2)), "
      "CAST('00000000-0000-0000-0000-000000000002' AS UUID), "
      "CAST('1999-12-31 23:59:59.5' AS TIMESTAMP)";
  CHECK((session.CopyTextQuery(rows) ==
         "2020-01-01\t1.50\t00000000-0000-0000-0000-000000000001\t2020-01-01 00:00:00\n"
         "1999-12-31\t-2.25\t00000000-0000-0000-0000-000000000002\t"
         "1999-12-31 23:59:59.5\n"));

  CHECK((session.SimpleQueryValues("SELECT DATE '2020-01-01' AS v UNION ALL SELECT DATE "
                                   "'1999-12-31'") ==
         std::vector<std::optional<std::string>>{"2020-01-01", "1999-12-31"}));
}

TEST_CASE("a text result renders a blob as bytea hex", "[pgwire_session]") {
  TextSession session;
  CHECK((session.SimpleQueryValue("from_hex('00DEADff')") ==
         std::optional<std::string>("\\x00deadff")));
  CHECK((session.SimpleQueryValue("from_hex('')") == std::optional<std::string>("\\x")));

  const std::string rows = "SELECT from_hex('dead') AS b UNION ALL SELECT from_hex('beef')";
  CHECK((session.SimpleQueryValues(rows) ==
         std::vector<std::optional<std::string>>{"\\xdead", "\\xbeef"}));
}
