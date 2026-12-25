#include "physical_ai_types.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector/unified_vector_format.hpp"
#include "little_endian.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <utility>

namespace duckdb::physical_ai {

namespace {

const vector<Value>& Fields(const Value& value, const char* type_name, idx_t expected) {
  RequireNotNull(value.IsNull(), type_name);
  if (value.type().id() != LogicalTypeId::STRUCT) {
    throw InvalidInputException("%s must be a STRUCT value", type_name);
  }
  const auto& children = StructValue::GetChildren(value);
  if (children.size() != expected) {
    throw InvalidInputException("%s carries %llu fields, %llu expected", type_name, children.size(),
                                expected);
  }
  return children;
}

vector<Value> ListOf(const vector<double>& values) {
  vector<Value> children;
  children.reserve(values.size());
  for (const auto value : values) {
    children.push_back(Value::DOUBLE(value));
  }
  return children;
}

vector<Value> ListOf(const double* values, idx_t count) {
  vector<Value> children;
  children.reserve(count);
  const std::span<const double> samples(values, count);
  for (idx_t index = 0; index < count; index++) {
    children.push_back(Value::DOUBLE(samples[index]));
  }
  return children;
}

vector<double> DoublesOf(const Value& value, const char* field) {
  RequireNotNull(value.IsNull(), field);
  if (value.type().id() != LogicalTypeId::LIST) {
    throw InvalidInputException("%s must be a list of doubles", field);
  }
  vector<double> result;
  for (const auto& child : ListValue::GetChildren(value)) {
    result.push_back(DoubleValue::Get(child));
  }
  return result;
}

template <class T>
std::span<const T> Values(const UnifiedVectorFormat& format, idx_t count) {
  return {UnifiedVectorFormat::GetData<T>(format), static_cast<size_t>(count)};
}

template <class T>
std::span<T> MutableValues(Vector& vector, idx_t count) {
  return {FlatVector::GetDataMutable<T>(vector), static_cast<size_t>(count)};
}

template <class T>
T NumberOf(const Vector& vector, idx_t row, bool& is_null) {
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  is_null = !format.validity.RowIsValid(index);
  if (is_null) {
    return T();
  }
  return Values<T>(format, vector.size())[index];
}

bool BoolOf(const Vector& vector, idx_t row, bool& is_null) {
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  is_null = !format.validity.RowIsValid(index);
  if (is_null) {
    return false;
  }
  return BooleanValue::Get(vector.GetValue(index));
}

string StringOf(const Vector& vector, idx_t row, bool& is_null) {
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  is_null = !format.validity.RowIsValid(index);
  if (is_null) {
    return {};
  }
  const auto& value = Values<string_t>(format, vector.size())[index];
  if (value.GetSize() == 0) {
    return {};
  }
  return {value.GetData(), value.GetSize()};
}

vector<double> ReadListEntries(const Vector& list_vector, idx_t row, const char* field,
                               double null_value) {
  DoubleListColumnReader reader(list_vector, field, null_value);
  const auto values = reader.Get(row);
  return {values.begin(), values.end()};
}

vector<double> DoublesOf(const Vector& list_vector, idx_t row, const char* field) {
  return ReadListEntries(list_vector, row, field, 0.0);
}

const vector<Vector>& StructFields(const Vector& vector, const char* type_name, idx_t expected) {
  if (vector.GetType().id() != LogicalTypeId::STRUCT) {
    throw InvalidInputException("%s must be a STRUCT value", type_name);
  }
  const auto& fields = StructVector::GetEntries(vector);
  if (fields.size() != expected) {
    throw InvalidInputException("%s carries %llu fields, %llu expected", type_name, fields.size(),
                                expected);
  }
  return fields;
}

bool CarriesFields(const vector<Vector>& fields, std::span<const PhysicalType> required) {
  if (fields.size() != required.size()) {
    return false;
  }
  for (idx_t field = 0; field < fields.size(); field++) {
    if (fields[field].GetType().InternalType() != required[field]) {
      return false;
    }
  }
  return true;
}

bool IsInteger(PhysicalType type) {
  return type == PhysicalType::INT8 || type == PhysicalType::INT16 || type == PhysicalType::INT32 ||
         type == PhysicalType::INT64;
}

int64_t IntegerAt(const Vector& vector, const UnifiedVectorFormat& format, idx_t index,
                  const char* name) {
  switch (vector.GetType().InternalType()) {
    case PhysicalType::INT8:
      return Values<int8_t>(format, vector.size())[index];
    case PhysicalType::INT16:
      return Values<int16_t>(format, vector.size())[index];
    case PhysicalType::INT32:
      return Values<int32_t>(format, vector.size())[index];
    case PhysicalType::INT64:
      return Values<int64_t>(format, vector.size())[index];
    default:
      throw InvalidInputException("%s must be a list of big integers", name);
  }
}

int64_t IntegerOf(const Vector& vector, idx_t row) {
  if (!IsInteger(vector.GetType().InternalType())) {
    return BigIntValue::Get(vector.GetValue(row).DefaultCastAs(LogicalType::BIGINT));
  }
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  if (!format.validity.RowIsValid(index)) {
    return 0;
  }
  return IntegerAt(vector, format, index, "the column");
}

}

LogicalType ImageType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("width", LogicalType::INTEGER);
  fields.emplace_back("height", LogicalType::INTEGER);
  fields.emplace_back("step", LogicalType::INTEGER);
  fields.emplace_back("encoding", LogicalType::VARCHAR);
  fields.emplace_back("is_bigendian", LogicalType::BOOLEAN);
  fields.emplace_back("data", LogicalType::BLOB);
  return LogicalType::STRUCT(std::move(fields));
}

