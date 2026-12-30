#include "duckdb/hyleon/functions/mcap/mcap_codec.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "duckdb/common/exception.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/text/hex.hpp"
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::mcap {
namespace {

[[noreturn]] void Fail(const std::string& message) {
  throw InvalidInputException(message);
}

size_t AlignmentPadding(size_t position, size_t alignment) {
  return (alignment - (position % alignment)) % alignment;
}

class ProtoReader {
public:
  explicit ProtoReader(std::string_view bytes) : bytes_(bytes) {}

  [[nodiscard]] bool AtEnd() const {
    return pos_ >= bytes_.size();
  }

  uint64_t Varint() {
    uint64_t result = 0;
    switch (ReadVarint(bytes_, pos_, result)) {
      case VarintStatus::Ok:
        return result;
      case VarintStatus::Truncated:
        Fail("protobuf: message ends inside a varint");
      case VarintStatus::Overflow:
        Fail("protobuf: varint is longer than 64 bits");
    }
    Fail("protobuf: varint has no status");
  }

  std::string_view LengthDelimited() {
    const uint64_t size = Varint();
    if (size > bytes_.size() - pos_) {
      Fail("protobuf: length-delimited field of " + std::to_string(size) +
           " bytes overflows the message");
    }
    const auto field = bytes_.substr(pos_, static_cast<size_t>(size));
    pos_ += static_cast<size_t>(size);
    return field;
  }

  void Skip(uint32_t wire_type) {
    switch (wire_type) {
      case 0:
        Varint();
        return;
      case 1:
        Reach(8, "protobuf: message ends inside a 64-bit field");
        pos_ += 8;
        return;
      case 2:
        LengthDelimited();
        return;
      case 5:
        Reach(4, "protobuf: message ends inside a 32-bit field");
        pos_ += 4;
        return;
      default:
        Fail("protobuf: unsupported wire type " + std::to_string(wire_type));
    }
  }

private:
  void Reach(size_t bytes, const char* message) const {
    if (bytes_.size() - pos_ < bytes) {
      Fail(message);
    }
  }

  std::string_view bytes_;
  size_t pos_ = 0;
};

int64_t DecodeTimestamp(std::string_view bytes) {
  ProtoReader proto(bytes);
  uint64_t seconds = 0;
  uint64_t nanos = 0;
  while (!proto.AtEnd()) {
    const uint64_t key = proto.Varint();
    const auto field = static_cast<uint32_t>(key >> 3U);
    const auto wire_type = static_cast<uint32_t>(key & 0x07U);
    if (field == 1 && wire_type == 0) {
      seconds = proto.Varint();
    } else if (field == 2 && wire_type == 0) {
      nanos = proto.Varint();
    } else {
      proto.Skip(wire_type);
    }
  }
  if (nanos >= 1000000000ULL) {
    Fail("google.protobuf.Timestamp: nanos is outside [0, 999999999]");
  }
  const auto signed_seconds = static_cast<int64_t>(seconds);
  const auto signed_nanos = static_cast<int64_t>(nanos);
  constexpr int64_t kNanosPerSecond = 1000000000LL;
  const auto lowest_magnitude = ((uint64_t{1} << 63U) + static_cast<uint64_t>(signed_nanos)) /
                                static_cast<uint64_t>(kNanosPerSecond);
  const auto lowest_seconds = -static_cast<int64_t>(lowest_magnitude);
  if (signed_seconds > (INT64_MAX - signed_nanos) / kNanosPerSecond ||
      signed_seconds < lowest_seconds) {
    Fail("google.protobuf.Timestamp: seconds is outside the signed nanosecond range");
  }
  if (signed_seconds >= 0) {
    return static_cast<int64_t>(static_cast<uint64_t>(signed_seconds) *
                                    static_cast<uint64_t>(kNanosPerSecond) +
                                static_cast<uint64_t>(signed_nanos));
  }
  const auto magnitude = static_cast<uint64_t>(-(signed_seconds + 1)) + 1;
  const auto offset =
      magnitude * static_cast<uint64_t>(kNanosPerSecond) - static_cast<uint64_t>(signed_nanos);
  if (offset == (uint64_t{1} << 63U)) {
    return INT64_MIN;
  }
  return -static_cast<int64_t>(offset);
}

class CdrReader {
public:
  explicit CdrReader(std::string_view payload) {
    if (payload.size() < 4) {
      Fail("cdr: message is shorter than its encapsulation header");
    }
    const auto first = static_cast<uint8_t>(payload[0]);
    const auto second = static_cast<uint8_t>(payload[1]);
    if (first != 0x00 || second != 0x01) {
      std::string representation = "0x";
      ::hyleon::common::text::AppendHexByte(representation, first);
      ::hyleon::common::text::AppendHexByte(representation, second);
      Fail("cdr: unsupported representation " + representation);
    }
    bytes_ = payload.substr(4);
  }

  [[nodiscard]] size_t Remaining() const {
    return bytes_.size() - pos_;
  }

  uint32_t U32() {
    Align(4);
    Advance(4);
    return ReadU32(bytes_, pos_ - 4);
  }

  bool Boolean() {
    Advance(1);
    return static_cast<uint8_t>(bytes_[pos_ - 1]) != 0;
  }

  std::string_view String() {
    const uint32_t size = U32();
    if (size > Remaining()) {
      Fail("cdr: string of " + std::to_string(size) + " bytes overflows the message");
    }
    auto text = bytes_.substr(pos_, size);
    Advance(size);
    if (!text.empty() && text.back() == '\0') {
      text.remove_suffix(1);
    }
    return text;
  }

  std::string_view ByteArray(const char* name) {
    const uint32_t size = U32();
    if (size > Remaining()) {
      Fail("cdr: " + std::string(name) + " of " + std::to_string(size) +
           " bytes overflows the message");
    }
    const auto bytes = bytes_.substr(pos_, size);
    Advance(size);
    return bytes;
  }

  void Doubles(double* values, size_t count) {
    const std::span<double> out(values, count);
    for (size_t i = 0; i < count; i++) {
      out[i] = Double();
    }
  }

  std::string_view Header() {
    U32();
    U32();
    return String();
  }

private:
  void Advance(size_t bytes) {
    if (bytes > Remaining()) {
      Fail("cdr: message ends inside a field");
    }
    pos_ += bytes;
  }

  void Align(size_t alignment) {
    Advance(AlignmentPadding(pos_, alignment));
  }

  double Double() {
    Align(8);
    Advance(8);
    return ReadF64At(bytes_.data(), pos_ - 8);
  }

  std::string_view bytes_;
  size_t pos_ = 0;
};

void DecodePose(CdrReader& cdr, std::array<double, 3>& position,
                std::array<double, 4>& orientation) {
  cdr.Doubles(position.data(), position.size());
  cdr.Doubles(orientation.data(), orientation.size());
}

}

namespace {

void AppendBytes(std::string& out, uint32_t field, std::string_view bytes) {
  WriteVarint(out, (static_cast<uint64_t>(field) << 3U) | 2U);
  WriteVarint(out, bytes.size());
  out.append(bytes.data(), bytes.size());
}

class VarintCursor {
public:
  explicit VarintCursor(std::string_view payload) : payload_(payload) {}

  bool Read(uint64_t& value) {
    return ReadVarint(payload_, position_, value) == VarintStatus::Ok;
  }

  [[nodiscard]] size_t Position() const {
    return position_;
  }

  void Skip(size_t count) {
    position_ += count;
  }

private:
  std::string_view payload_;
  size_t position_ = 0;
};

}

McapVideoFraming SplitCompressedVideo(std::string_view payload) {
  McapVideoFraming framing;
  VarintCursor cursor(payload);
  while (cursor.Position() < payload.size()) {
    const auto field_start = cursor.Position();
    uint64_t key = 0;
    if (!cursor.Read(key)) {
      return {};
    }
    const auto field = static_cast<uint32_t>(key >> 3U);
    const auto wire_type = static_cast<uint32_t>(key & 0x07U);
    if (wire_type != 2) {
      return {};
    }
    uint64_t length = 0;
    if (!cursor.Read(length)) {
      return {};
    }
    if (length > payload.size() - cursor.Position()) {
      return {};
    }
    if (field == 3) {
      framing.prefix = std::string(payload.substr(0, field_start));
      framing.suffix = std::string(payload.substr(cursor.Position() + length));
      return framing;
    }
    cursor.Skip(static_cast<size_t>(length));
  }
  return {};
}

std::string EncodeCompressedVideo(const McapCompressedVideoFields& video) {
  std::string payload;
  AppendBytes(payload, 3, video.data);
  AppendBytes(payload, 4, video.format);
  return payload;
}

namespace {

enum class ProtoField : uint8_t { Seconds = 1, Nanos = 2 };

void AppendVarintField(std::string& out, ProtoField field, int64_t value) {
  WriteVarint(out, (static_cast<uint64_t>(field) << 3U) | 0U);
  WriteVarint(out, static_cast<uint64_t>(value));
}

std::string EncodeTimestamp(int64_t timestamp_ns) {
  int64_t seconds = timestamp_ns / 1000000000LL;
  int64_t nanos = timestamp_ns % 1000000000LL;
  if (nanos < 0) {
    nanos += 1000000000LL;
    seconds -= 1;
  }
  std::string message;
  AppendVarintField(message, ProtoField::Seconds, seconds);
  AppendVarintField(message, ProtoField::Nanos, nanos);
  return message;
}

}

std::string EncodeCompressedVideo(const McapCompressedVideoFields& video, int64_t timestamp_ns,
                                  std::string_view frame_id) {
  std::string payload;
  AppendBytes(payload, 1, EncodeTimestamp(timestamp_ns));
  if (!frame_id.empty()) {
    AppendBytes(payload, 2, frame_id);
  }
  AppendBytes(payload, 3, video.data);
  AppendBytes(payload, 4, video.format);
  return payload;
}

McapCompressedVideo DecodeCompressedVideo(std::string_view payload) {
  McapCompressedVideo video;
  ProtoReader proto(payload);
  bool has_data = false;
  while (!proto.AtEnd()) {
    const uint64_t key = proto.Varint();
    const auto field = static_cast<uint32_t>(key >> 3U);
    const auto wire_type = static_cast<uint32_t>(key & 0x07U);
    if (wire_type == 2 && field >= 1 && field <= 4) {
      const std::string_view bytes = proto.LengthDelimited();
      switch (field) {
        case 1:
          video.timestamp_ns = DecodeTimestamp(bytes);
          video.has_timestamp = true;
          break;
        case 2:
          video.frame_id = bytes;
          break;
        case 3:
          video.data = bytes;
          has_data = true;
          break;
        default:
          video.format = bytes;
          break;
      }
    } else {
      proto.Skip(wire_type);
    }
  }
  if (!has_data) {
    Fail("foxglove.CompressedVideo: message carries no data field");
  }
  return video;
}

McapCdrImage DecodeImage(std::string_view payload) {
  McapCdrImage image;
  CdrReader cdr(payload);
  image.frame_id = cdr.Header();
  image.height = cdr.U32();
  image.width = cdr.U32();
  image.encoding = cdr.String();
  image.is_bigendian = cdr.Boolean();
  image.step = cdr.U32();
  image.data = cdr.ByteArray("image data");
  return image;
}

McapCdrCameraInfo DecodeCameraInfo(std::string_view payload) {
  McapCdrCameraInfo info;
  CdrReader cdr(payload);
  info.frame_id = cdr.Header();
  info.height = cdr.U32();
  info.width = cdr.U32();
  info.distortion_model = cdr.String();
  const uint32_t count = cdr.U32();
  if (count > kMcapDistortionMax) {
    Fail("cdr: camera info carries " + std::to_string(count) +
         " distortion coefficients, at most " + std::to_string(kMcapDistortionMax) + " fit");
  }
  info.distortion_count = count;
  cdr.Doubles(info.distortion.data(), count);
  cdr.Doubles(info.k.data(), info.k.size());
  cdr.Doubles(info.r.data(), info.r.size());
  cdr.Doubles(info.p.data(), info.p.size());
  return info;
}

McapCdrCompressedImage DecodeCompressedImage(std::string_view payload) {
  McapCdrCompressedImage image;
  CdrReader cdr(payload);
  image.frame_id = cdr.Header();
  image.format = cdr.String();
  image.data = cdr.ByteArray("compressed image");
  return image;
}

McapCdrImu DecodeImu(std::string_view payload) {
  McapCdrImu sample;
  CdrReader cdr(payload);
  cdr.Header();
  cdr.Doubles(sample.orientation.data(), sample.orientation.size());
  cdr.Doubles(sample.orientation_covariance.data(), sample.orientation_covariance.size());
  cdr.Doubles(sample.angular_velocity.data(), sample.angular_velocity.size());
  cdr.Doubles(sample.angular_velocity_covariance.data(), sample.angular_velocity_covariance.size());
  cdr.Doubles(sample.linear_acceleration.data(), sample.linear_acceleration.size());
  cdr.Doubles(sample.linear_acceleration_covariance.data(),
              sample.linear_acceleration_covariance.size());
  return sample;
}

void DecodePoseStamped(std::string_view payload, const McapPoseSink& sink) {
  CdrReader cdr(payload);
  cdr.Header();
  std::array<double, 3> position{};
  std::array<double, 4> orientation{};
  DecodePose(cdr, position, orientation);
  if (sink) {
    sink(0, position, orientation);
  }
}

void DecodePoseArray(std::string_view payload, const McapPoseSink& sink) {
  CdrReader cdr(payload);
  cdr.Header();
  const uint32_t count = cdr.U32();
  if (count > cdr.Remaining() / (7 * sizeof(double))) {
    Fail("cdr: pose array claims " + std::to_string(count) + " poses, more than the " +
         std::to_string(cdr.Remaining()) + " bytes left can hold");
  }
  for (uint32_t index = 0; index < count; index++) {
    std::array<double, 3> position{};
    std::array<double, 4> orientation{};
    DecodePose(cdr, position, orientation);
    if (sink) {
      sink(index, position, orientation);
    }
  }
}

}
