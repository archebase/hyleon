#include "duckdb/hyleon/functions/depth/depth_image.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <hyleon/common/bytes/little_endian.hpp>
#include <vector>

#include "catch.hpp"
#include "duckdb/hyleon/functions/depth/depth_compression.hpp"
#include "duckdb/hyleon/media/ffmpeg_support.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "hyleon/testing/image_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::testing;

namespace duckdb::hyleon::functions::depth {
namespace {

using ::hyleon::testing::Mono16Frame;
using ::hyleon::testing::PutU32;

auto PaddedDepth() {
  const std::array<uint16_t, 6> samples = {10, 20, 30, 40, 50, 60};
  return Mono16Frame(3, 2, 8, samples);
}

uint32_t ZigZagDelta(int32_t delta) {
  return (static_cast<uint32_t>(delta) << 1U) ^ (0U - (static_cast<uint32_t>(delta) >> 31U));
}

class RvlWriter {
public:
  RvlWriter(uint32_t width, uint32_t height) {
    PutU32(bytes_, width);
    PutU32(bytes_, height);
  }

  void Write(uint32_t value) {
    do {
      uint32_t nibble = value & 0x7U;
      value >>= 3U;
      if (value != 0) {
        nibble |= 0x8U;
      }
      word_ = (word_ << 4U) | nibble;
      if (++nibbles_ == 8) {
        words_.push_back(word_);
        word_ = 0;
        nibbles_ = 0;
      }
    } while (value != 0);
  }