LogicalType CameraInfoType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("width", LogicalType::INTEGER);
  fields.emplace_back("height", LogicalType::INTEGER);
  fields.emplace_back("distortion_model", LogicalType::VARCHAR);
  fields.emplace_back("k", LogicalType::LIST(LogicalType::DOUBLE));
  fields.emplace_back("r", LogicalType::LIST(LogicalType::DOUBLE));
  fields.emplace_back("p", LogicalType::LIST(LogicalType::DOUBLE));
  fields.emplace_back("d", LogicalType::LIST(LogicalType::DOUBLE));
  return LogicalType::STRUCT(std::move(fields));
}

LogicalType PoseType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("t_ns", LogicalType::TIMESTAMP_NS);
  fields.emplace_back("position", LogicalType::LIST(LogicalType::DOUBLE));
  fields.emplace_back("orientation", LogicalType::LIST(LogicalType::DOUBLE));
  return LogicalType::STRUCT(std::move(fields));
}

Value MakeImage(const ImageValue& image) {
  child_list_t<Value> children;
  children.emplace_back("width", Value::INTEGER(image.width));
  children.emplace_back("height", Value::INTEGER(image.height));
  children.emplace_back("step", Value::INTEGER(image.step));
  children.emplace_back("encoding", Value(image.encoding));
  children.emplace_back("is_bigendian", Value::BOOLEAN(image.is_bigendian));
  children.emplace_back("data", BlobValue(ImageBytes(image), ImageByteCount(image)));
  return Value::STRUCT(std::move(children));
}

Value MakeCameraInfo(const CameraInfoValue& info) {
  child_list_t<Value> children;
  children.emplace_back("width", Value::INTEGER(info.width));
  children.emplace_back("height", Value::INTEGER(info.height));
  children.emplace_back("distortion_model", Value(info.distortion_model));
  children.emplace_back("k", Value::LIST(LogicalType::DOUBLE, ListOf(info.k)));
  children.emplace_back("r", Value::LIST(LogicalType::DOUBLE, ListOf(info.r)));
  children.emplace_back("p", Value::LIST(LogicalType::DOUBLE, ListOf(info.p)));
  children.emplace_back("d", Value::LIST(LogicalType::DOUBLE, ListOf(info.d)));
  return Value::STRUCT(std::move(children));
}

