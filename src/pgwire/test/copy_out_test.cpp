#include "pgwire/binary.hpp"
#include "pgwire/copy.hpp"
#include "pgwire/session.hpp"

#include "duckdb.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

#include "catch.hpp"
#include "pgwire_test_support.hpp"

namespace {

using hyleon::pgwire::AppendBigEndian16;
using hyleon::pgwire::AppendBigEndian32;
using hyleon::pgwire::kCopyBinarySignature;
using hyleon::pgwire::testing::CatalogDeployment;
using hyleon::pgwire::testing::RecordingSink;
using hyleon::pgwire::testing::SessionOptionsFor;

class CopyOutFixture {
public:
  explicit CopyOutFixture(std::string name) : name_(std::move(name)) {}

  std::unique_ptr<hyleon::pgwire::Session> Start() {
    RecordingSink started;
    auto session = hyleon::pgwire::testing::StartSession(
        deployment_.database, SessionOptionsFor(deployment_.default_catalog, "hyleon"), name_,
        started);
    REQUIRE((session != nullptr));
    return session;
  }

private:
  std::string name_;
  CatalogDeployment deployment_;
};

std::string BinaryNullRow() {
  std::string expected(kCopyBinarySignature);
  AppendBigEndian32(expected, 0);
  AppendBigEndian32(expected, 0);
  AppendBigEndian16(expected, 1);
  AppendBigEndian32(expected, 0xFFFFFFFFU);
  AppendBigEndian16(expected, 0xFFFF);
  return expected;
}

}

TEST_CASE("a binary COPY refuses a column type the format cannot carry", "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_unsupported");
  auto session = fixture.Start();

  RecordingSink rejected;
  session->SimpleQuery("COPY (SELECT INTERVAL 1 DAY AS span) TO STDOUT (FORMAT binary)", rejected);

  REQUIRE((rejected.ErrorSqlState() == "0A000"));
  REQUIRE((rejected.ErrorMessage().find("column \"span\" is not supported") != std::string::npos));
  REQUIRE(rejected.CopyData().empty());
  REQUIRE((rejected.MessageCount('H') == 0));
}

TEST_CASE("a binary COPY writes a NULL field with the all-ones length prefix",
          "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_binary_null");
  auto session = fixture.Start();

  RecordingSink copied;
  session->SimpleQuery("COPY (SELECT NULL::INTEGER AS absent) TO STDOUT (FORMAT binary)", copied);

  REQUIRE(copied.ErrorSqlState().empty());
  REQUIRE((copied.CopyData() == BinaryNullRow()));
  REQUIRE((copied.CommandTag() == "COPY 1"));
}

TEST_CASE("a binary COPY reports an array no binary representation can carry",
          "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_ragged_array");
  auto session = fixture.Start();

  RecordingSink rejected;
  session->SimpleQuery(
      "COPY (SELECT [NULL::INTEGER[], [1, 2]] AS ragged) TO STDOUT (FORMAT binary)", rejected);

  REQUIRE((rejected.ErrorSqlState() == "0A000"));
  REQUIRE((rejected.ErrorMessage().find("column \"ragged\" cannot represent this array") !=
           std::string::npos));
  REQUIRE(rejected.CommandTag().empty());
}

TEST_CASE("a binary COPY reports a scalar outside the numeric bounds", "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_bignum_bounds");
  auto session = fixture.Start();

  RecordingSink rejected;
  session->SimpleQuery(
      "COPY (SELECT CAST(repeat('9', 1001) AS BIGNUM) AS big) TO STDOUT (FORMAT binary)", rejected);

  REQUIRE((rejected.ErrorSqlState() == "0A000"));
  REQUIRE((rejected.ErrorMessage().find("column \"big\" cannot represent this value") !=
           std::string::npos));
  REQUIRE((rejected.ErrorMessage().find("array") == std::string::npos));
  REQUIRE(rejected.CommandTag().empty());
}

