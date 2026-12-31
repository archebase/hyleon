#include "hyleon/types/hyleon_types.hpp"

#include <array>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <span>
#include <utility>

#include "catch.hpp"
#include "hyleon/testing/image_fixture.hpp"

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"

using namespace ::hyleon::testing;

namespace hyleon::types {

using duckdb::Allocator;
using duckdb::BooleanValue;
using duckdb::child_list_t;
using duckdb::FlatVector;
using duckdb::IntegerValue;
using duckdb::StringValue;
using duckdb::StructValue;
using duckdb::StructVector;
using duckdb::timestamp_ns_t;

namespace {

using ::hyleon::testing::ImageFrame;
using ::hyleon::testing::Mono16Frame;

string CatchErrorOf(const std::function<void()>& call) {
  try {
    call();
  } catch (const std::exception& error) {
    return error.what();
  }
  return {};
}

}

TEST_CASE("IMAGE carries a plane and its geometry", "[hyleon_types]") {
  auto image = Mono16Frame(3, 2, 8, {}, 'x');
  auto value = MakeImage(image);
  REQUIRE((value.type().id() == LogicalTypeId::STRUCT));

  auto round_tripped = ReadImage(value);
  REQUIRE((round_tripped.width == 3));
  REQUIRE((round_tripped.height == 2));
  REQUIRE((round_tripped.step == 8));
  REQUIRE((round_tripped.encoding == "mono16"));
  REQUIRE((round_tripped.is_bigendian == false));
  REQUIRE((round_tripped.data == image.data));
}

TEST_CASE("the plane a codec reads drops the row padding", "[hyleon_types]") {
  auto image = Mono16Frame(3, 2, 8, {}, 'x');
  auto plane = ImagePlane(image);
  REQUIRE((plane.size() == 12));
  REQUIRE((ImagePlaneBytes(image) == 12));

  auto packed = Mono16Frame(3, 2, 6, {}, 'x');
  packed.data.resize(12);
  REQUIRE((ImagePlaneBytes(packed) == 12));

  auto tail = Mono16Frame(2, 1, 4, {}, '\0');
  tail.data.resize(6);
  REQUIRE((ImagePlane(tail).size() == 4));
  REQUIRE((ImagePlaneBytes(tail) == 4));
  REQUIRE((Mono16View(tail).Count() == 2));

  auto short_step = Mono16Frame(3, 2, 4, {}, 'x');
  REQUIRE_THROWS_AS(ImagePlaneBytes(short_step), InvalidInputException);
}

TEST_CASE("the plane byte count and the plane agree on every row layout", "[hyleon_types]") {
  struct LayoutCase {
    const char* name;
    int32_t width;
    int32_t height;
    int32_t step;
    idx_t payload_bytes;
    idx_t plane_bytes;
  };
  const std::array<LayoutCase, 3> kCases = {{
      {"packed", 3, 2, 6, 12, 12},
      {"step wider than a row", 3, 2, 8, 16, 12},
      {"rows plus trailing bytes", 3, 2, 6, 20, 12},
  }};

  for (const auto& layout : kCases) {
    auto image = ImageFrame(layout.width, layout.height, layout.step, "mono16",
                            string(layout.payload_bytes, 'x'));

    INFO(layout.name);
    const auto plane = ImagePlane(image);
    REQUIRE((ImagePlaneBytes(image) == layout.plane_bytes));
    REQUIRE((plane.size() == layout.plane_bytes));
    REQUIRE((ImagePlaneBytes(image) == plane.size()));
    REQUIRE((ImageRows(image).PackedBytes() == layout.plane_bytes));
  }
}

TEST_CASE("a trailing byte count is not a padded row", "[hyleon_types]") {
  auto padded = ImageFrame(3, 2, 8, "mono16", string(16, 'x'));
  REQUIRE((ImagePlaneBytes(padded) == 12));
  REQUIRE((ImagePlane(padded).size() == 12));

  auto packed_with_tail = ImageFrame(3, 2, 6, "mono16", string(20, 'x'));
  REQUIRE((ImagePlaneBytes(packed_with_tail) == 12));
  REQUIRE((ImagePlane(packed_with_tail).size() == 12));
  REQUIRE((Mono16View(packed_with_tail).Count() == 6));
}

TEST_CASE("one row geometry judges every malformed IMAGE the same way", "[hyleon_types]") {
  struct RejectionCase {
    const char* name = nullptr;
    ImageValue image;
    const char* message = nullptr;
  };
  auto zero_height = Mono16Frame(3, 0, 8, {}, 'x');
  auto zero_width = Mono16Frame(0, 2, 8, {}, 'x');
  auto short_step = Mono16Frame(3, 2, 4, {}, 'x');
  auto short_payload = Mono16Frame(3, 2, 8, {}, 'x');
  short_payload.data.resize(15);
  auto unpacked = Mono16Frame(3, 2, 8, {}, 'x');
  unpacked.encoding = "jpeg";

  const std::array<RejectionCase, 5> kCases = {{
      {"zero height", zero_height, "IMAGE must carry a positive width and height, got 3 x 0"},
      {"zero width", zero_width, "IMAGE must carry a positive width and height, got 0 x 2"},
      {"short step", short_step, "IMAGE carries a step of 4 bytes, shorter than its row of 6"},
      {"short payload", short_payload, "IMAGE carries 15 bytes, its rows need 16"},
      {"unpacked encoding", unpacked, "IMAGE encoding jpeg is not a packed pixel plane"},
  }};

  for (const auto& rejection : kCases) {
    INFO(rejection.name);
    const auto from_plane = CatchErrorOf([&] { ImagePlane(rejection.image); });
    const auto from_bytes = CatchErrorOf([&] { ImagePlaneBytes(rejection.image); });
    const auto from_rows = CatchErrorOf([&] { ImageRows(rejection.image); });
    REQUIRE((from_plane.find(rejection.message) != string::npos));
    REQUIRE((from_bytes == from_plane));
    REQUIRE((from_rows == from_plane));
    REQUIRE_THROWS_AS(Mono16View(rejection.image), InvalidInputException);
  }
}

TEST_CASE("a big-endian plane is returned in host byte order", "[hyleon_types]") {
  struct PlaneCase {
    const char* name;
    const char* encoding;
    int32_t width;
    int32_t height;
    int32_t step;
    string data;
    string expected;
  };
  const std::array<PlaneCase, 3> kCases = {{
      {"mono16", "mono16", 3, 1, 6, string("\x12\x34\xAB\xCD\x00\x01", 6),
       string("\x34\x12\xCD\xAB\x01\x00", 6)},
      {"float32", "float32", 2, 1, 8, string("\x3F\x80\x00\x00\xC0\x00\x00\x00", 8),
       string("\x00\x00\x80\x3F\x00\x00\x00\xC0", 8)},
      {"gray8", "gray8", 4, 1, 4, string("abcd", 4), string("abcd", 4)},
  }};

  for (const auto& test_case : kCases) {
    auto image = ImageFrame(test_case.width, test_case.height, test_case.step, test_case.encoding,
                            test_case.data);
    image.is_bigendian = true;

    INFO(test_case.name);
    const auto plane = ImagePlane(image);
    REQUIRE((plane.size() == test_case.expected.size()));
    REQUIRE((plane == test_case.expected));
  }
}

TEST_CASE("big-endian rows are unwrapped after their padding is dropped", "[hyleon_types]") {
  string payload("\x01\x02\x03\x04\x05\x06pp", 8);
  payload += string("\x07\x08\x09\x0A\x0B\x0Cqq", 8);
  auto image = ImageFrame(3, 2, 8, "mono16", std::move(payload));
  image.is_bigendian = true;

  const auto plane = ImagePlane(image);
  REQUIRE((plane.size() == 12));
  REQUIRE((plane == string("\x02\x01\x04\x03\x06\x05\x08\x07\x0A\x09\x0C\x0B", 12)));
}

TEST_CASE("one step and payload check serves every image producer", "[hyleon_types]") {
  const string what = "producer image";
  REQUIRE_THROWS_AS(RequireImageRowStepCovers(4, 6, what), InvalidInputException);
  REQUIRE_THROWS_AS(RequireImageRowsFitPayload(15, 16, what), InvalidInputException);
  REQUIRE_THROWS_AS(RequireImageStepFits32Bits(
                        static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) + 1, what),
                    InvalidInputException);
  REQUIRE_NOTHROW(RequireImageRowStepCovers(6, 6, what));
  REQUIRE_NOTHROW(RequireImageRowsFitPayload(16, 16, what));
  REQUIRE_NOTHROW(
      RequireImageStepFits32Bits(static_cast<uint64_t>(std::numeric_limits<int32_t>::max()), what));

