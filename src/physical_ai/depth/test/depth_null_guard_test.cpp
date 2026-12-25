#include <vector>

#include "catch.hpp"
#include "physical_ai/test_support/engine_fixture.hpp"
#include "physical_ai/test_support/null_guard.hpp"

namespace {

using hyleon::testing::EngineFixture;
using hyleon::testing::NullGuardCase;
using hyleon::testing::RequireNullRows;

}

TEST_CASE("depth scalar functions return a NULL row when a required argument is NULL",
          "[depth_null_guard]") {
  const std::vector<NullGuardCase> cases = {{"depth_compress_png(NULL)"},
                                            {"depth_decompress_png(NULL::BLOB)"}};
  EngineFixture fixture;
  RequireNullRows(fixture.Session(), cases);
}
