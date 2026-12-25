#include "lance_common.hpp"

#include <string>
#include "catch.hpp"

namespace {

using duckdb::FormatLanceFieldPath;
using duckdb::InternalException;
using duckdb::LanceEndpointWithBucket;
using duckdb::LanceEndpointWithoutBucket;
using duckdb::LanceFieldPathSegmentNeedsQuoting;
using duckdb::LanceS3Bucket;

}

TEST_CASE("a bucket is read from an S3 location and only from one", "[object_store_endpoint]") {
  REQUIRE((LanceS3Bucket("s3://lake-bucket/a/b/lake") == "lake-bucket"));
  REQUIRE((LanceS3Bucket("s3://lake-bucket") == "lake-bucket"));
  REQUIRE((LanceS3Bucket("s3://lake-bucket/") == "lake-bucket"));
  REQUIRE(LanceS3Bucket("/tmp/lake").empty());
  REQUIRE(LanceS3Bucket("https://service.example.com/ns").empty());
  REQUIRE(LanceS3Bucket("").empty());
}

TEST_CASE("the dataset reader gets the endpoint with the bucket in it", "[object_store_endpoint]") {
  REQUIRE((LanceEndpointWithBucket("https://s3.example.com", "lake-bucket") ==
           "https://lake-bucket.s3.example.com"));
  REQUIRE((LanceEndpointWithBucket("http://s3.example.com:9000/api", "lake-bucket") ==
           "http://lake-bucket.s3.example.com:9000/api"));
  REQUIRE((LanceEndpointWithBucket("s3.example.com", "lake-bucket") ==
           "https://lake-bucket.s3.example.com"));
  REQUIRE(
      (LanceEndpointWithBucket("https://lake-bucket.s3.example.com", "lake-bucket") ==
       "https://lake-bucket.s3.example.com"));
  REQUIRE((LanceEndpointWithBucket("https://lake-bucket-2.example.com", "lake-bucket") ==
           "https://lake-bucket.lake-bucket-2.example.com"));
  REQUIRE((LanceEndpointWithBucket("https://example.com", "") == "https://example.com"));
  REQUIRE(LanceEndpointWithBucket("", "lake-bucket").empty());
}

TEST_CASE("the file system gets the endpoint with the bucket out of it",
          "[object_store_endpoint]") {
  REQUIRE((LanceEndpointWithoutBucket("https://lake-bucket.s3.example.com",
                                      "lake-bucket") == "https://s3.example.com"));
  REQUIRE((LanceEndpointWithoutBucket("https://lake-bucket.s3.example.com:8443/api",
                                      "lake-bucket") ==
           "https://s3.example.com:8443/api"));
  REQUIRE((LanceEndpointWithoutBucket("https://s3.example.com", "lake-bucket") ==
           "https://s3.example.com"));
  REQUIRE((LanceEndpointWithoutBucket("lake-bucket.s3.example.com", "lake-bucket") ==
           "s3.example.com"));
  REQUIRE((LanceEndpointWithoutBucket("https://lake-bucket-2.example.com", "lake-bucket") ==
           "https://lake-bucket-2.example.com"));
}

TEST_CASE("a field path segment is quoted only when it is not a bare identifier",
          "[object_store_endpoint]") {
  REQUIRE_FALSE(LanceFieldPathSegmentNeedsQuoting("id"));
  REQUIRE_FALSE(LanceFieldPathSegmentNeedsQuoting("user_name"));
  REQUIRE_FALSE(LanceFieldPathSegmentNeedsQuoting("a1"));
  REQUIRE(LanceFieldPathSegmentNeedsQuoting(""));
  REQUIRE(LanceFieldPathSegmentNeedsQuoting("a.b"));
  REQUIRE(LanceFieldPathSegmentNeedsQuoting("a b"));
  REQUIRE(LanceFieldPathSegmentNeedsQuoting("a-b"));
  REQUIRE(LanceFieldPathSegmentNeedsQuoting("`"));
}

TEST_CASE("a field path joins segments and escapes backticks", "[object_store_endpoint]") {
  REQUIRE((FormatLanceFieldPath({"s"}) == "s"));
  REQUIRE((FormatLanceFieldPath({"s", "id"}) == "s.id"));
  REQUIRE((FormatLanceFieldPath({"s", "a.b"}) == "s.`a.b`"));
  REQUIRE((FormatLanceFieldPath({"s", "a`b"}) == "s.`a``b`"));
  REQUIRE((FormatLanceFieldPath({"s", ""}) == "s.``"));
}

TEST_CASE("a field path without segments is an internal error", "[object_store_endpoint]") {
  const duckdb::vector<std::string> segments;
  REQUIRE_THROWS_AS(FormatLanceFieldPath(segments), InternalException);
}