Value MakePose(const PoseValue& pose) {
  child_list_t<Value> children;
  children.emplace_back("t_ns", Value::TIMESTAMPNS(timestamp_ns_t(pose.t_ns)));
  children.emplace_back("position",
                        Value::LIST(LogicalType::DOUBLE, ListOf(pose.position.data(), 3)));
  children.emplace_back("orientation",
                        Value::LIST(LogicalType::DOUBLE, ListOf(pose.orientation.data(), 4)));
  return Value::STRUCT(std::move(children));
}

ImageValue ReadImage(const Value& value) {
  const auto& fields = Fields(value, "IMAGE", 6);
  ImageValue image;
  image.width = fields[0].GetValue<int32_t>();
  image.height = fields[1].GetValue<int32_t>();
  image.step = fields[2].GetValue<int32_t>();
  image.encoding = StringValue::Get(fields[3]);
  image.is_bigendian = fields[4].GetValue<bool>();
  image.data = StringValue::Get(fields[5]);
  return image;
}

CameraInfoValue ReadCameraInfo(const Value& value) {
  const auto& fields = Fields(value, "CAMERA_INFO", 7);
  CameraInfoValue info;
  info.width = IntegerValue::Get(fields[0]);
  info.height = IntegerValue::Get(fields[1]);
  info.distortion_model = StringValue::Get(fields[2]);
  info.k = DoublesOf(fields[3], "k");
  info.r = DoublesOf(fields[4], "r");
  info.p = DoublesOf(fields[5], "p");
  info.d = DoublesOf(fields[6], "d");
  return info;
}

PoseValue ReadPose(const Value& value) {
  const auto& fields = Fields(value, "POSE", 3);
  PoseValue pose;
  pose.t_ns = Timestamp::GetEpochNanoSeconds(fields[0].GetValue<timestamp_ns_t>());
  ReadFixedDoubles(DoublesOf(fields[1], "position"), pose.position, "position");
  ReadFixedDoubles(DoublesOf(fields[2], "orientation"), pose.orientation, "orientation");
  return pose;
}

const char* StoredImageBytes(const Vector& field, idx_t row, idx_t& size, bool& is_null) {
  UnifiedVectorFormat format;
  field.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  is_null = !format.validity.RowIsValid(index);
  if (is_null) {
    size = 0;
    return "";
  }
  const auto& blob = Values<string_t>(format, field.size())[index];
  size = blob.GetSize();
  return blob.GetData();
}

ImageValue ReadImage(const DataChunk& chunk, idx_t column, idx_t row) {
  const auto& vector = chunk.data[column];
  const auto& fields = StructFields(vector, "IMAGE", 6);
  RequireNotNull(RowIsNull(vector, row), "IMAGE");
  const std::array<PhysicalType, 6> required = {PhysicalType::INT32, PhysicalType::INT32,
                                                PhysicalType::INT32, PhysicalType::VARCHAR,
                                                PhysicalType::BOOL,  PhysicalType::VARCHAR};
  if (!CarriesFields(fields, required)) {
    return ReadImage(vector.GetValue(row));
  }
  bool is_null = false;
  ImageValue image;
  image.width = NumberOf<int32_t>(fields[0], row, is_null);
  bool any_null = is_null;
  image.height = NumberOf<int32_t>(fields[1], row, is_null);
  any_null = any_null || is_null;
  image.step = NumberOf<int32_t>(fields[2], row, is_null);
  any_null = any_null || is_null;
  image.encoding = StringOf(fields[3], row, is_null);
  any_null = any_null || is_null;
  image.is_bigendian = BoolOf(fields[4], row, is_null);
  any_null = any_null || is_null;
  idx_t size = 0;
  const auto* data = StoredImageBytes(fields[5], row, size, is_null);
  any_null = any_null || is_null;
  if (any_null) {
    return ReadImage(vector.GetValue(row));
  }
  image.payload = std::span<const char>(data, size);
  return image;
}

