#include "catch.hpp"

#include "duckdb/hyleon/storage/lance/sql/location_relative.hpp"

#include <string>
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;

namespace {

using duckdb::string;

}

TEST_CASE("a location below a root keeps only the part below it", "[lance_location]") {
  string relative;
  REQUIRE(LanceLocationStripsRoot("/data/lake", "/data/lake/users.lance", relative));
  REQUIRE((relative == "users.lance"));
  REQUIRE(LanceLocationStripsRoot("s3://bucket/prefix", "s3://bucket/prefix/a/b.lance", relative));
  REQUIRE((relative == "a/b.lance"));
}

TEST_CASE("the root and its trailing slashes are trimmed before the strip", "[lance_location]") {
  string relative;
  REQUIRE(LanceLocationStripsRoot("/data/lake/", "/data/lake/users.lance", relative));
  REQUIRE((relative == "users.lance"));
  REQUIRE(LanceLocationStripsRoot("/data/lake", "/data/lake/users.lance/", relative));
  REQUIRE((relative == "users.lance"));
  REQUIRE(LanceLocationStripsRoot("/data/lake", "/data/lake///users.lance", relative));
  REQUIRE((relative == "users.lance"));
}

TEST_CASE("a location that is not below the root is refused", "[lance_location]") {
  string relative;
  REQUIRE_FALSE(LanceLocationStripsRoot("/data/lake", "/data/other/users.lance", relative));
  REQUIRE(relative.empty());
  REQUIRE_FALSE(
      LanceLocationStripsRoot("s3://bucket/prefix", "s3://other/prefix/a.lance", relative));
  REQUIRE(relative.empty());
  REQUIRE_FALSE(LanceLocationStripsRoot("/data/lake", "", relative));
  REQUIRE_FALSE(LanceLocationStripsRoot("", "/data/lake/users.lance", relative));
}

TEST_CASE("a location must sit below a separator of the root, not below a shared name prefix",
          "[lance_location]") {
  string relative;
  REQUIRE_FALSE(LanceLocationStripsRoot("/data/lake", "/data/lake2/users.lance", relative));
  REQUIRE(relative.empty());
  REQUIRE_FALSE(
      LanceLocationStripsRoot("s3://bucket/prefix", "s3://bucket/prefix2/a/users.lance", relative));
  REQUIRE(relative.empty());
  REQUIRE_FALSE(LanceLocationStripsRoot("s3://bucket", "s3://bucket2/a/users.lance", relative));
  REQUIRE(relative.empty());
  REQUIRE(LanceLocationStripsRoot("/", "/data/users.lance", relative));
  REQUIRE((relative == "data/users.lance"));
  REQUIRE(LanceLocationStripsRoot("/data/lake", "/data/lake/users.lance", relative));
  REQUIRE((relative == "users.lance"));
}

TEST_CASE("a location equal to the root has nothing below it", "[lance_location]") {
  string relative;
  REQUIRE_FALSE(LanceLocationStripsRoot("/data/lake", "/data/lake", relative));
  REQUIRE(relative.empty());
  REQUIRE_FALSE(LanceLocationStripsRoot("/data/lake/", "/data/lake", relative));
  REQUIRE(relative.empty());
}

TEST_CASE("a relative location is a dataset directory no deeper than the limit",
          "[lance_location]") {
  REQUIRE(LanceLocationIsDatasetAtDepth("users.lance", 2));
  REQUIRE(LanceLocationIsDatasetAtDepth("data/users.lance", 2));
  REQUIRE_FALSE(LanceLocationIsDatasetAtDepth("a/data/users.lance", 2));
  REQUIRE_FALSE(LanceLocationIsDatasetAtDepth("users", 2));
  REQUIRE_FALSE(LanceLocationIsDatasetAtDepth("", 2));
}