TEST_CASE("a COPY TO STDOUT reports an unknown relation through the backend error",
          "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_missing_relation");
  auto session = fixture.Start();

  RecordingSink rejected;
  session->SimpleQuery("COPY hyleon.main.absent_table TO STDOUT", rejected);

  REQUIRE((rejected.ErrorSqlState() == "42P01"));
  REQUIRE((rejected.ErrorMessage().find("absent_table") != std::string::npos));
  REQUIRE((rejected.MessageCount('H') == 0));
}

TEST_CASE("a COPY TO STDOUT reports a rejected statement", "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_rejected");
  auto session = fixture.Start();

  RecordingSink rejected;
  session->SimpleQuery(
      "COPY (SELECT 1 AS only_value) TO STDOUT (FORMAT csv, DELIMITER ',', QUOTE ',')", rejected);

  REQUIRE((rejected.ErrorSqlState() == "22023"));
  REQUIRE((rejected.ErrorMessage() == "COPY delimiter and quote must be different"));
  REQUIRE((rejected.MessageCount('H') == 0));
}

TEST_CASE("a text COPY writes the header row with the configured delimiter", "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_text_header");
  auto session = fixture.Start();

  RecordingSink copied;
  session->SimpleQuery(
      "COPY (SELECT 1 AS left_value, 2 AS right_value) TO STDOUT "
      "(FORMAT text, HEADER true)",
      copied);

  REQUIRE(copied.ErrorSqlState().empty());
  REQUIRE((copied.CopyData() == "left_value\tright_value\n1\t2\n"));
}

TEST_CASE("a text COPY escapes the control characters the format names", "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_text_escapes");
  auto session = fixture.Start();

  RecordingSink copied;
  session->SimpleQuery(
      "COPY (SELECT chr(8) || chr(12) || chr(10) || chr(13) || chr(9) || "
      "chr(11) || ',' || 'b' AS escaped) TO STDOUT (FORMAT text)",
      copied);

  REQUIRE(copied.ErrorSqlState().empty());
  REQUIRE((copied.CopyData() == "\\b\\f\\n\\r\\t\\v,b\n"));

  RecordingSink delimited;
  session->SimpleQuery(
      "COPY (SELECT 'a' || '|' || 'b' AS escaped) TO STDOUT "
      "(FORMAT text, DELIMITER '|')",
      delimited);

  REQUIRE(delimited.ErrorSqlState().empty());
  REQUIRE((delimited.CopyData() == "a\\|b\n"));
}

TEST_CASE("a text COPY disambiguates a value that reads as the NULL string", "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_null_collision");
  auto session = fixture.Start();

  RecordingSink copied;
  session->SimpleQuery(
      "COPY (SELECT 'NA' AS value, NULL::VARCHAR AS absent) TO STDOUT "
      "(FORMAT text, NULL 'NA')",
      copied);

  REQUIRE(copied.ErrorSqlState().empty());
  REQUIRE((copied.CopyData() != "NA\tNA\n"));
  REQUIRE((copied.CopyData().find('\t') != std::string::npos));
  REQUIRE((copied.CopyData().substr(copied.CopyData().find('\t') + 1) == "NA\n"));
}

TEST_CASE("a text COPY flushes stdout once the buffer passes the threshold", "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_flush");
  auto session = fixture.Start();

  RecordingSink copied;
  session->SimpleQuery(
      "COPY (SELECT repeat('x', 40000) AS payload FROM range(4)) TO STDOUT "
      "(FORMAT text)",
      copied);

  REQUIRE(copied.ErrorSqlState().empty());
  REQUIRE((copied.CopyData().size() == std::size_t{40001} * 4));
  REQUIRE((copied.CopyData().front() == 'x'));
  REQUIRE((copied.CopyData().back() == '\n'));
  REQUIRE((copied.MessageCount('d') >= 2));
}

