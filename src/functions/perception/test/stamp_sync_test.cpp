#include "duckdb/hyleon/functions/perception/stamp_sync.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
using namespace ::hyleon::testing;

namespace duckdb::hyleon::functions::perception {

using ::hyleon::testing::EngineFixture;

TEST_CASE("equal stamps pair one to one", "[stamp_sync]") {
  const std::vector<int64_t> stamps = {100, 200, 300};
  const auto pairs = MatchStamps(stamps, stamps, 0);
  REQUIRE((pairs.size() == 3));
  REQUIRE((pairs[0] == std::make_pair<int64_t, int64_t>(0, 0)));
  REQUIRE((pairs[2] == std::make_pair<int64_t, int64_t>(2, 2)));
}

TEST_CASE("a delay inside the tolerance still pairs", "[stamp_sync]") {
  const std::vector<int64_t> left = {1000000000, 1030000000, 1060000000};
  const std::vector<int64_t> right = {1003000000, 1033000000, 1063000000};
  const auto pairs = MatchStamps(left, right, 5000000);
  REQUIRE((pairs.size() == 3));
}

TEST_CASE("a delay outside the tolerance drops the frame", "[stamp_sync]") {
  const std::vector<int64_t> left = {1000000000, 1030000000};
  const std::vector<int64_t> right = {1003000000, 1033000000};
  REQUIRE(MatchStamps(left, right, 1000000).empty());
}

TEST_CASE("a pairing keeps every stamp that has a partner", "[stamp_sync]") {
  struct PairCase {
    const char* name;
    std::vector<int64_t> reference;
    std::vector<int64_t> candidate;
    std::vector<std::pair<int64_t, int64_t>> expected;
  };
  const std::vector<PairCase> kCases = {
      {"lost frame", {100, 200, 300}, {200, 300}, {{1, 0}, {2, 1}}},
      {"repeated stamps", {100, 100, 200}, {100, 200}, {{0, 0}, {2, 1}}},
  };

  for (const auto& test_case : kCases) {
    INFO(test_case.name);
    const auto pairs = MatchStamps(test_case.reference, test_case.candidate, 0);
    REQUIRE((pairs.size() == test_case.expected.size()));
    for (size_t index = 0; index < test_case.expected.size(); ++index) {
      REQUIRE((pairs[index] == test_case.expected[index]));
    }
  }
}

TEST_CASE("a negative tolerance is refused", "[stamp_sync]") {
  const std::vector<int64_t> stamps = {100};
  REQUIRE_THROWS_AS(MatchStamps(stamps, stamps, -1), InvalidInputException);
}

TEST_CASE("an out of order stream is refused", "[stamp_sync]") {
  struct RejectionCase {
    const char* name;
    std::vector<int64_t> reference;
    std::vector<int64_t> candidate;
  };
  const std::vector<RejectionCase> kCases = {
      {"reference", {300, 100}, {100, 300}},
      {"candidate", {100, 200}, {200, 100}},
  };

  for (const auto& test_case : kCases) {
    INFO(test_case.name);
    REQUIRE_THROWS_AS(MatchStamps(test_case.reference, test_case.candidate, 0),
                      InvalidInputException);
  }
}

TEST_CASE("the widest stamp gap never pairs", "[stamp_sync]") {
  const auto minimum = std::numeric_limits<int64_t>::min();
  const auto maximum = std::numeric_limits<int64_t>::max();
  const std::vector<int64_t> lowest = {minimum};
  const std::vector<int64_t> highest = {maximum};
  REQUIRE(MatchStamps(lowest, highest, 0).empty());
  REQUIRE(MatchStamps(highest, lowest, 0).empty());
  REQUIRE(MatchStamps(lowest, highest, maximum).empty());
  REQUIRE(MatchStamps(highest, lowest, maximum).empty());
}

TEST_CASE("equal extreme stamps still pair", "[stamp_sync]") {
  const auto minimum = std::numeric_limits<int64_t>::min();
  const auto maximum = std::numeric_limits<int64_t>::max();
  REQUIRE((MatchStamps({minimum}, {minimum}, 0).size() == 1));
  REQUIRE((MatchStamps({maximum}, {maximum}, 0).size() == 1));
}

TEST_CASE("a distance next to an extreme still pairs", "[stamp_sync]") {
  const auto minimum = std::numeric_limits<int64_t>::min();
  const auto maximum = std::numeric_limits<int64_t>::max();
  REQUIRE((MatchStamps({minimum}, {minimum + 1000000}, 1000000).size() == 1));
  REQUIRE((MatchStamps({maximum - 1}, {maximum}, 1).size() == 1));
  REQUIRE(MatchStamps({maximum}, {maximum - 1}, 0).empty());
}

TEST_CASE("the scalar writes every pair of every row through the list vector", "[stamp_sync]") {
  EngineFixture fixture;
  const auto rows = ::hyleon::testing::QueryRowsAsText(
      fixture.Session(),
      "SELECT stamp_sync(l, r, 0)::VARCHAR FROM ("
      "SELECT CAST([]::BIGINT[] AS BIGINT[]) AS l, CAST([]::BIGINT[] AS BIGINT[]) AS r "
      "UNION ALL SELECT [7]::BIGINT[], [7]::BIGINT[] "
      "UNION ALL SELECT [1, 2, 3]::BIGINT[], [1, 3, 4]::BIGINT[] "
      "UNION ALL SELECT NULL::BIGINT[], [1]::BIGINT[] "
      "UNION ALL SELECT [1, 2]::BIGINT[], [5, 6]::BIGINT[]) q");
  REQUIRE((rows.size() == 5));
  REQUIRE((rows[0] == "[]"));
  REQUIRE((rows[1] == "[{'l_idx': 0, 'r_idx': 0}]"));
  REQUIRE((rows[2] == "[{'l_idx': 0, 'r_idx': 0}, {'l_idx': 2, 'r_idx': 1}]"));
  REQUIRE((rows[3] == "NULL"));
  REQUIRE((rows[4] == "[]"));
}

TEST_CASE("the scalar keeps a row's pairs in its own row", "[stamp_sync]") {
  EngineFixture fixture;
  const auto rows = ::hyleon::testing::QueryRowsAsText(
      fixture.Session(),
      "SELECT stamp_sync(l, r, 1000::BIGINT)::VARCHAR FROM ("
      "(SELECT [1, 2]::BIGINT[] AS l, [1, 2]::BIGINT[] AS r) UNION ALL "
      "(SELECT [1]::BIGINT[], [1]::BIGINT[]) UNION ALL "
      "(SELECT [5, 6]::BIGINT[], [6, 7]::BIGINT[]) UNION ALL "
      "(SELECT []::BIGINT[], []::BIGINT[])) q");
  REQUIRE((rows.size() == 4));
  REQUIRE((rows[0] == "[{'l_idx': 0, 'r_idx': 0}, {'l_idx': 1, 'r_idx': 1}]"));
  REQUIRE((rows[1] == "[{'l_idx': 0, 'r_idx': 0}]"));
  REQUIRE((rows[2] == "[{'l_idx': 0, 'r_idx': 0}, {'l_idx': 1, 'r_idx': 1}]"));
  REQUIRE((rows[3] == "[]"));
}

TEST_CASE("the scalar keeps every row's pairs when one chunk carries several rows",
          "[stamp_sync]") {
  EngineFixture fixture;
  const auto rows = ::hyleon::testing::QueryRowsAsText(
      fixture.Session(),
      "SELECT i::VARCHAR || '=' || stamp_sync(l, r, 0)::VARCHAR FROM ("
      "SELECT i, "
      "CASE i WHEN 0 THEN [1, 2]::BIGINT[] WHEN 1 THEN [10]::BIGINT[] "
      "WHEN 2 THEN [5, 6]::BIGINT[] ELSE []::BIGINT[] END AS l, "
      "CASE i WHEN 0 THEN [1, 2]::BIGINT[] WHEN 1 THEN [10]::BIGINT[] "
      "WHEN 2 THEN [6, 7]::BIGINT[] ELSE []::BIGINT[] END AS r "
      "FROM range(4) t(i)) q ORDER BY i");
  REQUIRE((rows.size() == 4));
  REQUIRE((rows[0] == "0=[{'l_idx': 0, 'r_idx': 0}, {'l_idx': 1, 'r_idx': 1}]"));
  REQUIRE((rows[1] == "1=[{'l_idx': 0, 'r_idx': 0}]"));
  REQUIRE((rows[2] == "2=[{'l_idx': 1, 'r_idx': 0}]"));
  REQUIRE((rows[3] == "3=[]"));
}

}
