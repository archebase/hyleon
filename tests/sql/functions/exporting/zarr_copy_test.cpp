#include "catch.hpp"

#include <zstd.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/sql/functions/export_copy.hpp"

#include "hyleon/common/json/json_support.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

using namespace hyleon::sql;
using namespace ::hyleon::common;
using namespace ::hyleon::testing;

namespace {

using duckdb::idx_t;
using duckdb::LogicalType;
using duckdb::LogicalTypeId;
using hyleon::sql::IsSupportedValueType;
using hyleon::sql::LeRobotDType;
using hyleon::sql::ZarrDType;
using hyleon::sql::ZarrElementWidth;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::ReadFile;
using ::hyleon::testing::RequireContains;
using ::hyleon::testing::ScratchPath;

struct ExpectedExportType {
  LogicalTypeId id;
  const char* lerobot_dtype;
  const char* zarr_dtype;
  idx_t zarr_element_width;
};

void RequireExportTypes(const std::array<ExpectedExportType, 12>& expected) {
  for (const auto& row : expected) {
    const LogicalType type(row.id);
    INFO(type.ToString());
    REQUIRE((LeRobotDType(type) == row.lerobot_dtype));
    REQUIRE((ZarrDType(type) == row.zarr_dtype));
    REQUIRE((ZarrElementWidth(type) == row.zarr_element_width));
    REQUIRE(IsSupportedValueType(type));
  }
}

void RequireUnsupportedExportType() {
  const LogicalType unsupported(LogicalTypeId::DATE);
  REQUIRE(LeRobotDType(unsupported).empty());
  REQUIRE(ZarrDType(unsupported).empty());
  REQUIRE((ZarrElementWidth(unsupported) == 0));
  REQUIRE_FALSE(IsSupportedValueType(unsupported));
}

}

namespace {

void VerifyTemperatureChunks(const std::string& path) {
  RequireContains(path + "/temperature/.zarray", R"("dtype": "<f8")");
  RequireContains(path + "/temperature/.zarray", "\"shape\": [3]");
  RequireContains(path + "/temperature/.zarray", "\"chunks\": [2]");
  RequireContains(path + "/temperature/.zarray", R"("compressor": null)");
  REQUIRE(std::filesystem::exists(path + "/temperature/0"));
  REQUIRE(std::filesystem::exists(path + "/temperature/1"));
  const auto first_temperature = ReadFile(path + "/temperature/0");
  REQUIRE((first_temperature.size() == 2 * sizeof(double)));
  REQUIRE((::hyleon::common::ReadF64(first_temperature, 0) == 1.5));
  REQUIRE((::hyleon::common::ReadF64(first_temperature, sizeof(double)) == 2.5));
  const auto second_temperature = ReadFile(path + "/temperature/1");
  REQUIRE((second_temperature.size() == sizeof(double)));
  REQUIRE((::hyleon::common::ReadF64(second_temperature, 0) == 3.5));
}

void VerifyStateChunks(const std::string& path) {
  RequireContains(path + "/observation.state/.zarray", "\"shape\": [3, 2]");
  RequireContains(path + "/observation.state/.zarray", "\"chunks\": [2, 2]");
  const auto state_chunk = ReadFile(path + "/observation.state/0.0");
  REQUIRE((state_chunk.size() == static_cast<size_t>(2 * 2) * sizeof(double)));
  REQUIRE((::hyleon::common::ReadF64(state_chunk, 0) == 1.0));
  REQUIRE((::hyleon::common::ReadF64(state_chunk, sizeof(double)) == 2.0));
  REQUIRE((::hyleon::common::ReadF64(state_chunk, sizeof(double) * 2) == 3.0));
  REQUIRE((::hyleon::common::ReadF64(state_chunk, sizeof(double) * 3) == 4.0));
}

void VerifyLabelChunks(const std::string& path) {
  RequireContains(path + "/label/.zarray", R"("dtype": "<U5")");
  const auto label_chunk = ReadFile(path + "/label/0");
  REQUIRE((label_chunk.size() == static_cast<size_t>(2 * 5 * 4)));
  REQUIRE((::hyleon::common::ReadU32(label_chunk, 0) == static_cast<uint32_t>('h')));
  REQUIRE((::hyleon::common::ReadU32(label_chunk, 4) == static_cast<uint32_t>('e')));
  REQUIRE((::hyleon::common::ReadU32(label_chunk, static_cast<size_t>(5 * 4)) ==
           static_cast<uint32_t>('h')));
}

}