CameraInfoValue ReadCameraInfo(const DataChunk& chunk, idx_t column, idx_t row) {
  const auto& vector = chunk.data[column];
  const auto& fields = StructFields(vector, "CAMERA_INFO", 7);
  RequireNotNull(RowIsNull(vector, row), "CAMERA_INFO");
  const std::array<PhysicalType, 7> required = {
      PhysicalType::INT32, PhysicalType::INT32, PhysicalType::VARCHAR, PhysicalType::LIST,
      PhysicalType::LIST,  PhysicalType::LIST,  PhysicalType::LIST};
  if (!CarriesFields(fields, required)) {
    return ReadCameraInfo(vector.GetValue(row));
  }
  bool is_null = false;
  CameraInfoValue info;
  info.width = NumberOf<int32_t>(fields[0], row, is_null);
  bool any_null = is_null;
  info.height = NumberOf<int32_t>(fields[1], row, is_null);
  any_null = any_null || is_null;
  info.distortion_model = StringOf(fields[2], row, is_null);
  any_null = any_null || is_null;
  if (any_null) {
    return ReadCameraInfo(vector.GetValue(row));
  }
  info.k = DoublesOf(fields[3], row, "k");
  info.r = DoublesOf(fields[4], row, "r");
  info.p = DoublesOf(fields[5], row, "p");
  info.d = DoublesOf(fields[6], row, "d");
  return info;
}

PoseValue ReadPose(const DataChunk& chunk, idx_t column, idx_t row) {
  const auto& vector = chunk.data[column];
  const auto& fields = StructFields(vector, "POSE", 3);
  RequireNotNull(RowIsNull(vector, row), "POSE");
  const std::array<PhysicalType, 3> required = {PhysicalType::INT64, PhysicalType::LIST,
                                                PhysicalType::LIST};
  if (!CarriesFields(fields, required)) {
    return ReadPose(vector.GetValue(row));
  }
  bool is_null = false;
  PoseValue pose;
  pose.t_ns = NumberOf<int64_t>(fields[0], row, is_null);
  if (is_null) {
    return ReadPose(vector.GetValue(row));
  }
  auto position = DoublesOf(fields[1], row, "position");
  auto orientation = DoublesOf(fields[2], row, "orientation");
  ReadFixedDoubles(position, pose.position, "position");
  ReadFixedDoubles(orientation, pose.orientation, "orientation");
  return pose;
}

void WriteImage(Vector& result, idx_t row, const ImageValue& image) {
  auto& fields = StructVector::GetEntries(result);
  const auto count = row + 1;
  FlatVector::ValidityMutable(result).SetValid(row);
  MutableValues<int32_t>(fields[0], count)[row] = image.width;
  MutableValues<int32_t>(fields[1], count)[row] = image.height;
  MutableValues<int32_t>(fields[2], count)[row] = image.step;
  MutableValues<string_t>(fields[3], count)[row] =
      StringVector::AddString(fields[3], image.encoding);
  MutableValues<bool>(fields[4], count)[row] = image.is_bigendian;
  MutableValues<string_t>(fields[5], count)[row] =
      StringVector::AddStringOrBlob(fields[5], ImageBytes(image), ImageByteCount(image));
}

void SetRowNull(Vector& result, idx_t row) {
  FlatVector::SetNull(result, row, true);
  if (result.GetType().id() == LogicalTypeId::LIST) {
    std::span<list_entry_t>(FlatVector::GetDataMutable<list_entry_t>(result), row + 1)[row] = {0,
                                                                                               0};
    return;
  }
  if (result.GetType().id() != LogicalTypeId::STRUCT) {
    return;
  }
  for (auto& field : StructVector::GetEntries(result)) {
    SetRowNull(field, row);
  }
}

