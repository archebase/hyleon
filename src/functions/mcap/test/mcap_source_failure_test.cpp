#include <string>

#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_source.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"

#include "duckdb/common/exception.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::ScratchPath;

duckdb::hyleon::storage::lance::LanceObjectLocation MissingLocation() {
  duckdb::hyleon::storage::lance::LanceObjectLocation location;
  location.uri = "/nonexistent/hyleon_mcap_source_failure.mcap";
  return location;
}

}

TEST_CASE("an object the store cannot read reports the error it raised", "[mcap_source_failure]") {
  const auto location = MissingLocation();
  REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapObject(location),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::ReadMcapObjectRange(location, 0, 8),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(duckdb::hyleon::functions::mcap::McapObjectSize(location),
                    duckdb::InvalidInputException);
}

TEST_CASE("the whole object is cached beside the ranged reads", "[mcap_source_failure]") {
  const ScratchPath path("/tmp/hyleon_mcap_source_whole_cache.mcap");
  const std::string bytes = "hyleon-mcap-object-bytes";
  WriteBytes(path, bytes);

  auto& cache = duckdb::hyleon::functions::mcap::ChunkCache::Get();
  duckdb::hyleon::storage::lance::LanceObjectLocation location;
  location.uri = path;

  const auto whole = cache.ReadWhole(location);
  REQUIRE((whole != nullptr));
  REQUIRE((*whole == bytes));
  REQUIRE((cache.ReadWhole(location) == whole));

  const auto ranged = cache.Read(location, 2, 5);
  REQUIRE((ranged != nullptr));
  REQUIRE((*ranged == bytes.substr(2, 5)));
}
