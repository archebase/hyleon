#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include "duckdb/common/common.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"

namespace duckdb {
class DataChunk;
class Vector;
}

namespace hyleon::types {

using duckdb::DataChunk;
using duckdb::idx_t;
using duckdb::list_entry_t;
using duckdb::LogicalType;
using duckdb::LogicalTypeId;
using duckdb::UnifiedVectorFormat;
using duckdb::Value;
using duckdb::vector;
using duckdb::Vector;
using std::string;

inline constexpr const char* kMono16Encoding = "mono16";

struct AggregateField {
  const char* name;
  LogicalTypeId type;
};

struct ImageValue {
  int32_t width = 0;
  int32_t height = 0;
  int32_t step = 0;
  string encoding;
  bool is_bigendian = false;
  string data;
  std::span<const char> payload;

  [[nodiscard]] bool BorrowsPayload() const;
};

struct CameraInfoValue {
  int32_t width = 0;
  int32_t height = 0;
  string distortion_model;
  vector<double> k;
  vector<double> r;
  vector<double> p;
  vector<double> d;
};

struct PoseValue {
  int64_t t_ns = 0;
  std::array<double, 3> position = {0, 0, 0};
  std::array<double, 4> orientation = {0, 0, 0, 1};
};

LogicalType ImageType();
LogicalType CameraInfoType();
LogicalType PoseType();

Value MakeImage(const ImageValue& image);
Value MakeCameraInfo(const CameraInfoValue& info);
Value MakePose(const PoseValue& pose);

ImageValue ReadImage(const Value& value);
CameraInfoValue ReadCameraInfo(const Value& value);
PoseValue ReadPose(const Value& value);

ImageValue ReadImage(const DataChunk& chunk, idx_t column, idx_t row);
CameraInfoValue ReadCameraInfo(const DataChunk& chunk, idx_t column, idx_t row);
PoseValue ReadPose(const DataChunk& chunk, idx_t column, idx_t row);

void WriteImage(Vector& result, idx_t row, const ImageValue& image);

void SetRowNull(Vector& result, idx_t row);

bool RowIsNull(const Vector& vector, idx_t row);
bool RowIsNull(const DataChunk& chunk, idx_t column, idx_t row);

int32_t ReadInteger(const DataChunk& chunk, idx_t column, idx_t row);
int64_t ReadBigInt(const DataChunk& chunk, idx_t column, idx_t row);
double ReadDouble(const DataChunk& chunk, idx_t column, idx_t row);
string ReadString(const DataChunk& chunk, idx_t column, idx_t row);
string ReadBlob(const DataChunk& chunk, idx_t column, idx_t row, const char* name);

int32_t ReadInteger(const Vector& vector, idx_t row);
int64_t ReadBigInt(const Vector& vector, idx_t row);
double ReadDouble(const Vector& vector, idx_t row);
string ReadString(const Vector& vector, idx_t row);

int64_t ReadOptionalInteger(const DataChunk& chunk, idx_t column, idx_t row, int64_t fallback);
string ReadOptionalString(const DataChunk& chunk, idx_t column, idx_t row, const char* fallback);

vector<double> ReadDoubleList(const Vector& vector, idx_t row, const char* name);
vector<int64_t> ReadBigIntList(const DataChunk& chunk, idx_t column, idx_t row, const char* name);

class ColumnReader {
public:
  explicit ColumnReader(const Vector& vector);

  [[nodiscard]] bool IsNull(idx_t row) const;

protected:
  [[nodiscard]] idx_t Index(idx_t row) const;

  UnifiedVectorFormat format_;
  idx_t rows_ = 0;
};

class DoubleColumnReader final : public ColumnReader {
public:
  explicit DoubleColumnReader(const Vector& vector);

  [[nodiscard]] double Get(idx_t row) const;
};

class IntegerColumnReader final : public ColumnReader {
public:
  explicit IntegerColumnReader(const Vector& vector);

  [[nodiscard]] int32_t Get(idx_t row) const;
};

class BigIntColumnReader final : public ColumnReader {
public:
  explicit BigIntColumnReader(const Vector& vector);

  [[nodiscard]] int64_t Get(idx_t row) const;
};

class StringColumnReader final : public ColumnReader {
public:
  explicit StringColumnReader(const Vector& vector);

  [[nodiscard]] std::string_view Get(idx_t row) const;
};

class BooleanColumnReader final : public ColumnReader {
public:
  explicit BooleanColumnReader(const Vector& vector);

  [[nodiscard]] bool Get(idx_t row) const;
};

class DoubleListColumnReader final : public ColumnReader {
public:
  DoubleListColumnReader(const Vector& vector, const char* name, double null_value);

  [[nodiscard]] std::span<const double> Get(idx_t row);

private:
  const char* name_;
  double null_value_;
  UnifiedVectorFormat child_format_;
  idx_t child_count_ = 0;
  std::span<const double> values_span_;
  std::span<const list_entry_t> entries_span_;
  vector<double> buffer_;
};

void RequireNotNull(bool is_null, const char* what);
void RequireDoubleCount(size_t actual, size_t expected, const char* what);
void ReadFixedDoubles(const vector<double>& values, std::span<double> target, const char* what);

void WriteBlob(Vector& result, idx_t row, const char* data, idx_t size);

idx_t WriteStructListRow(Vector& result, idx_t row);
void WriteStructListTail(Vector& result, idx_t row, idx_t offset, idx_t count);

Value BlobValue(const char* data, idx_t size);
Value BlobValue(const string& bytes);

idx_t BytesPerPixel(const char* encoding);
idx_t BytesPerPixel(const string& encoding);

const char* ImageBytes(const ImageValue& image);
idx_t ImageByteCount(const ImageValue& image);

struct ImageRowGeometry {
  idx_t row_bytes = 0;
  idx_t step = 0;
  idx_t height = 0;
  idx_t payload_bytes = 0;

  [[nodiscard]] bool IsPaddingFree() const;
  [[nodiscard]] idx_t PackedBytes() const;
};

ImageRowGeometry ImageRows(int32_t width, int32_t height, int32_t step, idx_t bytes_per_pixel,
                           idx_t payload_bytes, const string& what);
ImageRowGeometry ImageRows(const ImageValue& image, const char* what);
ImageRowGeometry ImageRows(const ImageValue& image);

void RequirePositiveImageShape(int32_t width, int32_t height, const char* what);

void RequireImageRowStepCovers(uint64_t step, uint64_t row_bytes, const string& what);

void RequireImageRowsFitPayload(uint64_t payload_bytes, uint64_t rows_bytes, const string& what);

void RequireImageStepFits32Bits(uint64_t step, const string& what);

string ImagePlane(const ImageValue& image);
idx_t ImagePlaneBytes(const ImageValue& image);

class Mono16View {
public:
  explicit Mono16View(const ImageValue& image);

  [[nodiscard]] idx_t Width() const;
  [[nodiscard]] idx_t Height() const;
  [[nodiscard]] idx_t Count() const;
  [[nodiscard]] uint16_t Sample(idx_t index) const;
  [[nodiscard]] uint16_t Sample(int32_t row, int32_t column) const;

private:
  [[nodiscard]] const char* Bytes() const;

  const char* pixels_ = nullptr;
  string normalized_;
  idx_t width_ = 0;
  idx_t height_ = 0;
  idx_t plane_bytes_ = 0;
};

}