bool RowIsNull(const Vector& vector, idx_t row) {
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  return !format.validity.RowIsValid(format.sel->get_index(row));
}

bool RowIsNull(const DataChunk& chunk, idx_t column, idx_t row) {
  return RowIsNull(chunk.data[column], row);
}

int32_t ReadInteger(const DataChunk& chunk, idx_t column, idx_t row) {
  return ReadInteger(chunk.data[column], row);
}

int64_t ReadBigInt(const DataChunk& chunk, idx_t column, idx_t row) {
  return ReadBigInt(chunk.data[column], row);
}

double ReadDouble(const DataChunk& chunk, idx_t column, idx_t row) {
  return ReadDouble(chunk.data[column], row);
}

string ReadString(const DataChunk& chunk, idx_t column, idx_t row) {
  return ReadString(chunk.data[column], row);
}

int32_t ReadInteger(const Vector& vector, idx_t row) {
  return static_cast<int32_t>(IntegerOf(vector, row));
}

int64_t ReadBigInt(const Vector& vector, idx_t row) {
  return IntegerOf(vector, row);
}

double ReadDouble(const Vector& vector, idx_t row) {
  if (vector.GetType().InternalType() != PhysicalType::DOUBLE) {
    return DoubleValue::Get(vector.GetValue(row).DefaultCastAs(LogicalType::DOUBLE));
  }
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  if (!format.validity.RowIsValid(index)) {
    return 0;
  }
  return Values<double>(format, vector.size())[index];
}

string ReadString(const Vector& vector, idx_t row) {
  if (vector.GetType().InternalType() != PhysicalType::VARCHAR) {
    return StringValue::Get(vector.GetValue(row).DefaultCastAs(LogicalType::VARCHAR));
  }
  bool is_null = false;
  return StringOf(vector, row, is_null);
}

string ReadBlob(const DataChunk& chunk, idx_t column, idx_t row, const char* name) {
  const auto& vector = chunk.data[column];
  RequireNotNull(RowIsNull(vector, row), name);
  if (vector.GetType().id() != LogicalTypeId::BLOB) {
    throw InvalidInputException("%s must be a BLOB", name);
  }
  UnifiedVectorFormat format;
  vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  const auto& value = Values<string_t>(format, vector.size())[index];
  return {value.GetData(), value.GetSize()};
}

int64_t ReadOptionalInteger(const DataChunk& chunk, idx_t column, idx_t row, int64_t fallback) {
  if (chunk.ColumnCount() <= column || RowIsNull(chunk, column, row)) {
    return fallback;
  }
  return ReadBigInt(chunk, column, row);
}

string ReadOptionalString(const DataChunk& chunk, idx_t column, idx_t row, const char* fallback) {
  if (chunk.ColumnCount() <= column || RowIsNull(chunk, column, row)) {
    return fallback;
  }
  return ReadString(chunk, column, row);
}

vector<double> ReadDoubleList(const Vector& vector, idx_t row, const char* name) {
  return ReadListEntries(vector, row, name, std::numeric_limits<double>::quiet_NaN());
}

namespace {

template <class T>
std::span<const T> SpreadValues(const UnifiedVectorFormat& format, idx_t count) {
  return Values<T>(format, count);
}

void RequirePhysicalType(const Vector& vector, PhysicalType type, const char* expected) {
  if (vector.GetType().InternalType() != type) {
    throw InvalidInputException("a %s column is required, %s given", expected,
                                vector.GetType().ToString());
  }
}

}

ColumnReader::ColumnReader(const Vector& vector) : rows_(vector.size()) {
  vector.ToUnifiedFormat(format_);
}

bool ColumnReader::IsNull(idx_t row) const {
  return !format_.validity.RowIsValid(Index(row));
}

idx_t ColumnReader::Index(idx_t row) const {
  return format_.sel->get_index(row);
}