  const auto short_step = CatchErrorOf([&] { RequireImageRowStepCovers(4, 6, what); });
  REQUIRE((short_step.find("producer image carries a step of 4 bytes, shorter than its row of 6") !=
           string::npos));
  const auto short_payload = CatchErrorOf([&] { RequireImageRowsFitPayload(15, 16, what); });
  REQUIRE(
      (short_payload.find("producer image carries 15 bytes, its rows need 16") != string::npos));
  const auto wide = CatchErrorOf([&] { RequireImageStepFits32Bits(0x80000000ULL, what); });
  REQUIRE((wide.find("producer image carries a step of 2147483648 bytes, wider than a 32-bit row "
                     "stride") != string::npos));
}

TEST_CASE("a payload shorter than its rows is refused", "[hyleon_types]") {
  auto image = Mono16Frame(3, 2, 8, {}, 'x');
  image.data.resize(15);
  REQUIRE_THROWS_AS(ImagePlane(image), InvalidInputException);
}

TEST_CASE("an encoding that is not a packed plane is refused", "[hyleon_types]") {
  auto image = Mono16Frame(3, 2, 8, {}, 'x');
  image.encoding = "jpeg";
  REQUIRE_THROWS_AS(ImagePlane(image), InvalidInputException);
}

TEST_CASE("a mono16 view samples a tightly packed plane", "[hyleon_types]") {
  auto image =
      ImageFrame(3, 2, 6, "mono16", string("\x01\x00\x02\x00\x03\x00\x04\x00\x05\x00\x06\x00", 12));

  const auto view = Mono16View(image);
  REQUIRE((view.Width() == 3));
  REQUIRE((view.Height() == 2));
  REQUIRE((view.Count() == 6));
  REQUIRE((view.Sample(0) == 1));
  REQUIRE((view.Sample(0, 2) == 3));
  REQUIRE((view.Sample(1, 0) == 4));
  REQUIRE((view.Sample(1, 2) == 6));
}

