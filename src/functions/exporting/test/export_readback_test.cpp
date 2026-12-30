#include "catch.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"

#include "duckdb/hyleon/functions/exporting/export_copy.hpp"
#include "duckdb/hyleon/functions/exporting/export_query.hpp"
#include "duckdb/hyleon/functions/exporting/export_vectors.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::exporting {}
using namespace duckdb::hyleon::functions::exporting;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::testing;

namespace {

using duckdb::idx_t;
using duckdb::LogicalType;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::ScratchPath;

void RequireLabelChunks(std::string_view label) {
  REQUIRE((label.size() == static_cast<size_t>(4 * 2 * 4)));
  const std::array<uint32_t, 8> expected = {
      static_cast<uint32_t>('a'), static_cast<uint32_t>('b'), 0, 0, 0, 0, 0xE9U, 0};
  for (size_t index = 0; index < expected.size(); index++) {
    INFO(index);
    REQUIRE((::hyleon::common::bytes::ReadU32(label, index * 4) == expected.at(index)));
  }
}

void RequireStateChunks(std::string_view state) {
  REQUIRE((state.size() == static_cast<size_t>(4 * 2) * sizeof(double)));
  const std::array<double, 8> expected = {1.0, 2.0, 0.0, 0.0, 0.0, 0.0, 3.0, 4.0};
  for (size_t index = 0; index < expected.size(); index++) {
    INFO(index);
    REQUIRE(
        (::hyleon::common::bytes::ReadF64(state, index * sizeof(double)) == expected.at(index)));
  }
}

void RequireMissingChunks(std::string_view missing) {
  REQUIRE((missing.size() == static_cast<size_t>(4) * sizeof(int64_t)));
  const std::array<int64_t, 4> expected = {0, 7, 0, 9};
  for (size_t index = 0; index < expected.size(); index++) {
    INFO(index);
    REQUIRE((static_cast<int64_t>(::hyleon::common::bytes::ReadU64(
                 missing, index * sizeof(int64_t))) == expected.at(index)));
  }
}

}

TEST_CASE("the export scalar read keeps the value a boxed chunk read reported", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE_THROWS_AS(
      duckdb::hyleon::functions::exporting::QueryScalar(session, "SELECT * FROM no_such_table"),
      duckdb::InvalidInputException);
  REQUIRE(
      duckdb::hyleon::functions::exporting::QueryScalar(session, "SELECT 1 WHERE false").IsNull());
  REQUIRE(
      duckdb::hyleon::functions::exporting::QueryScalar(session, "SELECT NULL::DOUBLE").IsNull());
  const auto answer = duckdb::hyleon::functions::exporting::QueryScalar(session, "SELECT 42");
  REQUIRE((duckdb::BigIntValue::Get(answer.DefaultCastAs(LogicalType::BIGINT)) == 42));
  const auto text = duckdb::hyleon::functions::exporting::QueryScalar(session, "SELECT 'seven'");
  REQUIRE((duckdb::StringValue::Get(text) == "seven"));
}

TEST_CASE("an export query that fails reports what it was asked to do", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  try {
    duckdb::hyleon::functions::exporting::QueryOrThrow(
        session, "SELECT * FROM no_such_export_query", "the export could not inspect its rows");
    FAIL("the failing export query was accepted");
  } catch (const duckdb::InvalidInputException& failure) {
    const auto classified =
        ::hyleon::common::failure::HyleonClassifyExceptionMessage(failure.what());
    REQUIRE((classified.message.rfind("the export could not inspect its rows: ", 0) == 0));
    REQUIRE((classified.message.find("no_such_export_query") != std::string::npos));
    REQUIRE((classified.message.find("exception_message") == std::string::npos));
  }
  const auto result = duckdb::hyleon::functions::exporting::QueryOrThrow(
      session, "SELECT 42", "the export could not inspect its rows");
  const auto chunk = result->Fetch();
  REQUIRE((chunk != nullptr && chunk->size() == 1));
  REQUIRE((chunk->GetValue(0, 0).DefaultCastAs(LogicalType::BIGINT) == 42));
}

