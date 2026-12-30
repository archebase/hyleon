#include "catch.hpp"

#include <string>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/hyleon/extension/value_row_emitter.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;

namespace {

using duckdb::DataChunk;
using duckdb::idx_t;
using duckdb::InternalException;
using duckdb::LogicalType;
using duckdb::Value;
using duckdb::vector;

void InitializeChunk(DataChunk& chunk, const vector<LogicalType>& types) {
  chunk.Initialize(duckdb::Allocator::DefaultAllocator(), types);
}

}

TEST_CASE("EmitValueRows fills every row of the chunk and advances the cursor",
          "[value_row_emitter]") {
  DataChunk chunk;
  InitializeChunk(chunk, {LogicalType::VARCHAR, LogicalType::BIGINT});
  const vector<vector<Value>> rows = {{Value("a"), Value::BIGINT(1)},
                                      {Value("b"), Value::BIGINT(2)}};
  idx_t next = 0;
  const auto produced = EmitValueRows(chunk, rows, next, "probe");
  REQUIRE((produced == 2));
  REQUIRE((next == 2));
  REQUIRE((chunk.GetValue(0, 0) == Value("a")));
  REQUIRE((chunk.GetValue(0, 1) == Value("b")));
  REQUIRE((chunk.GetValue(1, 1) == Value::BIGINT(2)));
}

TEST_CASE("EmitValueRows stops at the row count and leaves the cursor at the end",
          "[value_row_emitter]") {
  DataChunk chunk;
  InitializeChunk(chunk, {LogicalType::BIGINT});
  vector<vector<Value>> rows;
  for (int index = 0; index < 4; index++) {
    rows.push_back({Value::BIGINT(index)});
  }
  idx_t next = 0;
  const auto first = EmitValueRows(chunk, rows, next, "probe");
  REQUIRE((first == 4));
  REQUIRE((next == 4));
  const auto second = EmitValueRows(chunk, rows, next, "probe");
  REQUIRE((second == 0));
}

TEST_CASE("RequireRowValueCount refuses a row whose width does not match the chunk columns",
          "[value_row_emitter]") {
  const vector<Value> row = {Value("a")};
  REQUIRE_NOTHROW(RequireRowValueCount(row, 1, "probe"));
  REQUIRE_THROWS_AS(RequireRowValueCount(row, 2, "probe"), InternalException);
  try {
    RequireRowValueCount(row, 2, "probe");
  } catch (const InternalException& error) {
    REQUIRE((std::string(error.what()).find("probe emitted a row of 1 values into 2 columns") !=
             std::string::npos));
  }
}
