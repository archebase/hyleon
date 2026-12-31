#include "hyleon/types/hyleon_types.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#include "catch.hpp"

#include "hyleon/extension/scalar_function_factory.hpp"

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"

using namespace hyleon::extension;

namespace hyleon::types {

using duckdb::Allocator;
using duckdb::ConstantVector;
using duckdb::count_t;
using duckdb::FlatVector;
using duckdb::InvalidInputException;
using duckdb::SelectionVector;
using duckdb::string_t;
using duckdb::StringVector;
using duckdb::VectorType;

namespace {

void InitializeIntegers(DataChunk& chunk) {
  chunk.Initialize(Allocator::DefaultAllocator(),
                   {LogicalType::INTEGER, LogicalType::BIGINT, LogicalType::VARCHAR});
  chunk.SetChildCardinality(3);
  chunk.data[0].SetValue(0, Value::INTEGER(-7));
  chunk.data[0].SetValue(1, Value::INTEGER(0));
  chunk.data[0].SetValue(2, Value(LogicalType::INTEGER));
  chunk.data[1].SetValue(0, Value::BIGINT(-9007199254740993LL));
  chunk.data[1].SetValue(1, Value::BIGINT(0));
  chunk.data[1].SetValue(2, Value(LogicalType::BIGINT));
  chunk.data[2].SetValue(0, Value("sfm"));
  chunk.data[2].SetValue(1, Value(""));
  chunk.data[2].SetValue(2, Value(LogicalType::VARCHAR));
}

void InitializeDoubles(DataChunk& chunk) {
  chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::DOUBLE, LogicalType::VARCHAR});
  chunk.SetChildCardinality(3);
  chunk.data[0].SetValue(0, Value::DOUBLE(29.97));
  chunk.data[0].SetValue(1, Value::DOUBLE(0));
  chunk.data[0].SetValue(2, Value(LogicalType::DOUBLE));
  chunk.data[1].SetValue(0, Value::DOUBLE(0.125));
  chunk.data[1].SetValue(1, Value::DOUBLE(0));
  chunk.data[1].SetValue(2, Value(LogicalType::DOUBLE));
}

void RequireSameDouble(double from_vector, double from_chunk) {
  REQUIRE((std::isnan(from_vector) == std::isnan(from_chunk)));
  if (!std::isnan(from_chunk)) {
    REQUIRE((from_vector == from_chunk));
  }
}
}

using duckdb::DataChunk;
using duckdb::idx_t;
using duckdb::LogicalType;
using duckdb::Value;
using hyleon::types::InitializeDoubles;
using hyleon::types::InitializeIntegers;
using hyleon::types::ReadBigInt;
using hyleon::types::ReadDouble;
using hyleon::types::ReadInteger;
using hyleon::types::ReadString;
using hyleon::types::RequireSameDouble;
using hyleon::types::RowIsNull;

TEST_CASE("the row entry points read the same values as the column entry points",
          "[hyleon_types]") {
  DataChunk chunk;
  InitializeIntegers(chunk);
  DataChunk doubles;
  InitializeDoubles(doubles);

  for (idx_t row = 0; row < chunk.size(); row++) {
    REQUIRE((ReadInteger(chunk.data[0], row) == ReadInteger(chunk, 0, row)));
    REQUIRE((ReadBigInt(chunk.data[1], row) == ReadBigInt(chunk, 1, row)));
    REQUIRE((ReadString(chunk.data[2], row) == ReadString(chunk, 2, row)));
    REQUIRE((RowIsNull(chunk.data[0], row) == RowIsNull(chunk, 0, row)));
  }

  for (idx_t row = 0; row < doubles.size(); row++) {
    RequireSameDouble(ReadDouble(doubles.data[0], row), ReadDouble(doubles, 0, row));
    REQUIRE((ReadString(doubles.data[1], row) == ReadString(doubles, 1, row)));
    REQUIRE((RowIsNull(doubles.data[0], row) == RowIsNull(doubles, 0, row)));
  }
}

TEST_CASE("the row entry points return the documented value for a NULL row", "[hyleon_types]") {
  DataChunk chunk;
  InitializeIntegers(chunk);
  DataChunk doubles;
  InitializeDoubles(doubles);
  const idx_t null_row = chunk.size() - 1;

  REQUIRE(RowIsNull(chunk.data[0], null_row));
  REQUIRE((ReadInteger(chunk.data[0], null_row) == 0));
  REQUIRE((ReadBigInt(chunk.data[1], null_row) == 0));
  REQUIRE((ReadDouble(doubles.data[0], 2) == 0));
  REQUIRE(ReadString(chunk.data[2], null_row).empty());
}