DoubleColumnReader::DoubleColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::DOUBLE, "DOUBLE");
}

double DoubleColumnReader::Get(idx_t row) const {
  return SpreadValues<double>(format_, rows_)[Index(row)];
}

IntegerColumnReader::IntegerColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::INT32, "INTEGER");
}

int32_t IntegerColumnReader::Get(idx_t row) const {
  return SpreadValues<int32_t>(format_, rows_)[Index(row)];
}

BigIntColumnReader::BigIntColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::INT64, "BIGINT");
}

int64_t BigIntColumnReader::Get(idx_t row) const {
  return SpreadValues<int64_t>(format_, rows_)[Index(row)];
}

StringColumnReader::StringColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::VARCHAR, "VARCHAR");
}

std::string_view StringColumnReader::Get(idx_t row) const {
  if (IsNull(row)) {
    return {};
  }
  const auto& value = SpreadValues<string_t>(format_, rows_)[Index(row)];
  return {value.GetData(), value.GetSize()};
}

BooleanColumnReader::BooleanColumnReader(const Vector& vector) : ColumnReader(vector) {
  RequirePhysicalType(vector, PhysicalType::BOOL, "BOOLEAN");
}

bool BooleanColumnReader::Get(idx_t row) const {
  return SpreadValues<bool>(format_, rows_)[Index(row)];
}

DoubleListColumnReader::DoubleListColumnReader(const Vector& vector, const char* name,
                                               double null_value)
    : ColumnReader(vector), name_(name), null_value_(null_value) {
  if (vector.GetType().id() != LogicalTypeId::LIST ||
      ListType::GetChildType(vector.GetType()).InternalType() != PhysicalType::DOUBLE) {
    throw InvalidInputException("%s must be a list of doubles", name_);
  }
  const auto& child = ListVector::GetChild(vector);
  child.ToUnifiedFormat(child_format_);
  child_count_ = child.size();
  values_span_ = SpreadValues<double>(child_format_, child_count_);
  entries_span_ = SpreadValues<list_entry_t>(format_, rows_);
}

std::span<const double> DoubleListColumnReader::Get(idx_t row) {
  RequireNotNull(IsNull(row), name_);
  const auto entry = entries_span_[Index(row)];
  buffer_.resize(static_cast<size_t>(entry.length));
  for (idx_t offset = 0; offset < entry.length; offset++) {
    const auto child_index = child_format_.sel->get_index(entry.offset + offset);
    buffer_[offset] =
        child_format_.validity.RowIsValid(child_index) ? values_span_[child_index] : null_value_;
  }
  return buffer_;
}

vector<int64_t> ReadBigIntList(const DataChunk& chunk, idx_t column, idx_t row, const char* name) {
  const auto& list_vector = chunk.data[column];
  if (list_vector.GetType().id() != LogicalTypeId::LIST) {
    throw InvalidInputException("%s must be a list of big integers", name);
  }
  UnifiedVectorFormat format;
  list_vector.ToUnifiedFormat(format);
  const auto index = format.sel->get_index(row);
  RequireNotNull(!format.validity.RowIsValid(index), name);
  const auto entry = Values<list_entry_t>(format, list_vector.size())[index];
  const auto& child = ListVector::GetChild(list_vector);
  UnifiedVectorFormat child_format;
  child.ToUnifiedFormat(child_format);
  vector<int64_t> result;
  result.reserve(static_cast<size_t>(entry.length));
  for (idx_t offset = 0; offset < entry.length; offset++) {
    const auto child_index = child_format.sel->get_index(entry.offset + offset);
    if (!child_format.validity.RowIsValid(child_index)) {
      throw InvalidInputException("%s must not contain NULL values", name);
    }
    result.push_back(IntegerAt(child, child_format, child_index, name));
  }
  return result;
}

