#include "catch.hpp"

#include <string>

#include "lance_common.hpp"
#include "lance_ffi.hpp"
#include "physical_ai/test_support/plan_fixture.hpp"

namespace {

using duckdb::LANCE_FIELD_PRIMARY_KEY_POSITION_METADATA_KEY;
using duckdb::LanceFreeFfiString;
using duckdb::LanceTakeFfiString;
using hyleon::testing::PlanFixture;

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
  REQUIRE((metadata.find(LANCE_FIELD_PRIMARY_KEY_POSITION_METADATA_KEY) != std::string::npos));
  lance_close_dataset(dataset);
}