TEST_CASE("a row entry point reads a NULL and an empty string apart", "[hyleon_types]") {
  DataChunk chunk;
  InitializeIntegers(chunk);

  REQUIRE(RowIsNull(chunk.data[2], 2));
  REQUIRE_FALSE(RowIsNull(chunk.data[2], 1));
  REQUIRE(ReadString(chunk.data[2], 1).empty());
  REQUIRE_FALSE(ReadString(chunk.data[2], 0).empty());
}

TEST_CASE("the row entry points read every integer width and a cast column", "[hyleon_types]") {
  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::TINYINT, LogicalType::SMALLINT,
                                                   LogicalType::BIGINT, LogicalType::DOUBLE});
  chunk.SetChildCardinality(2);
  chunk.data[0].SetValue(0, Value::TINYINT(-128));
  chunk.data[0].SetValue(1, Value::TINYINT(127));
  chunk.data[1].SetValue(0, Value::SMALLINT(-32768));
  chunk.data[1].SetValue(1, Value::SMALLINT(32767));
  chunk.data[2].SetValue(0, Value::BIGINT(-1));
  chunk.data[2].SetValue(1, Value::BIGINT(std::numeric_limits<int64_t>::max()));
  chunk.data[3].SetValue(0, Value::DOUBLE(7));
  chunk.data[3].SetValue(1, Value::DOUBLE(9));

  REQUIRE((ReadInteger(chunk.data[0], 0) == -128));
  REQUIRE((ReadInteger(chunk.data[0], 1) == 127));
  REQUIRE((ReadBigInt(chunk.data[1], 0) == -32768));
  REQUIRE((ReadBigInt(chunk.data[1], 1) == 32767));
  REQUIRE((ReadBigInt(chunk.data[2], 0) == -1));
  REQUIRE((ReadBigInt(chunk.data[2], 1) == std::numeric_limits<int64_t>::max()));
  REQUIRE((ReadBigInt(chunk.data[3], 0) == 7));
  REQUIRE((ReadInteger(chunk.data[3], 1) == 9));
}

TEST_CASE("the row and column string entry points cast a non-VARCHAR column alike",
          "[hyleon_types]") {
  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::BIGINT});
  chunk.SetChildCardinality(2);
  chunk.data[0].SetValue(0, Value::BIGINT(-42));
  chunk.data[0].SetValue(1, Value::BIGINT(1000));

  for (idx_t row = 0; row < chunk.size(); row++) {
    REQUIRE((ReadString(chunk.data[0], row) == ReadString(chunk, 0, row)));
  }
}

TEST_CASE("a big integer list reads every element width through the shared dispatch",
          "[hyleon_types]") {
  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::LIST(LogicalType::TINYINT),
                                                   LogicalType::LIST(LogicalType::BIGINT)});
  chunk.SetChildCardinality(1);
  auto narrow = duckdb::Value::LIST(LogicalType::TINYINT,
                                    {Value::TINYINT(-128), Value::TINYINT(0), Value::TINYINT(127)});
  chunk.data[0].SetValue(0, narrow);
  auto wide = duckdb::Value::LIST(LogicalType::BIGINT,
                                  {Value::BIGINT(std::numeric_limits<int64_t>::min()),
                                   Value::BIGINT(std::numeric_limits<int64_t>::max())});
  chunk.data[1].SetValue(0, wide);

  const auto from_narrow = hyleon::types::ReadBigIntList(chunk, 0, 0, "narrow");
  REQUIRE((from_narrow.size() == 3));
  REQUIRE((from_narrow[0] == -128));
  REQUIRE((from_narrow[1] == 0));
  REQUIRE((from_narrow[2] == 127));

  const auto from_wide = hyleon::types::ReadBigIntList(chunk, 1, 0, "wide");
  REQUIRE((from_wide.size() == 2));
  REQUIRE((from_wide[0] == std::numeric_limits<int64_t>::min()));
  REQUIRE((from_wide[1] == std::numeric_limits<int64_t>::max()));
}

namespace hyleon::types {
namespace {

constexpr idx_t kReaderRows = 6;

const std::array<idx_t, kReaderRows> kIntegerOrder = {5, 2, 0, 4, 1, 3};
const std::array<idx_t, kReaderRows> kStringOrder = {3, 5, 0, 2, 4, 1};

const std::array<int32_t, kReaderRows> kIntegerValues = {
    std::numeric_limits<int32_t>::min(), 0, std::numeric_limits<int32_t>::max(), 7, -1, 12345};

void InitializeIntegerChunk(DataChunk& chunk) {
  chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::INTEGER});
  chunk.SetChildCardinality(kReaderRows);
  auto& vector = chunk.data[0];
  const std::span<int32_t> data(FlatVector::GetDataMutable<int32_t>(vector), kReaderRows);
  for (idx_t row = 0; row < kReaderRows; row++) {
    data[row] = kIntegerValues.at(row);
  }
  auto& validity = FlatVector::ValidityMutable(vector);
  validity.SetInvalid(2);
  validity.SetInvalid(5);
}

