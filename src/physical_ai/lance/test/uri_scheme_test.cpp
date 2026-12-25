#include "catch.hpp"

#include <string>

#include "lance_common.hpp"
#include "lance_uri_scheme.hpp"
#include "pgwire/uri.hpp"

namespace {

using duckdb::IsLanceNamespaceServiceLocation;
using duckdb::LanceNormalizeObjectOpenScheme;
using duckdb::LanceNormalizeS3Scheme;
using duckdb::LanceS3Bucket;
using duckdb::LanceUriHasHttpScheme;
using duckdb::LanceUriHasS3Scheme;
using duckdb::NormalizeLanceStorageLocation;
using duckdb::string;
using hyleon::pgwire::HttpEndpointRefusalMessage;
using hyleon::pgwire::UriHasScheme;
using hyleon::pgwire::UriHttpEndpoint;
using hyleon::pgwire::UriIsHttpScheme;
using hyleon::pgwire::UriIsRemoteLocation;
using hyleon::pgwire::UriOrigin;
using hyleon::pgwire::UriParts;
using hyleon::pgwire::UriSchemeOf;
using hyleon::pgwire::UriSplit;

string SchemeOf(const string& uri) {
  return string(UriSchemeOf(uri));
}

void RequireSplit(const string& uri, const string& scheme, const string& authority,
                  const string& remainder, const string& origin) {
  UriParts parts;
  INFO(uri);
  REQUIRE(UriSplit(uri, parts));
  REQUIRE((parts.scheme == scheme));
  REQUIRE((parts.authority == authority));
  REQUIRE((parts.remainder == remainder));
  REQUIRE((UriOrigin(parts) == origin));
}

}

TEST_CASE("a scheme is the prefix before the first inverted colon slash slash", "[uri]") {
  REQUIRE_FALSE(UriHasScheme(""));
  REQUIRE_FALSE(UriHasScheme("/tmp/x"));
  REQUIRE_FALSE(UriHasScheme("./x"));
  REQUIRE_FALSE(UriHasScheme("lake"));
  REQUIRE(UriHasScheme("s3://b/k"));
  REQUIRE(UriHasScheme("S3://b/k"));
  REQUIRE(UriHasScheme("file:///x"));
  REQUIRE(UriHasScheme("http://h"));
  REQUIRE(UriHasScheme("HTTPS://h"));
  REQUIRE(UriHasScheme("h://"));
  REQUIRE(UriHasScheme("http://"));
  REQUIRE_FALSE(UriHasScheme("http:/h"));
  REQUIRE_FALSE(UriHasScheme("://h"));
  REQUIRE_FALSE(UriHasScheme("a:b"));
}

TEST_CASE("the scheme keeps the case it was written with", "[uri]") {
  REQUIRE(SchemeOf("").empty());
  REQUIRE(SchemeOf("/tmp/x").empty());
  REQUIRE(SchemeOf("./x").empty());
  REQUIRE((SchemeOf("s3://b/k") == "s3"));
  REQUIRE((SchemeOf("S3://b/k") == "S3"));
  REQUIRE((SchemeOf("file:///x") == "file"));
  REQUIRE((SchemeOf("http://h") == "http"));
  REQUIRE((SchemeOf("HTTPS://h") == "HTTPS"));
  REQUIRE((SchemeOf("h://") == "h"));
  REQUIRE(SchemeOf("://h").empty());
  REQUIRE(SchemeOf("a:b").empty());
}

TEST_CASE("http and https are told apart without regard to case", "[uri]") {
  REQUIRE(UriIsHttpScheme("http://h"));
  REQUIRE(UriIsHttpScheme("https://h"));
  REQUIRE(UriIsHttpScheme("HTTPS://h"));
  REQUIRE(UriIsHttpScheme("Http://h/ns"));
  REQUIRE_FALSE(UriIsHttpScheme("s3://b/k"));
  REQUIRE_FALSE(UriIsHttpScheme("/tmp/x"));
  REQUIRE_FALSE(UriIsHttpScheme(""));
  REQUIRE_FALSE(UriIsHttpScheme("ftp://h"));
}

