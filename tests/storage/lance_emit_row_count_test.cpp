#include "catch.hpp"

#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "hyleon/storage/lance_common.hpp"
namespace hyleon::storage {}
using namespace hyleon::storage;

namespace {

using duckdb::Allocator;
using duckdb::DataChunk;
using duckdb::LogicalType;
using duckdb::Value;

void InitializeChunk(DataChunk& chunk) {
  chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::BIGINT});
}

}

TEST_CASE("a row count result is a single BIGINT row", "[lance_row_count]") {
  DataChunk chunk;
  InitializeChunk(chunk);
  LanceEmitRowCount(chunk, 42);
  REQUIRE((chunk.size() == 1));
  REQUIRE((chunk.GetValue(0, 0) == Value::BIGINT(42)));
}

TEST_CASE("a zero row count result still emits one BIGINT row", "[lance_row_count]") {
  DataChunk chunk;
  InitializeChunk(chunk);
  LanceEmitRowCount(chunk, 0);
  REQUIRE((chunk.size() == 1));
  REQUIRE((chunk.GetValue(0, 0) == Value::BIGINT(0)));
}