TEST_CASE("the spaced JSON object helper writes the bytes the export files keep", "[export_zarr]") {
  using ::hyleon::common::JsonArrayElementPrefix;
  using ::hyleon::common::JsonObjectElements;

  REQUIRE((JsonObjectElements({{"dtype", "\"<f8\""}, {"shape", "[3]"}}, true) ==
           R"({"dtype": "<f8", "shape": [3]})"));
  REQUIRE(
      (JsonObjectElements({{"name", "\"temperature\""}}, true) == R"({"name": "temperature"})"));
  REQUIRE((JsonObjectElements({{"count", "[3]"}}) == R"({"count":[3]})"));
  bool first = true;
  REQUIRE((JsonArrayElementPrefix(first, true).empty()));
  REQUIRE((JsonArrayElementPrefix(first, true) == ", "));
  REQUIRE((JsonArrayElementPrefix(first, false) == ","));
}

TEST_CASE("COPY FORMAT zarr writes a group of chunked arrays", "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_group");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES "
      "(1.5::DOUBLE, 11::BIGINT, 'hello'::VARCHAR, [1.0, 2.0]::DOUBLE[]), "
      "(2.5::DOUBLE, 22::BIGINT, 'hi'::VARCHAR, [3.0, 4.0]::DOUBLE[]), "
      "(3.5::DOUBLE, 33::BIGINT, 'yo'::VARCHAR, [5.0, 6.0]::DOUBLE[])) "
      "t(temperature, step, label, \"observation.state\")) TO '" +
      path + "' (FORMAT zarr, CHUNK_ROWS 2)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  RequireContains(path + "/.zgroup", "\"zarr_format\": 2");
  RequireContains(path + "/.zattrs", "\"rows\": 3");
  RequireContains(path + "/.zattrs", "\"temperature\"");
  RequireContains(path + "/.zattrs", "\"observation.state\"");

  VerifyTemperatureChunks(path);
  VerifyStateChunks(path);
  VerifyLabelChunks(path);
}

TEST_CASE("an array under a name a zarr node cannot hold is renamed", "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_node");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT 1.0::DOUBLE AS \"a/b\", 2.0::DOUBLE AS \".hidden\", "
      "3.0::DOUBLE AS \"a\"\"b\") TO '" +
      path + "' (FORMAT zarr)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
  RequireContains(path + "/.zattrs", R"("name": "a/b")");
  const auto attrs = ReadFile(path + "/.zattrs");
  REQUIRE((attrs.find("\"array\": \"column_0_a_b\"") != std::string::npos));
  REQUIRE((attrs.find("\"array\": \"column_1__hidden\"") != std::string::npos));
  REQUIRE((attrs.find("\"name\": \"a\\\"b\"") != std::string::npos));
  REQUIRE((attrs.find("\"array\": \"column_2_a_b\"") != std::string::npos));
}

TEST_CASE("a renamed zarr array that collides again still gets its own node", "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_secondary_node");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT 1.0::DOUBLE AS \"column_1_a_b_2\", 2.0::DOUBLE AS \"a?b\", "
      "3.0::DOUBLE AS \"column_1_a_b\") TO '" +
      path + "' (FORMAT zarr)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
  const auto attrs = ReadFile(path + "/.zattrs");
  REQUIRE((attrs.find("\"array\": \"column_1_a_b_2\"") != std::string::npos));
  REQUIRE((attrs.find("\"array\": \"column_1_a_b\"") != std::string::npos));
  REQUIRE((attrs.find("\"array\": \"column_1_a_b_3\"") != std::string::npos));
  RequireContains(path + "/column_1_a_b_2/.zarray", "\"shape\": [1]");
  RequireContains(path + "/column_1_a_b/.zarray", "\"shape\": [1]");
  RequireContains(path + "/column_1_a_b_3/.zarray", "\"shape\": [1]");
}

