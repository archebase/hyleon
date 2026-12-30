#include <string>
#include <vector>

#include "catch.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/null_guard.hpp"
namespace duckdb::hyleon::functions::perception {}
using namespace duckdb::hyleon::functions::perception;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::NullGuardCase;

std::string Camera() {
  return "CAST({'width': 1::INTEGER, 'height': 1::INTEGER, 'distortion_model': 'pinhole', "
         "'k': [1.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 1.0::DOUBLE, 0.0::DOUBLE, "
         "0.0::DOUBLE, 0.0::DOUBLE, 1.0::DOUBLE], "
         "'r': [1.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 1.0::DOUBLE, 0.0::DOUBLE, "
         "0.0::DOUBLE, 0.0::DOUBLE, 1.0::DOUBLE], "
         "'p': [1.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 1.0::DOUBLE, "
         "0.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 1.0::DOUBLE, 0.0::DOUBLE], "
         "'d': [0.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE, 0.0::DOUBLE]} AS "
         "STRUCT(\"width\" INTEGER, \"height\" INTEGER, \"distortion_model\" VARCHAR, "
         "\"k\" DOUBLE[], \"r\" DOUBLE[], \"p\" DOUBLE[], \"d\" DOUBLE[]))";
}

}

TEST_CASE("perception scalar functions return a NULL row when a required argument is NULL",
          "[perception_null_guard]") {
  const std::vector<NullGuardCase> cases = {
      {"depth_from_disparity(NULL, 1.0::DOUBLE, 1.0::DOUBLE)"},
      {"depth_valid_stats(NULL, 1::BIGINT, 1::BIGINT)"},
      {"camera_reproject_error(NULL::DOUBLE[], [1.0, 2.0, 1.0]::DOUBLE[], " + Camera() + ")"},
      {"camera_reproject_error([0.0, 0.0, 1.0]::DOUBLE[], [0.0, 0.0, 1.0]::DOUBLE[], NULL)"},
      {"stamp_sync(NULL::BIGINT[], [1, 2]::BIGINT[])"},
      {"stamp_sync([1, 2]::BIGINT[], NULL::BIGINT[])"},
      {"zstd_compress(NULL::BLOB, 3::INTEGER)"},
      {"zstd_decompress(NULL::BLOB)"}};
  EngineFixture fixture;
  RequireNullRows(fixture.Session(), cases);
}
