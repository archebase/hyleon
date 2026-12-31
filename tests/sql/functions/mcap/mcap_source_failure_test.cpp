#include <string>

#include "hyleon/sql/functions/mcap_chunk_cache.hpp"
#include "hyleon/sql/functions/mcap_source.hpp"
#include "hyleon/storage/lance_common.hpp"

#include "duckdb/common/exception.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::storage {}
using namespace hyleon::storage;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::ScratchPath;

hyleon::storage::LanceObjectLocation MissingLocation() {
  hyleon::storage::LanceObjectLocation location;
  location.uri = "/nonexistent/hyleon_mcap_source_failure.mcap";
  return location;
}

}

TEST_CASE("an object the store cannot read reports the error it raised", "[mcap_source_failure]") {
  const auto location = MissingLocation();
  REQUIRE_THROWS_AS(hyleon::sql::ReadMcapObject(location),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(hyleon::sql::ReadMcapObjectRange(location, 0, 8),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(hyleon::sql::McapObjectSize(location),
                    duckdb::InvalidInputException);
}

TEST_CASE("the whole object is cached beside the ranged reads", "[mcap_source_failure]") {
  const ScratchPath path("/tmp/hyleon_mcap_source_whole_cache.mcap");
  const std::string bytes = "hyleon-mcap-object-bytes";
  WriteBytes(path, bytes);

  auto& cache = hyleon::sql::ChunkCache::Get();
  hyleon::storage::LanceObjectLocation location;
  location.uri = path;

  const auto whole = cache.ReadWhole(location);
  REQUIRE((whole != nullptr));
  REQUIRE((*whole == bytes));
  REQUIRE((cache.ReadWhole(location) == whole));

  const auto ranged = cache.Read(location, 2, 5);
  REQUIRE((ranged != nullptr));
  REQUIRE((*ranged == bytes.substr(2, 5)));
}