TEST_CASE("a remote location is one written with a scheme", "[uri]") {
  REQUIRE(UriIsRemoteLocation("s3://b/k"));
  REQUIRE(UriIsRemoteLocation("S3://b/k"));
  REQUIRE(UriIsRemoteLocation("http://h"));
  REQUIRE(UriIsRemoteLocation("HTTPS://h"));
  REQUIRE(UriIsRemoteLocation("gs://b/k"));
  REQUIRE_FALSE(UriIsRemoteLocation("file:///data/lake"));
  REQUIRE_FALSE(UriIsRemoteLocation("FILE:///data/lake"));
  REQUIRE_FALSE(UriIsRemoteLocation("/data/lake"));
  REQUIRE_FALSE(UriIsRemoteLocation("./lake"));
  REQUIRE_FALSE(UriIsRemoteLocation(""));
}

TEST_CASE("a file url is local wherever it is written", "[uri]") {
  REQUIRE_FALSE(UriIsRemoteLocation("file:///data/lake"));
  REQUIRE_FALSE(UriIsRemoteLocation("file://"));
  REQUIRE((NormalizeLanceStorageLocation("file:///data/lake") == "/data/lake"));
  REQUIRE(SchemeOf(NormalizeLanceStorageLocation("file:///data/lake")).empty());
}

TEST_CASE("a location is split into its scheme, authority and the rest", "[uri]") {
  RequireSplit("http://h:9000/api/v1", "http", "h:9000", "/api/v1", "http://h:9000");
  RequireSplit("HTTPS://gw.example.com/v1", "HTTPS", "gw.example.com", "/v1",
               "HTTPS://gw.example.com");
  RequireSplit("s3://lake-bucket/a/b", "s3", "lake-bucket", "/a/b", "s3://lake-bucket");
  RequireSplit("https://h", "https", "h", "", "https://h");
  RequireSplit("h://", "h", "", "", "h://");
  RequireSplit("host", "", "host", "", "");
  RequireSplit("/tmp/x", "", "/tmp/x", "", "");
  RequireSplit("./x", "", "./x", "", "");
  RequireSplit("", "", "", "", "");
}

TEST_CASE("a local file url splits into its scheme and the path behind it", "[uri]") {
  UriParts parts;
  INFO("file:///x");
  REQUIRE(UriSplit("file:///x", parts));
  REQUIRE((parts.scheme == "file"));
  REQUIRE(parts.authority.empty());
  REQUIRE((parts.remainder == "/x"));
  REQUIRE((UriOrigin(parts) == "file://"));
}

TEST_CASE("a namespace service is reached over http, whatever case it is written in", "[uri]") {
  REQUIRE(IsLanceNamespaceServiceLocation("http://service.example.com/ns"));
  REQUIRE(IsLanceNamespaceServiceLocation("https://service.example.com/ns"));
  REQUIRE(IsLanceNamespaceServiceLocation("HTTPS://service.example.com/ns"));
  REQUIRE(IsLanceNamespaceServiceLocation("Http://service.example.com/ns"));
  REQUIRE_FALSE(IsLanceNamespaceServiceLocation("s3://lake-bucket/a"));
  REQUIRE_FALSE(IsLanceNamespaceServiceLocation("/data/lake"));
  REQUIRE_FALSE(IsLanceNamespaceServiceLocation("service.example.com/ns"));
  REQUIRE_FALSE(IsLanceNamespaceServiceLocation(""));
}

TEST_CASE("an http endpoint splits only when it starts with http or https", "[uri]") {
  const auto parts = UriHttpEndpoint("ai_provider base_url", "https://h:8443/api/v1");
  REQUIRE((parts.scheme == "https"));
  REQUIRE((parts.authority == "h:8443"));
  REQUIRE((parts.remainder == "/api/v1"));
  REQUIRE((UriOrigin(parts) == "https://h:8443"));
  REQUIRE((UriHttpEndpoint("ai_provider base_url", "HTTP://h").authority == "h"));
  REQUIRE((UriOrigin(UriHttpEndpoint("algorithm_gateway_url", "http://h")) == "http://h"));
  REQUIRE((HttpEndpointRefusalMessage("algorithm_gateway_url", "ftp://h") ==
           "algorithm_gateway_url 'ftp://h' must start with http:// or https://"));
}