TEST_CASE("a zarr copy the writer refuses reports why", "[export_zarr]") {
  struct Refusal {
    const char* name;
    const char* sql;
    std::vector<std::string> fragments;
    std::string target;
    std::vector<std::string> absent;
  };
  const std::vector<Refusal> refusals = {
      {"a column with no array representation is refused",
       "COPY (SELECT MAP {'a': 1} AS m) TO '/tmp/hyleon_export_zarr_refused' (FORMAT zarr)",
       {"no array representation"},
       {},
       {}},
      {"a list column whose rows carry no values is refused",
       "COPY (SELECT * FROM (VALUES ([]::DOUBLE[]), ([]::DOUBLE[])) t(\"observation.state\")) TO "
       "'/tmp/hyleon_export_zarr_empty_list' (FORMAT zarr)",
       {"observation.state", "carry no values"},
       {},
       {}},
      {"a copy the engine turned into a directory output is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_zarr_dirout' (FORMAT zarr, ORDER_BY "
       "(v))",
       {"ORDER_COLUMN"},
       {},
       {}},
      {"a zarr chunk row count has to be positive",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_zarr_chunks' (FORMAT zarr, "
       "CHUNK_ROWS 0)",
       {"CHUNK_ROWS"},
       {},
       {}},
      {"a zarr chunk row count beyond the writer limit is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_zarr_chunks_max' (FORMAT zarr, "
       "CHUNK_ROWS 9223372036854775807)",
       {"CHUNK_ROWS"},
       {},
       {}},
      {"a zarr chunk that does not fit its buffer is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_zarr_chunks_bytes' (FORMAT zarr, "
       "CHUNK_ROWS 2147483647)",
       {"lower CHUNK_ROWS"},
       {},
       {}},
      {"a zarr compressor other than zstd is refused",
       "COPY (SELECT 1.0::DOUBLE AS v) TO '/tmp/hyleon_export_zarr_bad_compressor' (FORMAT zarr, "
       "COMPRESSION 'lz4')",
       {"only supports zstd"},
       {},
       {}},
      {"a zarr copy whose second column has no shape leaves no group markers",
       "COPY (SELECT * FROM (VALUES (1.0::DOUBLE, []::DOUBLE[]), (2.0::DOUBLE, []::DOUBLE[])) "
       "t(temperature, \"observation.state\")) TO '/tmp/hyleon_export_zarr_partial' (FORMAT zarr)",
       {"observation.state", "carry no values"},
       "/tmp/hyleon_export_zarr_partial",
       {"/tmp/hyleon_export_zarr_partial/.zgroup", "/tmp/hyleon_export_zarr_partial/.zattrs",
        "/tmp/hyleon_export_zarr_partial/observation.state"}},
  };
  for (const auto& refusal : refusals) {
    INFO(refusal.name);
    if (!refusal.target.empty()) {
      std::filesystem::remove_all(refusal.target);
    }
    EngineFixture fixture;
    auto& session = fixture.Session();
    ExecuteExpectErrorContaining(session, refusal.sql, refusal.fragments);
    for (const auto& absent : refusal.absent) {
      INFO(absent);
      REQUIRE_FALSE(std::filesystem::exists(absent));
    }
  }
}

TEST_CASE("COPY FORMAT zarr compresses chunks when COMPRESSION names zstd", "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_zstd");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy =
      session.Query("COPY (SELECT 1.5::DOUBLE AS temperature FROM range(0, 100)) TO '" + path +
                    "' (FORMAT zarr, CHUNK_ROWS 50, COMPRESSION 'zstd', COMPRESSION_LEVEL 5)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  RequireContains(path + "/temperature/.zarray", R"("compressor": {"id": "zstd", "level": 5})");
  const auto compressed = ReadFile(path + "/temperature/0");
  REQUIRE((compressed.size() < 50 * sizeof(double)));

  std::string raw(50 * sizeof(double), '\0');
  const auto written =
      duckdb_zstd::ZSTD_decompress(raw.data(), raw.size(), compressed.data(), compressed.size());
  REQUIRE((duckdb_zstd::ZSTD_isError(written) == 0));
  REQUIRE((static_cast<size_t>(written) == raw.size()));
  REQUIRE((::hyleon::common::ReadF64(raw, 0) == 1.5));
}

