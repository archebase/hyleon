#include <span>
#include "catch.hpp"

#include <cstddef>
#include <filesystem>
#include <string>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using duckdb::IOException;
using ::hyleon::testing::PlanFixture;

}

TEST_CASE("listing the named field stats of a missing dataset reports the failure",
          "[lance_stats_list]") {
  size_t count = 7;
  try {
    static_cast<void>(LanceListNamedFieldStats(nullptr, count));
    FAIL("a failed named field stats listing came back as an empty list");
  } catch (const IOException& error) {
    const std::string message(error.what());
    REQUIRE((message.find("named field stats") != std::string::npos));
    REQUIRE((message.find("dataset is null") != std::string::npos));
  }
  REQUIRE((count == 0));
}

TEST_CASE("listing the fragment stats of a missing dataset reports the failure",
          "[lance_stats_list]") {
  size_t count = 7;
  try {
    static_cast<void>(LanceListFragmentStats(nullptr, count));
    FAIL("a failed fragment stats listing came back as an empty list");
  } catch (const IOException& error) {
    const std::string message(error.what());
    REQUIRE((message.find("fragment stats") != std::string::npos));
    REQUIRE((message.find("dataset is null") != std::string::npos));
  }
  REQUIRE((count == 0));
}

TEST_CASE("the stats listings return what the dataset carries", "[lance_stats_list]") {
  PlanFixture fixture("lance_stats_list");
  fixture.CreateCatalog("stats_list_db",
                        "CREATE TABLE stats_list_db.public.t (a BIGINT, tag VARCHAR)");
  Execute(fixture.Db(), "INSERT INTO stats_list_db.public.t VALUES (1, 'x'), (2, 'y')");
  Execute(fixture.Db(), "OPTIMIZE TABLE stats_list_db.public.t");
  auto* dataset = lance_open_dataset(fixture.Path("lake/t.lance").c_str());
  REQUIRE((dataset != nullptr));

  size_t field_count = 0;
  LanceNamedFieldStats* const fields = LanceListNamedFieldStats(dataset, field_count);
  std::span<LanceNamedFieldStats> const field_stats(fields, field_count);
  REQUIRE((field_count == 2));
  REQUIRE((std::string(field_stats[0].name) == "a"));
  REQUIRE((std::string(field_stats[1].name) == "tag"));
  lance_free_named_field_stats_list(fields, field_count);

  size_t fragment_count = 0;
  LanceFragmentStats* const fragments = LanceListFragmentStats(dataset, fragment_count);
  std::span<LanceFragmentStats> const fragment_stats(fragments, fragment_count);
  REQUIRE((fragment_count == 1));
  REQUIRE((fragment_stats[0].num_rows == 2));
  lance_free_fragment_stats_list(fragments, fragment_count);
  lance_close_dataset(dataset);
}

TEST_CASE("a scan whose named field stats listing fails reports the failure",
          "[lance_stats_list]") {
  PlanFixture fixture("lance_stats_list_failure");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("stats_fail.lance");
  Execute(db,
          R"(COPY (
  SELECT 1::BIGINT AS id, 10::INTEGER AS category, repeat('x', 2000)::BLOB AS payload
  UNION ALL SELECT 2, 20, repeat('y', 2000)::BLOB
  UNION ALL SELECT 3, 10, repeat('z', 2000)::BLOB
  UNION ALL SELECT 4, 30, repeat('w', 2000)::BLOB
) TO )" + dataset +
              PlanFixture::LanceWriteOptions("overwrite"));
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(fixture.Path("stats_fail.lance"))) {
    if (entry.is_regular_file() && entry.path().extension() == ".lance") {
      std::filesystem::remove(entry.path());
    }
  }

  const auto error =
      ExecuteExpectError(db, "SELECT * FROM " + dataset + " WHERE id::VARCHAR LIKE '%3%'");
  INFO("scan error: " << error);
  REQUIRE((error.find("Failed to list the named field stats of the Lance dataset") !=
           std::string::npos));
}