TEST_CASE("a text and a CSV COPY render TIMESTAMPTZ in the session timezone", "[pgwire_copy_out]") {
  const std::string select =
      "SELECT TIMESTAMPTZ '2020-02-29 12:34:56.789012+05:30' AS instant, "
      "strptime('2020-02-29 12:34:56.789012345+05:30', '%Y-%m-%d %H:%M:%S.%n%z') AS precise";

  const CatalogDeployment utc_deployment;
  RecordingSink utc_started;
  auto utc_session = hyleon::pgwire::testing::StartSession(
      utc_deployment.database, SessionOptionsFor(utc_deployment.default_catalog, "hyleon", "UTC"),
      "hyleon_copy_out_zone_utc", utc_started);
  REQUIRE((utc_session != nullptr));
  RecordingSink utc_text;
  utc_session->SimpleQuery("COPY (" + select + ") TO STDOUT (FORMAT text)", utc_text);
  REQUIRE(utc_text.ErrorSqlState().empty());
  REQUIRE(
      (utc_text.CopyData() == "2020-02-29 07:04:56.789012+00\t2020-02-29 07:04:56.789012345+00\n"));

  RecordingSink utc_csv;
  utc_session->SimpleQuery("COPY (" + select + ") TO STDOUT (FORMAT csv)", utc_csv);
  REQUIRE(utc_csv.ErrorSqlState().empty());
  REQUIRE(
      (utc_csv.CopyData() == "2020-02-29 07:04:56.789012+00,2020-02-29 07:04:56.789012345+00\n"));

  const CatalogDeployment shanghai_deployment;
  RecordingSink shanghai_started;
  auto shanghai_session = hyleon::pgwire::testing::StartSession(
      shanghai_deployment.database,
      SessionOptionsFor(shanghai_deployment.default_catalog, "hyleon", "Asia/Shanghai"),
      "hyleon_copy_out_zone_shanghai", shanghai_started);
  REQUIRE((shanghai_session != nullptr));
  RecordingSink shanghai_text;
  shanghai_session->SimpleQuery("COPY (" + select + ") TO STDOUT (FORMAT text)", shanghai_text);
  REQUIRE(shanghai_text.ErrorSqlState().empty());
  REQUIRE((shanghai_text.CopyData() ==
           "2020-02-29 15:04:56.789012+08\t2020-02-29 15:04:56.789012345+08\n"));

  RecordingSink shanghai_csv;
  shanghai_session->SimpleQuery("COPY (" + select + ") TO STDOUT (FORMAT csv)", shanghai_csv);
  REQUIRE(shanghai_csv.ErrorSqlState().empty());
  REQUIRE((shanghai_csv.CopyData() ==
           "2020-02-29 15:04:56.789012+08,2020-02-29 15:04:56.789012345+08\n"));
}

namespace {

std::string ReadWholeFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
}

}

TEST_CASE("a COPY to a file that fails mid-stream keeps the destination the statement named",
          "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_failed_file_keeps_destination");
  auto session = fixture.Start();
  RecordingSink setup;
  session->SimpleQuery("CREATE TABLE hyleon.main.copy_out_tail (id BIGINT, body VARCHAR)", setup);
  REQUIRE(setup.ErrorSqlState().empty());
  session->SimpleQuery(
      "INSERT INTO hyleon.main.copy_out_tail SELECT UNNEST(range(4000))::BIGINT, 'small'", setup);
  REQUIRE(setup.ErrorSqlState().empty());
  session->SimpleQuery(
      "UPDATE hyleon.main.copy_out_tail SET body = repeat('x', 3000000000) WHERE id = 3000", setup);
  REQUIRE(setup.ErrorSqlState().empty());
  const std::string path = "/tmp/hyleon_copy_out_failed_target.bin";
  {
    std::ofstream old_file(path, std::ios::binary);
    old_file << std::string(500000, 'K');
  }

  RecordingSink failed;
  session->SimpleQuery("COPY (SELECT body FROM hyleon.main.copy_out_tail ORDER BY id) TO '" + path +
                           "' (FORMAT binary)",
                       failed);
  INFO(failed.ErrorMessage());
  REQUIRE((failed.ErrorSqlState() == "0A000"));
  REQUIRE((failed.MessageCount('C') == 0));
  REQUIRE((ReadWholeFile(path) == std::string(500000, 'K')));
  REQUIRE_FALSE(std::filesystem::exists(path + ".hyleon-copy-tmp"));

  RecordingSink copied;
  session->SimpleQuery(
      "COPY (SELECT id FROM hyleon.main.copy_out_tail WHERE id < 2 ORDER BY id) "
      "TO '" +
          path + "' (FORMAT csv)",
      copied);
  REQUIRE(copied.ErrorSqlState().empty());
  REQUIRE((copied.CommandTag() == "COPY 2"));
  REQUIRE((ReadWholeFile(path) == "0\n1\n"));
  REQUIRE((std::remove(path.c_str()) == 0 || errno == ENOENT));
}

