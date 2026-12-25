#include <string>
#include <vector>

#include "catch.hpp"
#include "physical_ai/test_support/engine_fixture.hpp"
#include "physical_ai/test_support/null_guard.hpp"

namespace {

constexpr const char* kImage =
    "{'width': 2, 'height': 1, 'step': 6, 'encoding': 'rgb8', 'is_bigendian': false, "
    "'data': repeat('\\x10', 6)::BLOB}";

using hyleon::testing::EngineFixture;
using hyleon::testing::NullGuardCase;
using hyleon::testing::RequireNullRows;

}

TEST_CASE("image scalar functions return a NULL row when a required argument is NULL",
          "[image_null_guard]") {
  const std::vector<NullGuardCase> cases = {{"image_pixels(NULL, 'y'::VARCHAR)"},
                                            {"image_pixels(" + std::string(kImage) + ", NULL)"},
                                            {"image_resize(NULL::BLOB, 32::INTEGER)"},
                                            {"image_resize('d'::BLOB, NULL::INTEGER)"}};
  EngineFixture fixture;
  RequireNullRows(fixture.Session(), cases);
}