TEST_CASE("an http endpoint refuses every string that is not an http url", "[uri]") {
  for (const char* const bad :
       {"", "ftp://h", "s3://bucket/prefix", "/data/lake", "h://", "://h"}) {
    INFO(bad);
    REQUIRE_THROWS_AS(UriHttpEndpoint("ai_provider base_url", bad), duckdb::Exception);
    try {
      UriHttpEndpoint("algorithm_gateway_url", bad);
      REQUIRE(false);
    } catch (const duckdb::Exception& error) {
      const std::string text(error.what());
      REQUIRE((text.find(HttpEndpointRefusalMessage("algorithm_gateway_url", bad)) !=
               std::string::npos));
    }
  }
}

TEST_CASE("s3 aliases are normalized whatever case they are written in", "[uri]") {
  REQUIRE((LanceNormalizeS3Scheme("s3a://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeS3Scheme("S3A://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeS3Scheme("s3n://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeS3Scheme("S3N://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeS3Scheme("s3://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeS3Scheme("gs://b/k") == "gs://b/k"));
  REQUIRE((LanceNormalizeS3Scheme("/data/lake") == "/data/lake"));
  REQUIRE(LanceNormalizeS3Scheme("").empty());
}

TEST_CASE("an object store open scheme folds every s3 alias into s3", "[uri]") {
  REQUIRE((LanceNormalizeObjectOpenScheme("s3a://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeObjectOpenScheme("s3n://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeObjectOpenScheme("tos://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeObjectOpenScheme("s3://b/k") == "s3://b/k"));
  REQUIRE((LanceNormalizeObjectOpenScheme("gs://b/k") == "gs://b/k"));
  REQUIRE((LanceNormalizeObjectOpenScheme("/data/lake") == "/data/lake"));
  REQUIRE(LanceNormalizeObjectOpenScheme("").empty());
}

TEST_CASE("an s3 location is one whose scheme is s3", "[uri]") {
  REQUIRE(LanceUriHasS3Scheme("s3://bucket/key"));
  REQUIRE(LanceUriHasS3Scheme("s3://bucket"));
  REQUIRE_FALSE(LanceUriHasS3Scheme("s3a://bucket/key"));
  REQUIRE_FALSE(LanceUriHasS3Scheme("s3n://bucket/key"));
  REQUIRE_FALSE(LanceUriHasS3Scheme("S3://bucket/key"));
  REQUIRE_FALSE(LanceUriHasS3Scheme("gs://bucket/key"));
  REQUIRE_FALSE(LanceUriHasS3Scheme("https://bucket/key"));
  REQUIRE_FALSE(LanceUriHasS3Scheme("/data/lake"));
  REQUIRE_FALSE(LanceUriHasS3Scheme(""));
}

TEST_CASE("an http location is one whose scheme is http or https", "[uri]") {
  REQUIRE(LanceUriHasHttpScheme("http://host/ns"));
  REQUIRE(LanceUriHasHttpScheme("https://host/ns"));
  REQUIRE(LanceUriHasHttpScheme("HTTP://host/ns"));
  REQUIRE(LanceUriHasHttpScheme("Http://host/ns"));
  REQUIRE_FALSE(LanceUriHasHttpScheme("s3://bucket/key"));
  REQUIRE_FALSE(LanceUriHasHttpScheme("ftp://host/ns"));
  REQUIRE_FALSE(LanceUriHasHttpScheme("/data/lake"));
  REQUIRE_FALSE(LanceUriHasHttpScheme(""));
}

TEST_CASE("an s3 bucket is read only out of an s3 location", "[uri]") {
  REQUIRE((LanceS3Bucket("s3://bucket/key") == "bucket"));
  REQUIRE((LanceS3Bucket("s3://bucket") == "bucket"));
  REQUIRE((LanceS3Bucket("s3://bucket/") == "bucket"));
  REQUIRE(LanceS3Bucket("s3a://bucket/key").empty());
  REQUIRE(LanceS3Bucket("gs://bucket/key").empty());
  REQUIRE(LanceS3Bucket("/data/lake").empty());
  REQUIRE(LanceS3Bucket("").empty());
}