void WriteBlob(Vector& result, idx_t row, const char* data, idx_t size) {
  const auto* bytes = data != nullptr ? data : "";
  MutableValues<string_t>(result, row + 1)[row] =
      StringVector::AddStringOrBlob(result, bytes, size);
}

idx_t WriteStructListRow(Vector& result, idx_t row) {
  const auto offset = ListVector::GetListSize(result);
  ListVector::Reserve(result, offset + 1);
  FlatVector::ValidityMutable(result).SetValid(row);
  auto& entries = StructVector::GetEntries(ListVector::GetChildMutable(result));
  for (auto& entry : entries) {
    if (entry.size() > offset) {
      FlatVector::ValidityMutable(entry).SetValid(offset);
    }
  }
  return offset;
}

void WriteStructListTail(Vector& result, idx_t row, idx_t offset, idx_t count) {
  ListVector::SetListSize(result, offset + count);
  std::span<list_entry_t>(FlatVector::GetDataMutable<list_entry_t>(result), row + 1)[row] = {offset,
                                                                                             count};
}

Value BlobValue(const char* data, idx_t size) {
  const auto* bytes = data != nullptr ? data : "";
  return Value::BLOB(const_data_ptr_cast(bytes), size);
}

Value BlobValue(const string& bytes) {
  return BlobValue(bytes.data(), bytes.size());
}

bool ImageValue::BorrowsPayload() const {
  return payload.data() != nullptr;
}

const char* ImageBytes(const ImageValue& image) {
  return image.BorrowsPayload() ? image.payload.data() : image.data.data();
}

idx_t ImageByteCount(const ImageValue& image) {
  return image.BorrowsPayload() ? image.payload.size() : image.data.size();
}

idx_t BytesPerPixel(const char* encoding) {
  if (strcmp(encoding, "gray8") == 0) {
    return 1;
  }
  if (strcmp(encoding, kMono16Encoding) == 0) {
    return 2;
  }
  if (strcmp(encoding, "rgb8") == 0 || strcmp(encoding, "bgr8") == 0) {
    return 3;
  }
  if (strcmp(encoding, "float32") == 0) {
    return 4;
  }
  return 0;
}

idx_t BytesPerPixel(const string& encoding) {
  return BytesPerPixel(encoding.c_str());
}

bool ImageRowGeometry::IsPaddingFree() const {
  return step == row_bytes;
}

idx_t ImageRowGeometry::PackedBytes() const {
  return row_bytes * height;
}

void RequirePositiveImageShape(int32_t width, int32_t height, const char* what) {
  if (width <= 0 || height <= 0) {
    throw InvalidInputException("%s must carry a positive width and height, got %d x %d", what,
                                width, height);
  }
}

void RequireNotNull(bool is_null, const char* what) {
  if (is_null) {
    throw InvalidInputException("%s must not be NULL", what);
  }
}

void RequireDoubleCount(size_t actual, size_t expected, const char* what) {
  if (actual != expected) {
    throw InvalidInputException("%s must carry %llu doubles, %llu given", what, expected, actual);
  }
}

void ReadFixedDoubles(const vector<double>& values, std::span<double> target, const char* what) {
  RequireDoubleCount(values.size(), target.size(), what);
  std::copy(values.begin(), values.end(), target.begin());
}

void RequireImageRowStepCovers(uint64_t step, uint64_t row_bytes, const string& what) {
  if (step < row_bytes) {
    throw InvalidInputException("%s carries a step of %llu bytes, shorter than its row of %llu",
                                what, step, row_bytes);
  }
}

void RequireImageRowsFitPayload(uint64_t payload_bytes, uint64_t rows_bytes, const string& what) {
  if (payload_bytes < rows_bytes) {
    throw InvalidInputException("%s carries %llu bytes, its rows need %llu", what, payload_bytes,
                                rows_bytes);
  }
}

void RequireImageStepFits32Bits(uint64_t step, const string& what) {
  if (step > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
    throw InvalidInputException("%s carries a step of %llu bytes, wider than a 32-bit row stride",
                                what, step);
  }
}