TEST_CASE("a mono16 view drops the row padding", "[hyleon_types]") {
  string payload("\x01\x00\x02\x00\x03\x00pp", 8);
  payload += string("\x04\x00\x05\x00\x06\x00qq", 8);
  auto image = ImageFrame(3, 2, 8, "mono16", std::move(payload));

  const auto view = Mono16View(image);
  REQUIRE((view.Count() == 6));
  REQUIRE((view.Sample(0) == 1));
  REQUIRE((view.Sample(2) == 3));
  REQUIRE((view.Sample(1, 0) == 4));
  REQUIRE((view.Sample(1, 2) == 6));
}

TEST_CASE("a mono16 view of a malformed frame is refused", "[hyleon_types]") {
  auto short_step = Mono16Frame(3, 2, 4, {}, 'x');
  REQUIRE_THROWS_AS(Mono16View(short_step), InvalidInputException);
}

TEST_CASE("POSE keeps a nanosecond timestamp exactly", "[hyleon_types]") {
  PoseValue pose;
  pose.t_ns = 1793072506676926090LL;
  pose.position[0] = 1.5;
  pose.position[1] = -2.25;
  pose.position[2] = 0.0;
  pose.orientation[3] = 1.0;

  auto value = MakePose(pose);
  auto round_tripped = ReadPose(value);
  REQUIRE((round_tripped.t_ns == 1793072506676926090LL));
  REQUIRE((round_tripped.position[1] == -2.25));
  REQUIRE((round_tripped.orientation[3] == 1.0));
}