TEST_CASE("a binary COPY to a file refuses a staging file another writer left in place",
          "[pgwire_copy_out]") {
  CopyOutFixture fixture("hyleon_copy_out_staged_file_left_in_place");
  auto session = fixture.Start();
  const std::string path = "/tmp/hyleon_copy_out_staged_file.bin";
  const std::string staged = path + ".hyleon-copy-tmp";
  std::filesystem::remove(path);
  {
    std::ofstream foreign(staged, std::ios::binary);
    foreign << "someone else's staging file";
  }
  RecordingSink refused;
  session->SimpleQuery("COPY (SELECT 1 AS only_value) TO '" + path + "' (FORMAT binary)", refused);
  INFO(refused.ErrorMessage());
  REQUIRE((refused.ErrorSqlState() == "58030"));
  REQUIRE((refused.ErrorMessage().find("already exists") != std::string::npos));
  REQUIRE((refused.MessageCount('C') == 0));
  REQUIRE((ReadWholeFile(staged) == "someone else's staging file"));
  REQUIRE_FALSE(std::filesystem::exists(path));

  RecordingSink copied;
  std::filesystem::remove(staged);
  session->SimpleQuery("COPY (SELECT 1 AS only_value) TO '" + path + "' (FORMAT binary)", copied);
  INFO(copied.ErrorMessage());
  REQUIRE(copied.ErrorSqlState().empty());
  REQUIRE((copied.CommandTag() == "COPY 1"));
  REQUIRE_FALSE(std::filesystem::exists(staged));
  std::filesystem::remove(path);
}

TEST_CASE("a non-superuser cannot copy to or from a server file", "[pgwire_copy_out]") {
  const hyleon::pgwire::testing::CatalogDeployment deployment;
  hyleon::pgwire::SessionOptions options = hyleon::pgwire::testing::SessionOptionsFor(
      deployment.default_catalog, deployment.default_catalog);
  options.role_id = 1;
  options.superuser = false;
  RecordingSink started;
  auto session = hyleon::pgwire::testing::StartSession(deployment.database, options,
                                                       "hyleon_copy_file_denied", started);
  REQUIRE((session != nullptr));
  const std::string path =
      (std::filesystem::temp_directory_path() / "hyleon_copy_file_denied.txt").string();
  std::error_code ignored;
  std::filesystem::remove(path, ignored);

  RecordingSink out_sink;
  session->SimpleQuery("COPY (SELECT 1 AS only_value) TO '" + path + "' (FORMAT csv)", out_sink);
  INFO("out sqlstate=" << out_sink.ErrorSqlState() << " message=" << out_sink.ErrorMessage());
  REQUIRE((out_sink.ErrorSqlState() == "42501"));
  REQUIRE_FALSE(std::filesystem::exists(path));

  RecordingSink in_sink;
  session->SimpleQuery("COPY hyleon.main.copy_denied FROM '" + path + "' (FORMAT csv)", in_sink);
  INFO("in sqlstate=" << in_sink.ErrorSqlState() << " message=" << in_sink.ErrorMessage());
  REQUIRE((in_sink.ErrorSqlState() == "42501"));
}
