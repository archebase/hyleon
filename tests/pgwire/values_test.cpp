#include "hyleon/pgwire/values.hpp"

#include "duckdb.hpp"

#include <cstdint>

#include "catch.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::pgwire::FirstValue;

TEST_CASE("the first value of an empty result is null", "[pgwire_values]") {
  duckdb::DuckDB database(nullptr);
  duckdb::Connection connection(database);

  const auto empty = connection.Query("SELECT 1 WHERE FALSE");
  REQUIRE((empty != nullptr));
  REQUIRE((!empty->HasError()));
  REQUIRE((empty->RowCount() == 0));
  REQUIRE(FirstValue(*empty).IsNull());

  const auto single = connection.Query("SELECT 42");
  REQUIRE((single != nullptr));
  REQUIRE((!single->HasError()));
  REQUIRE((single->RowCount() == 1));
  REQUIRE((FirstValue(*single).GetValue<int32_t>() == 42));
}

}