TEST_CASE("CAMERA_INFO carries the four calibration matrices", "[hyleon_types]") {
  CameraInfoValue info;
  info.width = 1920;
  info.height = 1200;
  info.distortion_model = "plumb_bob";
  info.k = {746.587, 0, 959.5, 0, 746.587, 599.5, 0, 0, 1};
  info.r = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  info.p = {746.587, 0, 959.5, 0, 0, 746.587, 599.5, 0, 0, 0, 1, 0};
  info.d = {0, 0, 0, 0, 0};

  auto value = MakeCameraInfo(info);
  auto round_tripped = ReadCameraInfo(value);
  REQUIRE((round_tripped.width == 1920));
  REQUIRE((round_tripped.distortion_model == "plumb_bob"));
  REQUIRE((round_tripped.k.size() == 9));
  REQUIRE((round_tripped.p.size() == 12));
  REQUIRE((round_tripped.d.size() == 5));
  REQUIRE((round_tripped.k[0] == 746.587));
  REQUIRE((round_tripped.p[3] == 0));
}

namespace {

void RequireSameImage(const ImageValue& expected, const ImageValue& actual) {
  REQUIRE((actual.width == expected.width));
  REQUIRE((actual.height == expected.height));
  REQUIRE((actual.step == expected.step));
  REQUIRE((actual.encoding == expected.encoding));
  REQUIRE((actual.is_bigendian == expected.is_bigendian));
  REQUIRE((string(ImageBytes(actual), ImageByteCount(actual)) == expected.data));
}

void RequireSameImageValue(const ImageValue& expected, const Value& actual) {
  REQUIRE((actual.type().id() == LogicalTypeId::STRUCT));
  const auto& fields = StructValue::GetChildren(actual);
  REQUIRE((fields.size() == 6));
  REQUIRE((IntegerValue::Get(fields[0]) == expected.width));
  REQUIRE((IntegerValue::Get(fields[1]) == expected.height));
  REQUIRE((IntegerValue::Get(fields[2]) == expected.step));
  REQUIRE((StringValue::Get(fields[3]) == expected.encoding));
  REQUIRE((BooleanValue::Get(fields[4]) == expected.is_bigendian));
  REQUIRE((StringValue::Get(fields[5]) == expected.data));
}

}

TEST_CASE("the column entry point reads and writes the row entry point's IMAGE", "[hyleon_types]") {
  vector<ImageValue> images;
  images.push_back(Mono16Frame(3, 2, 6, {}, 'a'));
  images.push_back(Mono16Frame(3, 2, 8, {}, 'b'));
  auto big_endian = Mono16Frame(2, 2, 4, {}, 'c');
  big_endian.is_bigendian = true;
  images.push_back(big_endian);

  const idx_t rows = images.size() + 1;
  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {ImageType()});
  chunk.SetChildCardinality(rows);
  for (idx_t row = 0; row < images.size(); row++) {
    chunk.data[0].SetValue(row, MakeImage(images[row]));
  }
  chunk.data[0].SetValue(images.size(), Value(ImageType()));

  Vector written(ImageType(), rows);
  for (idx_t row = 0; row < images.size(); row++) {
    const auto from_value = ReadImage(chunk.data[0].GetValue(row));
    const auto from_column = ReadImage(chunk, 0, row);
    RequireSameImage(from_value, from_column);
    WriteImage(written, row, from_column);
    RequireSameImageValue(from_value, written.GetValue(row));
  }

  SetRowNull(written, images.size());
  REQUIRE(written.GetValue(images.size()).IsNull());
  REQUIRE_THROWS_AS(ReadImage(chunk, 0, images.size()), InvalidInputException);
}