ImageRowGeometry ImageRows(int32_t width, int32_t height, int32_t step, idx_t bytes_per_pixel,
                           idx_t payload_bytes, const string& what) {
  RequirePositiveImageShape(width, height, what.c_str());
  ImageRowGeometry rows;
  rows.row_bytes = static_cast<idx_t>(width) * bytes_per_pixel;
  rows.step = static_cast<idx_t>(step);
  rows.height = static_cast<idx_t>(height);
  rows.payload_bytes = payload_bytes;
  RequireImageRowStepCovers(rows.step, rows.row_bytes, what);
  const auto needed = rows.step * rows.height;
  RequireImageRowsFitPayload(rows.payload_bytes, needed, what);
  return rows;
}

ImageRowGeometry ImageRows(const ImageValue& image, const char* what) {
  const auto bytes_per_pixel = BytesPerPixel(image.encoding);
  if (bytes_per_pixel == 0) {
    throw InvalidInputException("%s encoding %s is not a packed pixel plane", what, image.encoding);
  }
  return ImageRows(image.width, image.height, image.step, bytes_per_pixel, ImageByteCount(image),
                   what);
}

ImageRowGeometry ImageRows(const ImageValue& image) {
  return ImageRows(image, "IMAGE");
}

string ImagePlane(const ImageValue& image) {
  const auto rows = ImageRows(image);
  const std::span<const char> bytes(ImageBytes(image), static_cast<size_t>(rows.payload_bytes));
  string plane;
  if (rows.IsPaddingFree()) {
    plane.assign(bytes.data(), rows.PackedBytes());
  } else {
    plane.reserve(rows.PackedBytes());
    for (idx_t row = 0; row < rows.height; row++) {
      plane.append(bytes.data() + row * rows.step, rows.row_bytes);
    }
  }
  const auto bytes_per_pixel = BytesPerPixel(image.encoding);
  if (image.is_bigendian && (bytes_per_pixel == 2 || bytes_per_pixel == 4)) {
    for (idx_t row = 0; row < rows.height; row++) {
      const auto row_offset = row * rows.row_bytes;
      for (idx_t column = 0; column < static_cast<idx_t>(image.width); column++) {
        const auto element_offset = row_offset + column * bytes_per_pixel;
        for (idx_t head = 0, tail = bytes_per_pixel - 1; head < tail; head++, tail--) {
          const auto byte = plane[element_offset + head];
          plane[element_offset + head] = plane[element_offset + tail];
          plane[element_offset + tail] = byte;
        }
      }
    }
  }
  return plane;
}

idx_t ImagePlaneBytes(const ImageValue& image) {
  return ImageRows(image).PackedBytes();
}

Mono16View::Mono16View(const ImageValue& image) {
  const auto rows = ImageRows(image);
  if (rows.IsPaddingFree() && !image.is_bigendian) {
    pixels_ = ImageBytes(image);
    plane_bytes_ = rows.PackedBytes();
  } else {
    normalized_ = ImagePlane(image);
    plane_bytes_ = normalized_.size();
  }
  width_ = rows.row_bytes / 2;
  height_ = rows.height;
}

idx_t Mono16View::Width() const {
  return width_;
}

idx_t Mono16View::Height() const {
  return height_;
}

idx_t Mono16View::Count() const {
  return plane_bytes_ / 2;
}

const char* Mono16View::Bytes() const {
  return normalized_.empty() ? pixels_ : normalized_.data();
}

uint16_t Mono16View::Sample(idx_t index) const {
  const std::string_view bytes(Bytes(), static_cast<size_t>(plane_bytes_));
  return ReadU16(bytes, static_cast<size_t>(index) * 2);
}

uint16_t Mono16View::Sample(int32_t row, int32_t column) const {
  return Sample(static_cast<idx_t>(row) * width_ + static_cast<idx_t>(column));
}

}