void InitializeStringChunk(DataChunk& chunk) {
  chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
  chunk.SetChildCardinality(kReaderRows);
  auto& vector = chunk.data[0];
  const std::span<string_t> data(FlatVector::GetDataMutable<string_t>(vector), kReaderRows);
  const std::array<std::string, kReaderRows> values = {
      "ep-0001", "", "a longer topic name", std::string("with\0nul", 8), "x", "behind the NULL"};
  for (idx_t row = 0; row < kReaderRows; row++) {
    const auto& value = values.at(row);
    data[row] = StringVector::AddStringOrBlob(vector, value.data(), value.size());
  }
  auto& validity = FlatVector::ValidityMutable(vector);
  validity.SetInvalid(2);
  validity.SetInvalid(5);
}

void RequireIntegersAlike(const Vector& vector) {
  const IntegerColumnReader reader(vector);
  for (idx_t row = 0; row < vector.size(); row++) {
    REQUIRE((reader.IsNull(row) == RowIsNull(vector, row)));
    if (!reader.IsNull(row)) {
      REQUIRE((reader.Get(row) == ReadInteger(vector, row)));
    }
  }
}

void RequireStringsAlike(const Vector& vector) {
  const StringColumnReader reader(vector);
  for (idx_t row = 0; row < vector.size(); row++) {
    REQUIRE((reader.IsNull(row) == RowIsNull(vector, row)));
    if (reader.IsNull(row)) {
      REQUIRE(reader.Get(row).empty());
    } else {
      const auto expected = ReadString(vector, row);
      REQUIRE((reader.Get(row) == std::string_view(expected)));
    }
  }
}

}

TEST_CASE("the column readers read a flat vector like the row entry points", "[hyleon_types]") {
  DataChunk integers;
  InitializeIntegerChunk(integers);
  DataChunk strings;
  InitializeStringChunk(strings);
  RequireIntegersAlike(integers.data[0]);
  RequireStringsAlike(strings.data[0]);

  const IntegerColumnReader integer_reader(integers.data[0]);
  const StringColumnReader string_reader(strings.data[0]);
  REQUIRE((integer_reader.Get(0) == std::numeric_limits<int32_t>::min()));
  REQUIRE((integer_reader.Get(3) == 7));
  REQUIRE((string_reader.Get(0) == std::string_view("ep-0001")));
  REQUIRE((string_reader.Get(1) == std::string_view("")));
}

TEST_CASE("the column readers read a constant vector like the row entry points", "[hyleon_types]") {
  DataChunk integers;
  integers.Initialize(Allocator::DefaultAllocator(), {LogicalType::INTEGER});
  integers.SetChildCardinality(kReaderRows);
  ConstantVector::Reference(integers.data[0], Value::INTEGER(-42),
                            static_cast<count_t>(kReaderRows));
  DataChunk null_integer;
  null_integer.Initialize(Allocator::DefaultAllocator(), {LogicalType::INTEGER});
  null_integer.SetChildCardinality(kReaderRows);
  ConstantVector::SetNull(null_integer.data[0], static_cast<count_t>(kReaderRows));
  DataChunk strings;
  strings.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
  strings.SetChildCardinality(kReaderRows);
  ConstantVector::Reference(strings.data[0], Value("only value"),
                            static_cast<count_t>(kReaderRows));
  DataChunk null_string;
  null_string.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
  null_string.SetChildCardinality(kReaderRows);
  ConstantVector::SetNull(null_string.data[0], static_cast<count_t>(kReaderRows));
  REQUIRE((null_integer.data[0].GetVectorType() == VectorType::CONSTANT_VECTOR));
  REQUIRE((null_string.data[0].GetVectorType() == VectorType::CONSTANT_VECTOR));

  RequireIntegersAlike(integers.data[0]);
  RequireIntegersAlike(null_integer.data[0]);
  RequireStringsAlike(strings.data[0]);
  RequireStringsAlike(null_string.data[0]);

  REQUIRE((IntegerColumnReader(integers.data[0]).Get(4) == -42));
  REQUIRE(IntegerColumnReader(null_integer.data[0]).IsNull(0));
  REQUIRE((StringColumnReader(strings.data[0]).Get(5) == std::string_view("only value")));
  REQUIRE(StringColumnReader(null_string.data[0]).IsNull(3));
}