TEST_CASE("the column entry point borrows a payload for every encoding", "[hyleon_types]") {
  auto image = ImageFrame(2, 1, 3, "rgb8", string("\x01\x02\x03\x04\x05\x06", 6));
  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {ImageType()});
  chunk.SetChildCardinality(1);
  chunk.data[0].SetValue(0, MakeImage(image));

  const auto borrowed = ReadImage(chunk, 0, 0);
  REQUIRE(borrowed.BorrowsPayload());
  REQUIRE(borrowed.data.empty());
  REQUIRE((string(ImageBytes(borrowed), ImageByteCount(borrowed)) == image.data));

  const auto owned = ReadImage(chunk.data[0].GetValue(0));
  REQUIRE_FALSE(owned.BorrowsPayload());
  RequireSameImage(owned, borrowed);

  auto unpacked = image;
  unpacked.encoding = "jpeg";
  chunk.data[0].SetValue(0, MakeImage(unpacked));
  const auto unpacked_borrowed = ReadImage(chunk, 0, 0);
  REQUIRE(unpacked_borrowed.BorrowsPayload());
  REQUIRE(
      (string(ImageBytes(unpacked_borrowed), ImageByteCount(unpacked_borrowed)) == unpacked.data));
}

TEST_CASE("the column entry point reads CAMERA_INFO and POSE like the row entry point",
          "[hyleon_types]") {
  CameraInfoValue info;
  info.width = 1920;
  info.height = 1200;
  info.distortion_model = "plumb_bob";
  info.k = {746.587, 0, 959.5, 0, 746.587, 599.5, 0, 0, 1};
  info.r = {1, 0, 0, 0, 1, 0, 0, 0, 1};
  info.p = {746.587, 0, 959.5, 0, 0, 746.587, 599.5, 0, 0, 0, 1, 0};
  info.d = {0, 0, 0, 0, 0};
  PoseValue pose;
  pose.t_ns = 1793072506676926090LL;
  pose.position[0] = 1.5;
  pose.position[1] = -2.25;
  pose.orientation[3] = 1.0;

  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {CameraInfoType(), PoseType()});
  chunk.SetChildCardinality(1);
  chunk.data[0].SetValue(0, MakeCameraInfo(info));
  chunk.data[1].SetValue(0, MakePose(pose));

  const auto camera_column = ReadCameraInfo(chunk, 0, 0);
  const auto camera_value = ReadCameraInfo(chunk.data[0].GetValue(0));
  REQUIRE((camera_column.width == camera_value.width));
  REQUIRE((camera_column.height == camera_value.height));
  REQUIRE((camera_column.distortion_model == camera_value.distortion_model));
  REQUIRE((camera_column.k == camera_value.k));
  REQUIRE((camera_column.r == camera_value.r));
  REQUIRE((camera_column.p == camera_value.p));
  REQUIRE((camera_column.d == camera_value.d));

  const auto pose_column = ReadPose(chunk, 1, 0);
  const auto pose_value = ReadPose(chunk.data[1].GetValue(0));
  REQUIRE((pose_column.t_ns == pose_value.t_ns));
  REQUIRE((pose_column.position == pose_value.position));
  REQUIRE((pose_column.orientation == pose_value.orientation));
}

TEST_CASE("a wrong double count names what it expected and what it got", "[hyleon_types]") {
  const auto message = CatchErrorOf([] { RequireDoubleCount(2, 3, "position"); });
  REQUIRE((
      message ==
      R"({"exception_type":"Invalid Input","exception_message":"position must carry 3 doubles, 2 given"})"));
  REQUIRE_NOTHROW(RequireDoubleCount(3, 3, "position"));
  std::array<double, 4> target = {};
  const vector<double> values = {1.0, 2.0, 3.0, 4.0};
  ReadFixedDoubles(values, target, "orientation");
  REQUIRE((target == std::array<double, 4>{1.0, 2.0, 3.0, 4.0}));
  const auto short_message = CatchErrorOf([&] {
    const vector<double> short_values = {1.0};
    ReadFixedDoubles(short_values, target, "orientation");
  });
  REQUIRE((
      short_message ==
      R"({"exception_type":"Invalid Input","exception_message":"orientation must carry 4 doubles, 1 given"})"));
}

