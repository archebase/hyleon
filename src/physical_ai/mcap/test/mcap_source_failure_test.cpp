#include <string>

#include "lance_common.hpp"
#include "mcap_chunk_cache.hpp"
#include "mcap_source.hpp"

#include "duckdb/common/exception.hpp"
#include "physical_ai/mcap/test/mcap_test_support.hpp"
#include "test_support/test_helpers.hpp"

namespace {

using hyleon::testing::ScratchPath;
using hyleon::testing::WriteBytes;

duckdb::LanceObjectLocation MissingLocation() {
  duckdb::LanceObjectLocation location;
  location.uri = "/nonexistent/hyleon_mcap_source_failure.mcap";
  return location;
}

}

TEST_CASE("an object the store cannot read reports the error it raised", "[mcap_source_failure]") {
  const auto location = MissingLocation();
  REQUIRE_THROWS_AS(duckdb::physical_ai::ReadMcapObject(location), duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(duckdb::physical_ai::ReadMcapObjectRange(location, 0, 8),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(duckdb::physical_ai::McapObjectSize(location), duckdb::InvalidInputException);
}

TEST_CASE("the whole object is cached beside the ranged reads", "[mcap_source_failure]") {
  const ScratchPath path("/tmp/hyleon_mcap_source_whole_cache.mcap");
  const std::string bytes = "hyleon-mcap-object-bytes";
  WriteBytes(path, bytes);

  auto& cache = duckdb::physical_ai::ChunkCache::Get();
  duckdb::LanceObjectLocation location;
  location.uri = path;

  const auto whole = cache.ReadWhole(location);
  REQUIRE((whole != nullptr));
  REQUIRE((*whole == bytes));
  REQUIRE((cache.ReadWhole(location) == whole));

  const auto ranged = cache.Read(location, 2, 5);
  REQUIRE((ranged != nullptr));
  REQUIRE((*ranged == bytes.substr(2, 5)));
}
