#include "duckdb.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "lance_test_support.hpp"

#include <string>
#include <string_view>
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;

}

TEST_CASE("a Lance COPY refuses an option value it cannot honour", "[lance_write]") {
  PlanFixture fixture("lance_write_refused_options");
  auto& db = fixture.Db();

  RequireRefused(db,
                 "COPY (SELECT 1::BIGINT AS id) TO " + fixture.Quoted("bad_mode.lance") +
                     " (FORMAT lance, mode 'bogus')",
                 "mode must be one of");

  RequireRefused(db,
                 "COPY (SELECT 1::BIGINT AS id) TO " + fixture.Quoted("bad_version.lance") +
                     " (FORMAT lance, data_storage_version '')",
                 "data_storage_version cannot be empty");

  REQUIRE((GlobCount(db, fixture.Path("bad_mode.lance") + "/*") == 0));
}

TEST_CASE("a Lance COPY writes the fragment sizes its options ask for", "[lance_write]") {
  PlanFixture fixture("lance_write_fragment_options");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("fragment_options.lance");

  Execute(db, "COPY (SELECT range AS id FROM range(10)) TO " + dataset +
                  " (FORMAT lance, max_rows_per_file 4, max_rows_per_group 2,"
                  " max_bytes_per_file 1048576)");

  RequireRows(db, "SELECT count(*), sum(id) FROM " + dataset, {"10|45"});
  REQUIRE((GlobCount(db, fixture.Path("fragment_options.lance") + "/data/*.lance") == 3));
}

TEST_CASE("the fragment size setting overrides the engine default", "[lance_write]") {
  PlanFixture fixture("lance_write_fragment_setting");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("fragment_setting.lance");

  Execute(db, "SET lance_max_rows_per_file = 2");
  Execute(db, "COPY (SELECT range AS id FROM range(5)) TO " + dataset + " (FORMAT lance)");

  RequireRows(db, "SELECT count(*), sum(id) FROM " + dataset, {"5|10"});
  REQUIRE((GlobCount(db, fixture.Path("fragment_setting.lance") + "/data/*.lance") == 3));
}

TEST_CASE("the fragment byte setting is accepted and readable", "[lance_write]") {
  PlanFixture fixture("lance_write_fragment_byte_setting");
  auto& db = fixture.Db();

  Execute(db, "SET lance_max_bytes_per_file = 1048576");
  REQUIRE(
      (ScalarCount(db, "SELECT current_setting('lance_max_bytes_per_file')::UBIGINT") == 1048576));
}

TEST_CASE("a Lance COPY without insertion order still writes one dataset", "[lance_write]") {
  PlanFixture fixture("lance_write_parallel_copy");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("parallel_copy.lance");

  Execute(db, "SET preserve_insertion_order = false");
  Execute(db, "COPY (SELECT range AS id FROM range(1000)) TO " + dataset + " (FORMAT lance)");

  RequireRows(db, "SELECT count(*), sum(id) FROM " + dataset, {"1000|499500"});
}