TEST_CASE("both POSE entry points reject a short position with one message", "[hyleon_types]") {
  child_list_t<Value> children;
  children.emplace_back("t_ns", Value::TIMESTAMPNS(timestamp_ns_t(7)));
  children.emplace_back("position",
                        Value::LIST(LogicalType::DOUBLE, {Value::DOUBLE(1.0), Value::DOUBLE(2.0)}));
  children.emplace_back("orientation",
                        Value::LIST(LogicalType::DOUBLE, {Value::DOUBLE(0.0), Value::DOUBLE(0.0),
                                                          Value::DOUBLE(0.0), Value::DOUBLE(1.0)}));
  auto malformed = Value::STRUCT(std::move(children));

  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {PoseType()});
  chunk.SetChildCardinality(1);
  chunk.data[0].SetValue(0, malformed);

  const auto from_value = CatchErrorOf([&] { ReadPose(malformed); });
  const auto from_column = CatchErrorOf([&] { ReadPose(chunk, 0, 0); });
  REQUIRE((from_value.find("position must carry 3 doubles, 2 given") != string::npos));
  REQUIRE((from_column == from_value));
}

string NullMessageOf(const char* name) {
  return R"({"exception_type":"Invalid Input","exception_message":")" + string(name) +
         " must not be NULL" + R"("})";
}

void FillOneNullValuePerType(DataChunk& chunk) {
  chunk.Initialize(
      Allocator::DefaultAllocator(),
      {ImageType(), CameraInfoType(), PoseType(), LogicalType::BLOB,
       LogicalType::LIST(LogicalType::BIGINT), LogicalType::LIST(LogicalType::DOUBLE)});
  chunk.SetChildCardinality(1);
  const vector<Value> nulls = {Value(ImageType()),
                               Value(CameraInfoType()),
                               Value(PoseType()),
                               Value(LogicalType::BLOB),
                               Value::LIST(LogicalType::BIGINT, {}),
                               Value::LIST(LogicalType::DOUBLE, {})};
  for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
    chunk.data[column].SetValue(0, nulls[column]);
    FlatVector::SetNull(chunk.data[column], 0, true);
  }
}

TEST_CASE("every NULL column value is refused through one message", "[hyleon_types]") {
  REQUIRE_NOTHROW(RequireNotNull(false, "IMAGE"));
  REQUIRE((CatchErrorOf([] { RequireNotNull(true, "IMAGE"); }) == NullMessageOf("IMAGE")));

  DataChunk chunk;
  FillOneNullValuePerType(chunk);
  REQUIRE((CatchErrorOf([&] { ReadImage(chunk, 0, 0); }) == NullMessageOf("IMAGE")));
  REQUIRE((CatchErrorOf([&] { ReadCameraInfo(chunk, 1, 0); }) == NullMessageOf("CAMERA_INFO")));
  REQUIRE((CatchErrorOf([&] { ReadPose(chunk, 2, 0); }) == NullMessageOf("POSE")));
  REQUIRE((CatchErrorOf([&] { ReadBlob(chunk, 3, 0, "payload"); }) == NullMessageOf("payload")));
  REQUIRE((CatchErrorOf([&] { ReadBigIntList(chunk, 4, 0, "histogram"); }) ==
           NullMessageOf("histogram")));
  REQUIRE((CatchErrorOf([&] { ReadDoubleList(chunk.data[5], 0, "weights"); }) ==
           NullMessageOf("weights")));
}