TEST_CASE("the column readers read a dictionary vector through its selection vector",
          "[hyleon_types]") {
  DataChunk owned_integers;
  InitializeIntegerChunk(owned_integers);
  DataChunk owned_strings;
  InitializeStringChunk(owned_strings);

  SelectionVector integer_selection(kReaderRows);
  SelectionVector string_selection(kReaderRows);
  for (idx_t row = 0; row < kReaderRows; row++) {
    integer_selection.set_index(row, static_cast<sel_t>(kIntegerOrder.at(row)));
    string_selection.set_index(row, static_cast<sel_t>(kStringOrder.at(row)));
  }
  const Vector integers(owned_integers.data[0], integer_selection, kReaderRows);
  const Vector strings(owned_strings.data[0], string_selection, kReaderRows);
  REQUIRE((integers.GetVectorType() == VectorType::DICTIONARY_VECTOR));
  REQUIRE((strings.GetVectorType() == VectorType::DICTIONARY_VECTOR));

  RequireIntegersAlike(integers);
  RequireStringsAlike(strings);

  const IntegerColumnReader integer_reader(integers);
  const StringColumnReader string_reader(strings);
  REQUIRE((integer_reader.Get(0) == 12345));
  REQUIRE(integer_reader.IsNull(1));
  REQUIRE((integer_reader.Get(2) == std::numeric_limits<int32_t>::min()));
  REQUIRE((string_reader.Get(0) == std::string_view("with\0nul", 8)));
  REQUIRE(string_reader.IsNull(1));
  REQUIRE((string_reader.Get(2) == std::string_view("ep-0001")));
}

TEST_CASE("a NULL row reads as an empty string and a zero integer", "[hyleon_types]") {
  DataChunk integers;
  InitializeIntegerChunk(integers);
  DataChunk strings;
  InitializeStringChunk(strings);
  const IntegerColumnReader integer_reader(integers.data[0]);
  const StringColumnReader string_reader(strings.data[0]);

  REQUIRE(integer_reader.IsNull(5));
  REQUIRE(string_reader.IsNull(5));
  REQUIRE((RowIsNull(integers.data[0], 5)));
  REQUIRE(string_reader.Get(5).empty());
  REQUIRE_FALSE(string_reader.IsNull(1));
  REQUIRE(string_reader.Get(1).empty());
  REQUIRE_FALSE(integer_reader.IsNull(4));
  REQUIRE((integer_reader.Get(4) == -1));
}

TEST_CASE("a column reader of the wrong physical type is refused", "[hyleon_types]") {
  DataChunk integers;
  InitializeIntegerChunk(integers);
  DataChunk strings;
  InitializeStringChunk(strings);

  REQUIRE_THROWS_AS(IntegerColumnReader(strings.data[0]), InvalidInputException);
  REQUIRE_THROWS_AS(StringColumnReader(integers.data[0]), InvalidInputException);

  DataChunk bigints;
  bigints.Initialize(Allocator::DefaultAllocator(), {LogicalType::BIGINT});
  bigints.SetChildCardinality(kReaderRows);
  DataChunk doubles;
  doubles.Initialize(Allocator::DefaultAllocator(), {LogicalType::DOUBLE});
  doubles.SetChildCardinality(kReaderRows);
  REQUIRE_THROWS_AS(IntegerColumnReader(bigints.data[0]), InvalidInputException);
  REQUIRE_THROWS_AS(StringColumnReader(doubles.data[0]), InvalidInputException);
}

TEST_CASE("the scalar row helper skips a row with a NULL required argument", "[hyleon_types]") {
  DataChunk args;
  args.Initialize(Allocator::DefaultAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
  args.SetChildCardinality(3);
  args.data[0].SetValue(0, Value::BIGINT(7));
  args.data[0].SetValue(1, Value(LogicalType::BIGINT));
  args.data[0].SetValue(2, Value::BIGINT(9));
  args.data[1].SetValue(0, Value::BIGINT(1));
  args.data[1].SetValue(1, Value::BIGINT(2));
  args.data[1].SetValue(2, Value(LogicalType::BIGINT));
  REQUIRE(RowIsNull(args.data[0], 1));
  REQUIRE(RowIsNull(args.data[1], 2));

  Vector result(LogicalType::BIGINT, 3);
  vector<idx_t> visited;
  ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) { visited.push_back(row); });

  REQUIRE((visited == vector<idx_t>{0, 2}));
  REQUIRE_FALSE(RowIsNull(result, 0));
  REQUIRE(RowIsNull(result, 1));
  REQUIRE_FALSE(RowIsNull(result, 2));

  Vector strict_result(LogicalType::BIGINT, 3);
  vector<idx_t> strict_visited;
  ForEachNonNullScalarRow(args, 2, strict_result,
                          [&](idx_t row) { strict_visited.push_back(row); });

  REQUIRE((strict_visited == vector<idx_t>{0}));
  REQUIRE_FALSE(RowIsNull(strict_result, 0));
  REQUIRE(RowIsNull(strict_result, 1));
  REQUIRE(RowIsNull(strict_result, 2));
}

}

}
