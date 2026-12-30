#include "catch.hpp"

#include <string>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::blob {}
using namespace duckdb::hyleon::functions::blob;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;

}

TEST_CASE("a BLOB length is the same on a column, at the start and at the end",
          "[blob_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto rows = QueryRowsAsText(session,
                                    "SELECT count(*) FILTER (WHERE length(b) = 1), "
                                    "count(*) FILTER (WHERE length(b) IS NULL), "
                                    "count(*) FILTER (WHERE size(b) = octet_length(b)), count(*) "
                                    "FROM (VALUES ('a'::BLOB), ('ab'::BLOB), (NULL::BLOB)) t(b)");
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0] == "1|1|2|3"));
}

TEST_CASE("an empty BLOB has a zero length", "[blob_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto rows = QueryRowsAsText(session, "SELECT length(''::BLOB), size(''::BLOB)");
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0] == "0|0"));
}

TEST_CASE("a value that is not a BLOB does not get a length", "[blob_functions]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  REQUIRE((session.Query("SELECT size(1)")->HasError()));
  REQUIRE((session.Query("SELECT length(1)")->HasError()));
}