TEST_CASE("the export type table maps each logical type", "[export_zarr]") {
  const std::array<ExpectedExportType, 12> expected = {{
      {LogicalTypeId::VARCHAR, "string", "<U", 0},
      {LogicalTypeId::DOUBLE, "float64", "<f8", 8},
      {LogicalTypeId::FLOAT, "float32", "<f4", 4},
      {LogicalTypeId::UBIGINT, "uint64", "<u8", 8},
      {LogicalTypeId::UINTEGER, "uint32", "<u4", 4},
      {LogicalTypeId::USMALLINT, "uint16", "<u2", 2},
      {LogicalTypeId::UTINYINT, "uint8", "<u1", 1},
      {LogicalTypeId::BIGINT, "int64", "<i8", 8},
      {LogicalTypeId::INTEGER, "int32", "<i4", 4},
      {LogicalTypeId::SMALLINT, "int16", "<i2", 2},
      {LogicalTypeId::TINYINT, "int8", "<i1", 1},
      {LogicalTypeId::BOOLEAN, "bool", "|b1", 1},
  }};
  RequireExportTypes(expected);
  RequireUnsupportedExportType();
}

TEST_CASE("a copy refuses a zarr option it does not know", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "COPY (SELECT 1.0::DOUBLE AS temperature) TO '/tmp/hyleon_zarr_copy_unknown_option' "
      "(FORMAT zarr, CHUNK_ROWSS 2)",
      "Unrecognized option \"chunk_rowss\"");
}

TEST_CASE("an unopened export row buffer refuses to append or hand out its connection",
          "[export_zarr]") {
  hyleon::sql::ExportRowBuffer rows;
  REQUIRE((rows.RowCount() == 0));
  REQUIRE_THROWS_AS(rows.GetConnection(), duckdb::InternalException);

  duckdb::DataChunk chunk;
  chunk.Initialize(duckdb::Allocator::DefaultAllocator(), {LogicalType::INTEGER});
  chunk.SetChildCardinality(1);
  chunk.data[0].SetValue(0, duckdb::Value::INTEGER(7));
  REQUIRE_THROWS_AS(rows.Append(chunk), duckdb::InternalException);
}

TEST_CASE("an export row buffer cannot be opened twice", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  hyleon::sql::ExportRowBuffer rows;
  const duckdb::vector<duckdb::Identifier> names{duckdb::Identifier("value")};
  const duckdb::vector<LogicalType> types{LogicalType::INTEGER};
  rows.Open(*session.context, names, types);
  REQUIRE_THROWS_AS(rows.Open(*session.context, names, types), duckdb::InternalException);
}

TEST_CASE("the export text writer refuses to overwrite an existing file", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);
  const ScratchPath path("/tmp/hyleon_export_zarr_text_file.txt");
  ::hyleon::testing::WriteFile(path, "existing");

  REQUIRE_THROWS_AS(hyleon::sql::WriteTextFile(fs, path, "replacement"), duckdb::IOException);
  REQUIRE((ReadFile(std::filesystem::path(static_cast<const std::string&>(path))) == "existing"));
}

TEST_CASE("the export text writer refuses a staging file another writer left in place",
          "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);
  const ScratchPath path("/tmp/hyleon_export_zarr_staged_file.txt");
  const std::string staged = std::string(path) + ".tmp";
  WriteFile(staged, "someone else's staging file");

  REQUIRE_THROWS_AS(hyleon::sql::WriteTextFile(fs, path, "replacement"), duckdb::IOException);
  REQUIRE((ReadFile(std::filesystem::path(staged)) == "someone else's staging file"));
}

TEST_CASE("the export directory helper leaves paths it cannot create alone", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);

  REQUIRE_NOTHROW(hyleon::sql::EnsureDirectory(fs, ""));
  REQUIRE_NOTHROW(hyleon::sql::EnsureDirectory(fs, "s3://bucket/prefix"));
}

TEST_CASE("the export scalar query reports a failed inspection and an empty result",
          "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  REQUIRE_THROWS_AS(hyleon::sql::QueryScalar(session, "SELECT * FROM no_such_export_table"),
                    duckdb::InvalidInputException);
  const auto nothing = hyleon::sql::QueryScalar(session, "SELECT 1 WHERE false");
  REQUIRE(nothing.IsNull());
  const auto answer = hyleon::sql::QueryScalar(session, "SELECT 42");
  REQUIRE((duckdb::BigIntValue::Get(answer.DefaultCastAs(LogicalType::BIGINT)) == 42));
}