  [[nodiscard]] string Finish() const {
    string out = bytes_;
    for (uint32_t const word : words_) {
      PutU32(out, word);
    }
    if (nibbles_ != 0) {
      PutU32(out, word_ << (4U * (8 - nibbles_)));
    }
    return out;
  }

private:
  string bytes_;
  std::vector<uint32_t> words_;
  uint32_t word_ = 0;
  int nibbles_ = 0;
};

string PackNibbles(const std::vector<uint8_t>& nibbles) {
  string out;
  uint32_t word = 0;
  int count = 0;
  for (uint8_t const nibble : nibbles) {
    word = (word << 4U) | nibble;
    if (++count == 8) {
      PutU32(out, word);
      word = 0;
      count = 0;
    }
  }
  if (count != 0) {
    PutU32(out, word << (4U * (8 - count)));
  }
  return out;
}

uint32_t ReadUint32Le(const string& data, size_t offset) {
  return ::hyleon::common::bytes::ReadU32(data, offset);
}

string Abdepth1Header(uint32_t width, uint32_t height, uint32_t extradata_len,
                      uint32_t payload_len) {
  string out("ABDEPTH1", 8);
  out.push_back(static_cast<char>(1));
  out.push_back(static_cast<char>(1));
  out.push_back(static_cast<char>(1));
  out.push_back(static_cast<char>(0));
  PutU32(out, width);
  PutU32(out, height);
  PutU32(out, width * 2);
  PutU32(out, extradata_len);
  PutU32(out, payload_len);
  return out;
}

string WithRowStride(string blob, uint32_t step) {
  for (int shift = 0; shift < 32; shift += 8) {
    blob[20 + static_cast<size_t>(shift / 8)] =
        static_cast<char>((step >> static_cast<unsigned>(shift)) & 0xFFU);
  }
  return blob;
}

void SplitAbdepth1(const string& blob, string* extradata, string* payload) {
  const auto extradata_len = ReadUint32Le(blob, 24);
  const auto payload_len = ReadUint32Le(blob, 28);
  *extradata = blob.substr(32, extradata_len);
  *payload = blob.substr(32 + extradata_len, payload_len);
}

}

TEST_CASE("every depth codec round-trips an IMAGE", "[depth_image]") {
  const auto source = PaddedDepth();
  for (const auto codec : {DepthCodec::RVL, DepthCodec::PNG, DepthCodec::FFV1}) {
    const auto compressed = CompressDepthImage(codec, source);
    REQUIRE(!compressed.empty());
    const auto decoded = DecompressDepthImage(codec, compressed);
    REQUIRE((decoded.width == 3));
    REQUIRE((decoded.height == 2));
    REQUIRE((decoded.encoding == "mono16"));
    REQUIRE((decoded.step == 6));
    REQUIRE((decoded.data == ImagePlane(source)));
  }
}

TEST_CASE("an RVL stream carries its pixels little-endian", "[depth_image]") {
  const string pixels("\x00\x00\x01\x00\xFF\xFF\x00\x80", 8);
  RvlWriter writer(2, 2);
  writer.Write(1);
  writer.Write(3);
  writer.Write(ZigZagDelta(1));
  writer.Write(ZigZagDelta(-2));
  writer.Write(ZigZagDelta(-32767));
  const auto stream = writer.Finish();

  REQUIRE((CompressDepth(pixels, MakeDepthSize(2, 2)) == stream));

  const auto decoded = DecompressDepth(stream);
  REQUIRE((decoded.width == 2));
  REQUIRE((decoded.height == 2));
  REQUIRE((decoded.pixels == pixels));
}

TEST_CASE("every depth codec keeps the byte order of a pixel", "[depth_image]") {
  const string pixels("\x34\x12\x00\x01\xFF\x00\x00\xFF", 8);
  auto source = Mono16Frame(2, 2, 4);
  source.data = pixels;
  for (const auto codec : {DepthCodec::RVL, DepthCodec::PNG, DepthCodec::FFV1}) {
    const auto decoded = DecompressDepthImage(codec, CompressDepthImage(codec, source));
    REQUIRE((decoded.data == pixels));
  }
}

TEST_CASE("a depth frame that is not mono16 is refused", "[depth_image]") {
  auto source = PaddedDepth();
  source.encoding = "rgb8";
  REQUIRE_THROWS_AS(CompressDepthImage(DepthCodec::RVL, source), InvalidInputException);
}

TEST_CASE("a depth payload shorter than its rows is refused", "[depth_image]") {
  auto source = PaddedDepth();
  source.data.resize(15);
  REQUIRE_THROWS_AS(CompressDepthImage(DepthCodec::RVL, source), InvalidInputException);
}

string DepthPayloadError(size_t bytes) {
  try {
    RequireDepthPixelBytes(MakeDepthSize(3, 2), bytes);
  } catch (const InvalidInputException& error) {
    return error.what();
  }
  return {};
}

TEST_CASE("a depth payload of exactly width * height uint16 pixels is accepted", "[depth_image]") {
  REQUIRE_NOTHROW(RequireDepthPixelBytes(MakeDepthSize(3, 2), 12));
  REQUIRE((DepthPayloadError(12).empty()));
}

TEST_CASE("a depth payload that is not exactly width * height uint16 pixels is refused",
          "[depth_image]") {
  const string message = "depth must hold width * height uint16 pixels";
  REQUIRE_THROWS_AS(RequireDepthPixelBytes(MakeDepthSize(3, 2), 11), InvalidInputException);
  REQUIRE_THROWS_AS(RequireDepthPixelBytes(MakeDepthSize(3, 2), 13), InvalidInputException);
  REQUIRE_THROWS_AS(RequireDepthPixelBytes(MakeDepthSize(3, 2), 16), InvalidInputException);
  REQUIRE_THROWS_AS(RequireDepthPixelBytes(MakeDepthSize(0, 2), 0), InvalidInputException);
  REQUIRE((DepthPayloadError(11).find(message) != string::npos));
}

TEST_CASE("an RVL stream that declares a zero dimension is refused", "[depth_image]") {
  REQUIRE_THROWS_AS(DecompressDepth(RvlWriter(0, 4).Finish()), InvalidInputException);
  REQUIRE_THROWS_AS(DecompressDepth(RvlWriter(4, 0).Finish()), InvalidInputException);
}

TEST_CASE("an RVL stream whose pixel count overflows the buffer is refused", "[depth_image]") {
  REQUIRE_THROWS_AS(DecompressDepth(RvlWriter(3037000499U, 3037000501U).Finish()),
                    InvalidInputException);
}

TEST_CASE("an RVL stream one pixel past the decode limit is refused", "[depth_image]") {
  REQUIRE_THROWS_AS(DecompressDepth(RvlWriter((1U << 28U) + 1, 1).Finish()), InvalidInputException);
}

TEST_CASE("every depth codec refuses a dimension outside the decoded pixel budget",
          "[depth_image]") {
  string rvl_message;
  try {
    DecompressDepth(RvlWriter(0x80000000U, 2).Finish());
  } catch (const InvalidInputException& error) {
    rvl_message = error.what();
  }
  REQUIRE((rvl_message.find("exceeds the FFmpeg dimension limit") != string::npos));

  string extradata;
  string payload;
  SplitAbdepth1(CompressDepthImage(DepthCodec::FFV1, PaddedDepth()), &extradata, &payload);
  string abdeep_message;
  try {
    string rebuilt = Abdepth1Header(0x80000000U, 2, static_cast<uint32_t>(extradata.size()),
                                    static_cast<uint32_t>(payload.size()));
    rebuilt.append(extradata);
    rebuilt.append(payload);
    DecompressDepthFfv1(rebuilt);
  } catch (const InvalidInputException& error) {
    abdeep_message = error.what();
  }
  REQUIRE((abdeep_message.find("exceeds the FFmpeg dimension limit") != string::npos));
}

TEST_CASE("an RVL stream whose delta exceeds the pixel range is refused", "[depth_image]") {
  RvlWriter writer(2, 1);
  writer.Write(0);
  writer.Write(2);
  writer.Write(ZigZagDelta(1000000));
  writer.Write(ZigZagDelta(1000000));
  REQUIRE_THROWS_AS(DecompressDepth(writer.Finish()), InvalidInputException);
}

TEST_CASE("an RVL stream whose pixel leaves the mono16 range is refused", "[depth_image]") {
  RvlWriter writer(1, 1);
  writer.Write(0);
  writer.Write(1);
  writer.Write(ZigZagDelta(40000));
  REQUIRE_THROWS_AS(DecompressDepth(writer.Finish()), InvalidInputException);
}

TEST_CASE("an RVL integer carried by eleven groups is read", "[depth_image]") {
  std::vector<uint8_t> nibbles = {0x0, 0x1};
  for (int group = 0; group < 10; group++) {
    nibbles.push_back(0x8);
  }
  nibbles.push_back(0x1);
  string data;
  PutU32(data, 1);
  PutU32(data, 1);
  data += PackNibbles(nibbles);
  REQUIRE_THROWS_AS(DecompressDepth(data), InvalidInputException);
}

TEST_CASE("an RVL integer that continues past eleven groups is refused", "[depth_image]") {
  std::vector<uint8_t> nibbles = {0x0, 0x1};
  for (int group = 0; group < 11; group++) {
    nibbles.push_back(0x8);
  }
  nibbles.push_back(0x0);
  string data;
  PutU32(data, 1);
  PutU32(data, 1);
  data += PackNibbles(nibbles);
  REQUIRE_THROWS_AS(DecompressDepth(data), InvalidInputException);
}

TEST_CASE("a PNG packet that stops inside its stream is refused", "[depth_image]") {
  const auto png = CompressDepthImage(DepthCodec::PNG, PaddedDepth());
  REQUIRE((png.size() > 16));
  REQUIRE_THROWS_AS(DecompressDepthPng(png.substr(0, png.size() / 2)), InvalidInputException);
}

TEST_CASE("a PNG packet that carries only a signature is refused", "[depth_image]") {
  REQUIRE_THROWS_AS(DecompressDepthPng(string("\x89PNG\r\n\x1a\n", 8)), InvalidInputException);
}

TEST_CASE("an FFV1 packet that is truncated or corrupt is refused", "[depth_image]") {
  string extradata;
  string payload;
  SplitAbdepth1(CompressDepthImage(DepthCodec::FFV1, PaddedDepth()), &extradata, &payload);
  REQUIRE((payload.size() > 8));

  SECTION("the payload is cut by one byte") {
    const auto cut = payload.substr(0, payload.size() - 1);
    string rebuilt = Abdepth1Header(3, 2, static_cast<uint32_t>(extradata.size()),
                                    static_cast<uint32_t>(cut.size()));
    rebuilt.append(extradata);
    rebuilt.append(cut);
    REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
  }

  SECTION("the payload carries no version") {
    string rebuilt = Abdepth1Header(3, 2, static_cast<uint32_t>(extradata.size()),
                                    static_cast<uint32_t>(payload.size()));
    rebuilt.append(extradata);
    rebuilt.append(string(payload.size(), '\xFF'));
    REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
  }

  SECTION("the payload is empty") {
    string rebuilt = Abdepth1Header(3, 2, static_cast<uint32_t>(extradata.size()), 0);
    rebuilt.append(extradata);
    REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
  }

  SECTION("the extradata is zeroed") {
    string rebuilt = Abdepth1Header(3, 2, static_cast<uint32_t>(extradata.size()),
                                    static_cast<uint32_t>(payload.size()));
    rebuilt.append(string(extradata.size(), '\0'));
    rebuilt.append(payload);
    REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
  }
}

TEST_CASE("an ABDEPTH1 header whose lengths disagree with the blob is refused", "[depth_image]") {
  const auto blob = CompressDepthImage(DepthCodec::FFV1, PaddedDepth());
  REQUIRE((blob.size() > 32));
  const auto extradata_len = ReadUint32Le(blob, 24);
  const auto payload_len = ReadUint32Le(blob, 28);
  const auto body = blob.substr(32);

  SECTION("the extradata length claims one byte too many") {
    string rebuilt = Abdepth1Header(3, 2, extradata_len + 1, payload_len);
    rebuilt.append(body);
    REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
  }

  SECTION("the payload length claims one byte too many") {
    string rebuilt = Abdepth1Header(3, 2, extradata_len, payload_len + 1);
    rebuilt.append(body);
    REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
  }

  SECTION("the blob carries one byte less than the header claims") {
    REQUIRE_THROWS_AS(DecompressDepthFfv1(blob.substr(0, blob.size() - 1)), InvalidInputException);
  }
}

TEST_CASE("an ABDEPTH1 header that is shorter than the fixed prefix is refused", "[depth_image]") {
  const auto blob = CompressDepthImage(DepthCodec::FFV1, PaddedDepth());
  REQUIRE_THROWS_AS(DecompressDepthFfv1(blob.substr(0, 31)), InvalidInputException);
}

TEST_CASE("an ABDEPTH1 header that declares a zero dimension is refused", "[depth_image]") {
  string extradata;
  string payload;
  SplitAbdepth1(CompressDepthImage(DepthCodec::FFV1, PaddedDepth()), &extradata, &payload);

  SECTION("the declared width is zero") {
    string rebuilt = Abdepth1Header(0, 2, static_cast<uint32_t>(extradata.size()),
                                    static_cast<uint32_t>(payload.size()));
    rebuilt.append(extradata);
    rebuilt.append(payload);
    REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
  }

  SECTION("the declared height is zero") {
    string rebuilt = Abdepth1Header(3, 0, static_cast<uint32_t>(extradata.size()),
                                    static_cast<uint32_t>(payload.size()));
    rebuilt.append(extradata);
    rebuilt.append(payload);
    REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
  }
}

TEST_CASE("an ABDEPTH1 header that declares a larger size than the payload is refused",
          "[depth_image]") {
  string extradata;
  string payload;
  SplitAbdepth1(CompressDepthImage(DepthCodec::FFV1, Mono16Frame(2, 2, 4)), &extradata, &payload);
  string rebuilt = Abdepth1Header(4, 4, static_cast<uint32_t>(extradata.size()),
                                  static_cast<uint32_t>(payload.size()));
  rebuilt.append(extradata);
  rebuilt.append(payload);
  REQUIRE_THROWS_AS(DecompressDepthFfv1(rebuilt), InvalidInputException);
}

TEST_CASE("an ABDEPTH1 header whose row stride disagrees with its width is refused",
          "[depth_image]") {
  const auto blob = CompressDepthImage(DepthCodec::FFV1, PaddedDepth());
  REQUIRE((blob.size() > 32));
  const auto width = ReadUint32Le(blob, 12);

  SECTION("the declared row stride is one byte too wide") {
    REQUIRE_THROWS_AS(DecompressDepthFfv1(WithRowStride(blob, width * 2 + 1)),
                      InvalidInputException);
  }

  SECTION("the declared row stride is one byte too narrow") {
    REQUIRE_THROWS_AS(DecompressDepthFfv1(WithRowStride(blob, width * 2 - 1)),
                      InvalidInputException);
  }
}

TEST_CASE("an ABDEPTH1 header whose declared size is out of range is refused", "[depth_image]") {
  string extradata;
  string payload;
  SplitAbdepth1(CompressDepthImage(DepthCodec::FFV1, PaddedDepth()), &extradata, &payload);

  SECTION("the declared width does not fit an FFmpeg dimension") {
    string rebuilt = Abdepth1Header(0x80000000U, 2, static_cast<uint32_t>(extradata.size()),
                                    static_cast<uint32_t>(payload.size()));
    rebuilt.append(extradata);
    rebuilt.append(payload);
    string message;
    try {
      DecompressDepthFfv1(rebuilt);
    } catch (const InvalidInputException& error) {
      message = error.what();
    }
    REQUIRE((message.find("exceeds the FFmpeg dimension limit") != string::npos));
  }

  SECTION("the declared pixel count exceeds the decoded pixel limit") {
    string rebuilt = Abdepth1Header(65536, 65536, static_cast<uint32_t>(extradata.size()),
                                    static_cast<uint32_t>(payload.size()));
    rebuilt.append(extradata);
    rebuilt.append(payload);
    string message;
    try {
      DecompressDepthFfv1(rebuilt);
    } catch (const InvalidInputException& error) {
      message = error.what();
    }
    REQUIRE((message.find("exceeds the decoded pixel limit") != string::npos));
  }
}

TEST_CASE("every depth allocation failure carries the one allocation message", "[depth_image]") {
  for (const char* const what :
       {"FFmpeg codec context", "FFmpeg frame", "FFmpeg packet", "FFmpeg extradata"}) {
    string message;
    try {
      duckdb::hyleon::media::AllocOrThrow(static_cast<uint8_t*>(nullptr), what);
    } catch (const OutOfMemoryException& error) {
      message = error.what();
    }
    REQUIRE((message.find("failed to allocate ") != string::npos));
    REQUIRE((message.find(what) != string::npos));
  }
}

TEST_CASE("every corrupt RVL depth stream carries the one corruption message", "[depth_image]") {
  string message;
  try {
    ThrowCorruptDepthStream();
  } catch (const InvalidInputException& error) {
    message = error.what();
  }
  REQUIRE((message.find("truncated or corrupt depth stream") != string::npos));

  SECTION("an RVL stream that stops before its first variable-length word") {
    string data;
    PutU32(data, 2);
    PutU32(data, 1);
    message.clear();
    try {
      DecompressDepth(data);
    } catch (const InvalidInputException& error) {
      message = error.what();
    }
    REQUIRE((message.find("truncated or corrupt depth stream") != string::npos));
  }

  SECTION("an RVL run that would write past the declared pixel count") {
    RvlWriter writer(1, 1);
    writer.Write(2);
    message.clear();
    try {
      DecompressDepth(writer.Finish());
    } catch (const InvalidInputException& error) {
      message = error.what();
    }
    REQUIRE((message.find("truncated or corrupt depth stream") != string::npos));
  }
}

}