TEST_CASE("every NULL struct value is refused through one message", "[hyleon_types]") {
  REQUIRE((CatchErrorOf([&] { ReadImage(Value(ImageType())); }) == NullMessageOf("IMAGE")));
  REQUIRE((CatchErrorOf([&] { ReadCameraInfo(Value(CameraInfoType())); }) ==
           NullMessageOf("CAMERA_INFO")));
  REQUIRE((CatchErrorOf([&] { ReadPose(Value(PoseType())); }) == NullMessageOf("POSE")));
}

TEST_CASE("the column entry point reads a big-endian IMAGE flag of either polarity",
          "[hyleon_types]") {
  vector<ImageValue> images;
  images.push_back(Mono16Frame(2, 1, 4, {}, 'a'));
  auto big_endian = Mono16Frame(2, 1, 4, {}, 'b');
  big_endian.is_bigendian = true;
  images.push_back(big_endian);
  images.push_back(big_endian);
  images.push_back(Mono16Frame(2, 1, 4, {}, 'c'));

  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {ImageType()});
  chunk.SetChildCardinality(images.size());
  for (idx_t row = 0; row < images.size(); row++) {
    chunk.data[0].SetValue(row, MakeImage(images[row]));
  }

  const auto& flag = StructVector::GetEntries(chunk.data[0])[4];
  for (idx_t row = 0; row < images.size(); row++) {
    INFO(row);
    const auto image = ReadImage(chunk, 0, row);
    REQUIRE((image.is_bigendian == images[row].is_bigendian));
    REQUIRE((image.width == images[row].width));
    RequireSameImage(ReadImage(chunk.data[0].GetValue(row)), image);
    REQUIRE((flag.GetValue(row).GetValue<bool>() == images[row].is_bigendian));
  }
}

TEST_CASE("a written big-endian IMAGE flag survives a value-level read", "[hyleon_types]") {
  vector<ImageValue> images;
  auto big_endian = Mono16Frame(2, 1, 4, {}, 'a');
  big_endian.is_bigendian = true;
  images.push_back(big_endian);
  images.push_back(Mono16Frame(2, 1, 4, {}, 'b'));
  images.push_back(big_endian);
  images.push_back(Mono16Frame(2, 1, 4, {}, 'd'));

  Vector written(ImageType(), images.size());
  for (idx_t row = 0; row < images.size(); row++) {
    WriteImage(written, row, images[row]);
  }

  const auto& flag = StructVector::GetEntries(written)[4];
  for (idx_t row = 0; row < images.size(); row++) {
    INFO(row);
    RequireSameImageValue(images[row], written.GetValue(row));
    REQUIRE((ReadImage(written.GetValue(row)).is_bigendian == images[row].is_bigendian));
    REQUIRE((flag.GetValue(row).GetValue<bool>() == images[row].is_bigendian));
  }
}

TEST_CASE("a written big-endian IMAGE flag lands in the column vector itself", "[hyleon_types]") {
  vector<ImageValue> images;
  auto big_endian = Mono16Frame(2, 1, 4, {}, 'a');
  big_endian.is_bigendian = true;
  images.push_back(big_endian);
  images.push_back(Mono16Frame(2, 1, 4, {}, 'b'));
  images.push_back(big_endian);
  images.push_back(Mono16Frame(2, 1, 4, {}, 'd'));

  Vector written(ImageType(), images.size());
  for (idx_t row = 0; row < images.size(); row++) {
    WriteImage(written, row, images[row]);
  }

  const auto& flag = StructVector::GetEntries(written)[4];
  const std::span<const bool> flags(FlatVector::GetData<bool>(flag), images.size());
  for (idx_t row = 0; row < images.size(); row++) {
    INFO(row);
    REQUIRE((flags[row] == images[row].is_bigendian));
    REQUIRE(FlatVector::Validity(flag).RowIsValid(row));
  }
}

TEST_CASE("a value-level blob keeps the bytes it was handed", "[hyleon_types]") {
  const string bytes("\x00\x01\xffpayload", 10);
  const auto value = BlobValue(bytes);
  REQUIRE((value.type().id() == LogicalTypeId::BLOB));
  REQUIRE((value.IsNull() == false));
  REQUIRE((StringValue::Get(value).size() == 10));
  REQUIRE((StringValue::Get(value) == bytes));
}