TEST_CASE("a column whose rows are all NULL lists cannot be described", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  hyleon::sql::ExportRowBuffer rows;
  const duckdb::vector<duckdb::Identifier> names{duckdb::Identifier("values")};
  const duckdb::vector<LogicalType> types{LogicalType::LIST(LogicalType::INTEGER)};
  rows.Open(*session.context, names, types);

  duckdb::DataChunk chunk;
  chunk.Initialize(duckdb::Allocator::DefaultAllocator(), types);
  chunk.SetChildCardinality(1);
  chunk.data[0].SetValue(0, duckdb::Value(types[0]));
  rows.Append(chunk);

  const auto profile = hyleon::sql::ProfileExport(rows, types);
  REQUIRE((profile[0].value.count == 0));
  REQUIRE_THROWS_AS(hyleon::sql::ListLengthOf(profile[0], "values", "zarr"),
                    duckdb::InvalidInputException);
}

TEST_CASE("the export JSON double renders a non-finite value as null", "[export_zarr]") {
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  const auto inf = std::numeric_limits<double>::infinity();
  REQUIRE((::hyleon::common::JsonDouble(nan) == "null"));
  REQUIRE((::hyleon::common::JsonDouble(inf) == "null"));
  REQUIRE((::hyleon::common::JsonDouble(-inf) == "null"));
  REQUIRE((::hyleon::common::JsonDouble(1.5) == "1.5"));
}

TEST_CASE("a zarr copy without ORDER_COLUMN keeps the sink row order", "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_sink_order");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES (30::BIGINT, 3.0::DOUBLE), "
      "(10::BIGINT, 1.0::DOUBLE), (20::BIGINT, 2.0::DOUBLE)) t(step, temperature)) TO "
      "'" +
      path + "' (FORMAT zarr)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto chunk = ReadFile(path + "/temperature/0");
  REQUIRE((chunk.size() == 3 * sizeof(double)));
  REQUIRE((::hyleon::common::ReadF64(chunk, 0) == 3.0));
  REQUIRE((::hyleon::common::ReadF64(chunk, sizeof(double)) == 1.0));
  REQUIRE((::hyleon::common::ReadF64(chunk, sizeof(double) * 2) == 2.0));
}

TEST_CASE("a zarr copy with ORDER_COLUMN writes the rows in that column's order", "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_order_column");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES (30::BIGINT, 3.0::DOUBLE), "
      "(10::BIGINT, 1.0::DOUBLE), (20::BIGINT, 2.0::DOUBLE)) t(step, temperature)) TO "
      "'" +
      path + "' (FORMAT zarr, ORDER_COLUMN 'step')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto chunk = ReadFile(path + "/temperature/0");
  REQUIRE((chunk.size() == 3 * sizeof(double)));
  REQUIRE((::hyleon::common::ReadF64(chunk, 0) == 1.0));
  REQUIRE((::hyleon::common::ReadF64(chunk, sizeof(double)) == 2.0));
  REQUIRE((::hyleon::common::ReadF64(chunk, sizeof(double) * 2) == 3.0));
}

TEST_CASE("a zarr copy whose ORDER_COLUMN names an unselected column is refused", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "COPY (SELECT 1.0::DOUBLE AS temperature) TO '/tmp/hyleon_export_zarr_order_column_absent' "
      "(FORMAT zarr, ORDER_COLUMN 'step')",
      "ORDER_COLUMN names the column step, which the COPY query does not select");
}

TEST_CASE("COPY FORMAT zarr writes one little-endian UTF-32 code point per character",
          "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_utf32");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES ('a'::VARCHAR), ('\xC3\xA9'::VARCHAR), "
      "('\xE6\x97\xA5'::VARCHAR), ('\xF0\x9F\x98\x80'::VARCHAR)) t(\"c\")) TO '" +
      path + "' (FORMAT zarr)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  RequireContains(path + "/c/.zarray", R"("dtype": "<U1")");
  const auto chunk = ReadFile(path + "/c/0");
  REQUIRE((chunk.size() == static_cast<size_t>(4 * 4)));
  const std::vector<uint32_t> expected = {0x61U, 0xE9U, 0x65E5U, 0x1F600U};
  for (size_t index = 0; index < expected.size(); index++) {
    INFO(index);
    REQUIRE((::hyleon::common::ReadU32(chunk, index * 4) == expected[index]));
  }
}

TEST_CASE("a zarr string that is not UTF-8 is refused", "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_bad_utf8");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy =
      session.Query("COPY (SELECT chr(0xC3)::VARCHAR AS c) TO '" + path + "' (FORMAT zarr)");
  REQUIRE((copy->HasError()));
  REQUIRE_FALSE(std::filesystem::exists(std::string(path) + "/c/0"));
}
