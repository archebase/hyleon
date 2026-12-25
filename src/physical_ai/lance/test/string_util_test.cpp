#include "catch.hpp"

#include <string>
#include "storage_path.hpp"
#include "string_util.hpp"

namespace {

using duckdb::physical_ai::JoinStoragePath;
using duckdb::physical_ai::JoinUrlPath;
using duckdb::physical_ai::LanceSnapshotId;
using duckdb::physical_ai::PathBasename;
using duckdb::physical_ai::TrimTrailingSlashes;
using duckdb::physical_ai::TruncateWithEllipsis;

}

TEST_CASE("JoinUrlPath owns the one separator between root and child", "[string_util]") {
  REQUIRE((JoinUrlPath("http://host:8090", "table") == "http://host:8090/table"));
  REQUIRE((JoinUrlPath("http://host:8090/", "table") == "http://host:8090/table"));
  REQUIRE((JoinUrlPath("http://host:8090///", "table") == "http://host:8090/table"));
}

TEST_CASE("JoinUrlPath keeps the scheme and path of a root", "[string_util]") {
  REQUIRE((JoinUrlPath("s3://bucket", "table") == "s3://bucket/table"));
  REQUIRE((JoinUrlPath("s3://bucket/", "table") == "s3://bucket/table"));
  REQUIRE((JoinUrlPath("http://host:8090/api/v1/", "table") == "http://host:8090/api/v1/table"));
  REQUIRE((JoinUrlPath("http://host:8090/api/v1", "table") == "http://host:8090/api/v1/table"));
}

TEST_CASE("JoinUrlPath returns the non-empty side when one side is empty", "[string_util]") {
  REQUIRE((JoinUrlPath("", "table") == "table"));
  REQUIRE((JoinUrlPath("http://host:8090", "") == "http://host:8090"));
  REQUIRE((JoinUrlPath("http://host:8090/", "") == "http://host:8090/"));
  REQUIRE(JoinUrlPath("", "").empty());

  REQUIRE((JoinStoragePath("", "child") == "child"));
  REQUIRE((JoinStoragePath("root", "") == "root"));
  REQUIRE(JoinStoragePath("", "").empty());
}

TEST_CASE("JoinUrlPath keeps the subdirectories and slashes a child carries", "[string_util]") {
  REQUIRE((JoinUrlPath("s3://bucket/prefix/", "a/b/c") == "s3://bucket/prefix/a/b/c"));
  REQUIRE((JoinUrlPath("http://host:8090/", "ns/table") == "http://host:8090/ns/table"));
  REQUIRE((JoinUrlPath("/", "table") == "/table"));
  REQUIRE((JoinUrlPath("///", "table") == "/table"));
}

TEST_CASE("TrimTrailingSlashes strips both separators and keeps a root", "[string_util]") {
  REQUIRE((TrimTrailingSlashes("/data/lake/") == "/data/lake"));
  REQUIRE((TrimTrailingSlashes("/data/lake///") == "/data/lake"));
  REQUIRE((TrimTrailingSlashes("s3://bucket/prefix/") == "s3://bucket/prefix"));
  REQUIRE((TrimTrailingSlashes("C:\\lake\\") == "C:\\lake"));
  REQUIRE((TrimTrailingSlashes("/data/lake") == "/data/lake"));
  REQUIRE((TrimTrailingSlashes("/") == "/"));
  REQUIRE((TrimTrailingSlashes("///") == "/"));
  REQUIRE(TrimTrailingSlashes("").empty());
}

TEST_CASE("PathBasename returns the last segment behind either separator", "[string_util]") {
  REQUIRE((PathBasename("/data/lake/table.lance") == "table.lance"));
  REQUIRE((PathBasename("s3://bucket/prefix/table.lance") == "table.lance"));
  REQUIRE((PathBasename("C:\\lake\\table.lance") == "table.lance"));
  REQUIRE((PathBasename("table.lance") == "table.lance"));
  REQUIRE(PathBasename("").empty());
  REQUIRE(PathBasename("/").empty());
  REQUIRE(PathBasename("s3://bucket/").empty());
}

TEST_CASE("LanceSnapshotId pads the version to twelve digits behind one prefix", "[string_util]") {
  REQUIRE((LanceSnapshotId(0) == "lance-version:000000000000"));
  REQUIRE((LanceSnapshotId(1) == "lance-version:000000000001"));
  REQUIRE((LanceSnapshotId(12345678901LL) == "lance-version:012345678901"));
  REQUIRE((LanceSnapshotId(123456789012LL) == "lance-version:123456789012"));
  REQUIRE((LanceSnapshotId(1234567890123LL) == "lance-version:1234567890123"));
}

TEST_CASE("BoundedTextPreview trims and truncates at the shared 240-byte limit", "[string_util]") {
  REQUIRE((duckdb::physical_ai::BoundedTextPreview("  abc  ") == "abc"));
  const std::string exactly(240, 'x');
  REQUIRE((duckdb::physical_ai::BoundedTextPreview(exactly) == exactly));
  const std::string over(241, 'x');
  REQUIRE((duckdb::physical_ai::BoundedTextPreview(over) == std::string(240, 'x') + "..."));
  REQUIRE((duckdb::physical_ai::BoundedTextPreview("  " + std::string(300, 'y') + "  ") ==
           std::string(240, 'y') + "..."));
}

TEST_CASE("TruncateWithEllipsis keeps a value within its byte budget", "[string_util]") {
  REQUIRE((TruncateWithEllipsis("abc", 0) == "abc"));
  REQUIRE((TruncateWithEllipsis("abc", 3) == "abc"));
  REQUIRE((TruncateWithEllipsis("abcd", 3) == "abc..."));
  REQUIRE((TruncateWithEllipsis("", 5).empty()));
  REQUIRE((TruncateWithEllipsis("abcdef", 1) == "a..."));
}
