#include "catch.hpp"

#include <string>

#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "hyleon/testing/plan_fixture.hpp"
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;

}

TEST_CASE("taking an FFI string tolerates a null pointer", "[lance_ffi_string]") {
  REQUIRE(LanceTakeFfiString(nullptr).empty());
  REQUIRE_NOTHROW(LanceFreeFfiString(nullptr));
}

TEST_CASE("taking an FFI string copies the text the FFI owns", "[lance_ffi_string]") {
  PlanFixture fixture("lance_ffi_string");
  fixture.CreateCatalog("ffi_string_db",
                        "CREATE TABLE ffi_string_db.public.t (a BIGINT, PRIMARY KEY (a))");
  auto* dataset = lance_open_dataset(fixture.Path("lake/t.lance").c_str());
  REQUIRE((dataset != nullptr));
  const std::string metadata = LanceTakeFfiString(lance_dataset_list_field_metadata(dataset, "a"));
  REQUIRE((metadata.find(kLanceFieldPrimaryKeyPositionMetadataKey) != std::string::npos));
  lance_close_dataset(dataset);
}