TEST_CASE("a value-level blob over an empty string has no bytes", "[hyleon_types]") {
  const auto value = BlobValue(string());
  REQUIRE((value.type().id() == LogicalTypeId::BLOB));
  REQUIRE((value.IsNull() == false));
  REQUIRE(StringValue::Get(value).empty());
}

TEST_CASE("a value-level blob of a null pointer is empty instead of dereferencing it",
          "[hyleon_types]") {
  const auto value = BlobValue(nullptr, 0);
  REQUIRE((value.type().id() == LogicalTypeId::BLOB));
  REQUIRE((value.IsNull() == false));
  REQUIRE(StringValue::Get(value).empty());
}

TEST_CASE("MAKE_IMAGE writes its data field through the value-level blob", "[hyleon_types]") {
  const auto image = Mono16Frame(3, 2, 8, {}, 'q');
  const auto value = MakeImage(image);
  const auto& data = StructValue::GetChildren(value)[5];
  REQUIRE((data.type().id() == LogicalTypeId::BLOB));
  REQUIRE((StringValue::Get(data).size() == image.data.size()));
  REQUIRE((StringValue::Get(data) == image.data));
}

TEST_CASE("the column entry point falls back for an IMAGE whose fields are not physical",
          "[hyleon_types]") {
  child_list_t<LogicalType> widened;
  widened.emplace_back("width", LogicalType::BIGINT);
  widened.emplace_back("height", LogicalType::INTEGER);
  widened.emplace_back("step", LogicalType::INTEGER);
  widened.emplace_back("encoding", LogicalType::VARCHAR);
  widened.emplace_back("is_bigendian", LogicalType::BOOLEAN);
  widened.emplace_back("data", LogicalType::BLOB);

  child_list_t<LogicalType> narrowed;
  narrowed.emplace_back("width", LogicalType::INTEGER);
  narrowed.emplace_back("height", LogicalType::INTEGER);
  narrowed.emplace_back("step", LogicalType::INTEGER);
  narrowed.emplace_back("encoding", LogicalType::VARCHAR);
  narrowed.emplace_back("is_bigendian", LogicalType::UTINYINT);
  narrowed.emplace_back("data", LogicalType::BLOB);

  auto image = Mono16Frame(2, 1, 4, {}, 'z');
  image.is_bigendian = true;
  const auto image_value = MakeImage(image);
  const auto& base = StructValue::GetChildren(image_value);

  child_list_t<Value> widened_children;
  widened_children.emplace_back("width", base[0]);
  widened_children.emplace_back("height", base[1]);
  widened_children.emplace_back("step", base[2]);
  widened_children.emplace_back("encoding", base[3]);
  widened_children.emplace_back("is_bigendian", base[4]);
  widened_children.emplace_back("data", base[5]);

  child_list_t<Value> narrowed_children;
  narrowed_children.emplace_back("width", base[0]);
  narrowed_children.emplace_back("height", base[1]);
  narrowed_children.emplace_back("step", base[2]);
  narrowed_children.emplace_back("encoding", base[3]);
  narrowed_children.emplace_back("is_bigendian", Value::UTINYINT(1));
  narrowed_children.emplace_back("data", base[5]);

  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::STRUCT(std::move(widened)),
                                                   LogicalType::STRUCT(std::move(narrowed))});
  chunk.SetChildCardinality(1);
  chunk.data[0].SetValue(0, Value::STRUCT(std::move(widened_children)));
  chunk.data[1].SetValue(0, Value::STRUCT(std::move(narrowed_children)));
  for (idx_t column = 0; column < 2; column++) {
    INFO(column);
    RequireSameImage(image, ReadImage(chunk, column, 0));
    RequireSameImage(image, ReadImage(chunk.data[column].GetValue(0)));
  }
}

}
