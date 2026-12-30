#include <vector>

#include "catch.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/null_guard.hpp"
namespace duckdb::hyleon::functions::depth {}
using namespace duckdb::hyleon::functions::depth;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::NullGuardCase;

}

TEST_CASE("depth scalar functions return a NULL row when a required argument is NULL",
          "[depth_null_guard]") {
  const std::vector<NullGuardCase> cases = {{"depth_compress_png(NULL)"},
                                            {"depth_decompress_png(NULL::BLOB)"}};
  EngineFixture fixture;
  RequireNullRows(fixture.Session(), cases);
}