TEST_CASE("the export column reads list cells and their children", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto result = session.Query(
      "SELECT * FROM (VALUES ([1.0, 2.0]::DOUBLE[]), (NULL), ([]::DOUBLE[])) t(state)");
  if (result->HasError()) {
    FAIL(result->GetError());
  }
  const auto chunk = result->Fetch();
  REQUIRE((chunk->size() == 3));

  const duckdb::hyleon::functions::exporting::ExportColumn column(*chunk, 0);
  REQUIRE(column.Valid(0));
  REQUIRE_FALSE(column.Valid(1));
  REQUIRE(column.Valid(2));
  REQUIRE((column.Entry(0).length == 2));
  REQUIRE((column.Entry(1).length == 0));
  REQUIRE((column.Entry(2).length == 0));

  const auto child = column.Child();
  const auto first = child.AsDouble(column.Entry(0).offset);
  const auto second = child.AsDouble(static_cast<idx_t>(column.Entry(0).offset + 1));
  REQUIRE((first == 1.0));
  REQUIRE((second == 2.0));
}

TEST_CASE("a zarr copy reads NULL and empty lists and NULL strings", "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_null_columns");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES ('ab'::VARCHAR, [1.0, 2.0]::DOUBLE[], NULL::BIGINT), "
      "(NULL::VARCHAR, NULL, 7::BIGINT), ('', NULL, NULL::BIGINT), "
      "('\xc3\xa9'::VARCHAR, [3.0, 4.0]::DOUBLE[], 9::BIGINT)) "
      "t(label, state, missing)) TO '" +
      path + "' (FORMAT zarr)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  RequireLabelChunks(ReadFile(path + "/label/0"));
  RequireStateChunks(ReadFile(path + "/state/0.0"));
  RequireMissingChunks(ReadFile(path + "/missing/0"));
}

TEST_CASE("the export profile keeps its row and element statistics", "[export_zarr]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto source = session.Query(
      "SELECT * FROM (VALUES (1.0::DOUBLE, [1.0, 2.0]::DOUBLE[]), "
      "(2.0::DOUBLE, [1.0, 2.0]::DOUBLE[]), (3.0::DOUBLE, [1.0, 2.0]::DOUBLE[]), "
      "(4.0::DOUBLE, [1.0, 2.0]::DOUBLE[])) t(temperature, state) ORDER BY temperature");
  if (source->HasError()) {
    FAIL(source->GetError());
  }

  const duckdb::vector<duckdb::Identifier> names{duckdb::Identifier("temperature"),
                                                 duckdb::Identifier("state")};
  const duckdb::vector<LogicalType> types{LogicalType::DOUBLE,
                                          LogicalType::LIST(LogicalType::DOUBLE)};
  duckdb::hyleon::functions::exporting::ExportRowBuffer rows;
  rows.Open(*session.context, names, types);
  while (true) {
    auto chunk = source->Fetch();
    if (!chunk || chunk->size() == 0) {
      break;
    }
    rows.Append(*chunk);
  }
  rows.Finish();

  const auto profile = duckdb::hyleon::functions::exporting::ProfileExport(rows, types);
  REQUIRE((profile[0].rows == 4));
  REQUIRE((profile[0].value.count == 4));
  REQUIRE((profile[0].value.mins.size() == 1));
  REQUIRE((profile[0].value.mins[0] == 1.0));
  REQUIRE((profile[0].value.maxes[0] == 4.0));
  REQUIRE((profile[0].value.means[0] == 2.5));

  REQUIRE((profile[1].rows == 4));
  REQUIRE((profile[1].value.count == 4));
  REQUIRE((profile[1].elements.size() == 2));
  REQUIRE((profile[1].elements[0].means[0] == 1.0));
  REQUIRE((profile[1].elements[1].means[0] == 2.0));
  REQUIRE((profile[1].elements[0].count == 4));
}

TEST_CASE("a zarr copy with a NULL and an empty string keeps both as zero widths",
          "[export_zarr]") {
  const ScratchPath path("/tmp/hyleon_export_zarr_null_string");
  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT CASE WHEN i = 0 THEN 'ab' WHEN i = 2 THEN '' ELSE NULL END AS value "
      "FROM range(0, 4) t(i)) TO '" +
      path + "' (FORMAT zarr)");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
  const auto value = ReadFile(path + "/value/0");
  REQUIRE((value.size() == static_cast<size_t>(4 * 2 * 4)));
  REQUIRE((::hyleon::common::bytes::ReadU32(value, 0) == static_cast<uint32_t>('a')));
  REQUIRE((::hyleon::common::bytes::ReadU32(value, 4) == static_cast<uint32_t>('b')));
  for (size_t index = 2; index < 8; index++) {
    REQUIRE((::hyleon::common::bytes::ReadU32(value, index * 4) == 0));
  }
}
