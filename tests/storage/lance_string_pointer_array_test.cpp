#include "catch.hpp"

#include <cstddef>
#include <string>

#include "hyleon/storage/lance_common.hpp"
namespace hyleon::storage {}
using namespace hyleon::storage;

namespace {

using duckdb::string;
using duckdb::vector;

}

TEST_CASE("a string pointer array keeps every value and its address", "[lance_ffi_string]") {
  const vector<string> values = {"alpha", "beta", "gamma"};
  const auto pointers = LanceStringPointerArray(values);
  REQUIRE((pointers.size() == values.size()));
  for (size_t index = 0; index < values.size(); index++) {
    REQUIRE((pointers[index] == values[index].c_str()));
  }
}

TEST_CASE("an empty string list makes an empty pointer array", "[lance_ffi_string]") {
  const vector<string> values;
  REQUIRE(LanceStringPointerArray(values).empty());
}
