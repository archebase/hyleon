#include "hyleon/sql/functions/image_decode.hpp"
#include "hyleon/types/hyleon_types.hpp"

extern "C" {
#include <libavcodec/packet.h>
}
#include <zconf.h>
#include <zlib.h>

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/media/ffmpeg_support.hpp"
#include "hyleon/sql/functions/image_format.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "catch.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/image_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

using namespace hyleon::media;
using namespace hyleon::types;
using namespace ::hyleon::common;
using namespace ::hyleon::testing;

namespace hyleon::sql {

using duckdb::Allocator;
using duckdb::const_uchar_ptr_cast;
using duckdb::StringValue;
using duckdb::StructValue;

namespace {

using ::hyleon::testing::ImageFrame;
using ::hyleon::testing::JpegDimensions;
using ::hyleon::testing::SampleJpeg;

struct FaultInjectingReader {
  const uint8_t* data = nullptr;
  size_t size = 0;
  size_t position = 0;
  size_t fail_offset = 0;
};

int ReadFaultInjecting(void* opaque, uint8_t* buffer, int buffer_size) {
  auto* reader = static_cast<FaultInjectingReader*>(opaque);
  if (reader->position >= reader->size) {
    return AVERROR_EOF;
  }
  if (reader->position >= reader->fail_offset) {
    return AVERROR(EIO);
  }
  return ReadAvioBytes(opaque, buffer, buffer_size);
}

string MakePng(int32_t width, int32_t height) {
  string pixels;
  pixels.reserve(static_cast<size_t>(height) * (1 + static_cast<size_t>(width) * 3));
  for (int32_t y = 0; y < height; y++) {
    pixels.push_back('\0');
    for (int32_t x = 0; x < width; x++) {
      pixels.push_back(static_cast<char>((x * 37 + y * 17) % 256));
      pixels.push_back(static_cast<char>((x * 11 + y * 53) % 256));
      pixels.push_back(static_cast<char>((x * 7 + y * 29) % 256));
    }
  }
  uLongf compressed_size = compressBound(static_cast<uLong>(pixels.size()));
  string compressed(compressed_size, '\0');
  REQUIRE((compress2(data_ptr_cast(compressed.data()), &compressed_size,
                     const_uchar_ptr_cast(pixels.data()), static_cast<uLong>(pixels.size()),
                     Z_DEFAULT_COMPRESSION) == Z_OK));
  compressed.resize(compressed_size);

  const auto write_be32 = ::hyleon::common::WriteBigEndianU32;
  string png("\x89PNG\r\n\x1a\n", 8);
  const auto append_chunk = [&png, &write_be32](const char* type, const string& payload) {
    write_be32(png, static_cast<uint32_t>(payload.size()));
    const auto crc_start = png.size();
    png.append(type, 4);
    png += payload;
    const auto crc = crc32(crc32(0, nullptr, 0),
                           const_uchar_ptr_cast(std::string_view(png).substr(crc_start).data()),
                           static_cast<uInt>(png.size() - crc_start));
    write_be32(png, static_cast<uint32_t>(crc));
  };
  string header;
  write_be32(header, static_cast<uint32_t>(width));
  write_be32(header, static_cast<uint32_t>(height));
  header.push_back(8);
  header.push_back(2);
  header.push_back(0);
  header.push_back(0);
  header.push_back(0);
  append_chunk("IHDR", header);
  append_chunk("IDAT", compressed);
  append_chunk("IEND", string());
  return png;
}

string MakeOversizedPng(int32_t width, int32_t height) {
  z_stream stream{};
  REQUIRE((deflateInit(&stream, Z_DEFAULT_COMPRESSION) == Z_OK));
  string row(1 + static_cast<size_t>(width), '\0');
  std::array<unsigned char, 65536> buffer{};
  string compressed;
  for (int32_t y = 0; y < height; y++) {
    stream.next_in = reinterpret_cast<Bytef*>(row.data());
    stream.avail_in = static_cast<uInt>(row.size());
    while (stream.avail_in > 0) {
      stream.next_out = buffer.data();
      stream.avail_out = buffer.size();
      if (deflate(&stream, Z_NO_FLUSH) != Z_OK) {
        FAIL("deflate failed while building the oversized PNG");
      }
      compressed.append(reinterpret_cast<const char*>(buffer.data()),
                        buffer.size() - stream.avail_out);
    }
  }
  stream.next_in = nullptr;
  stream.avail_in = 0;
  for (;;) {
    stream.next_out = buffer.data();
    stream.avail_out = buffer.size();
    const int status = deflate(&stream, Z_FINISH);
    if (status != Z_OK && status != Z_STREAM_END) {
      FAIL("deflate failed while finishing the oversized PNG");
    }
    compressed.append(reinterpret_cast<const char*>(buffer.data()),
                      buffer.size() - stream.avail_out);
    if (status == Z_STREAM_END) {
      break;
    }
  }
  deflateEnd(&stream);

  const auto write_be32 = ::hyleon::common::WriteBigEndianU32;
  string png("\x89PNG\r\n\x1a\n", 8);
  const auto append_chunk = [&png, &write_be32](const char* type, const string& payload) {
    write_be32(png, static_cast<uint32_t>(payload.size()));
    const auto crc_start = png.size();
    png.append(type, 4);
    png += payload;
    const auto crc = crc32(crc32(0, nullptr, 0),
                           const_uchar_ptr_cast(std::string_view(png).substr(crc_start).data()),
                           static_cast<uInt>(png.size() - crc_start));
    write_be32(png, static_cast<uint32_t>(crc));
  };
  string header;
  write_be32(header, static_cast<uint32_t>(width));
  write_be32(header, static_cast<uint32_t>(height));
  header.push_back(8);
  header.push_back(0);
  header.push_back(0);
  header.push_back(0);
  header.push_back(0);
  append_chunk("IHDR", header);
  append_chunk("IDAT", compressed);
  append_chunk("IEND", string());
  return png;
}

string MakeMono16Png(uint16_t value) {
  const string pixels = {0, static_cast<char>(value >> 8U), static_cast<char>(value & 0xFFU)};
  uLongf compressed_size = compressBound(static_cast<uLong>(pixels.size()));
  string compressed(compressed_size, '\0');
  REQUIRE((compress2(data_ptr_cast(compressed.data()), &compressed_size,
                     const_uchar_ptr_cast(pixels.data()), static_cast<uLong>(pixels.size()),
                     Z_DEFAULT_COMPRESSION) == Z_OK));
  compressed.resize(compressed_size);

  const auto write_be32 = ::hyleon::common::WriteBigEndianU32;
  string png("\x89PNG\r\n\x1a\n", 8);
  const auto append_chunk = [&png, &write_be32](const char* type, const string& payload) {
    write_be32(png, static_cast<uint32_t>(payload.size()));
    const auto crc_start = png.size();
    png.append(type, 4);
    png += payload;
    const auto crc = crc32(crc32(0, nullptr, 0),
                           const_uchar_ptr_cast(std::string_view(png).substr(crc_start).data()),
                           static_cast<uInt>(png.size() - crc_start));
    write_be32(png, static_cast<uint32_t>(crc));
  };
  string header;
  write_be32(header, 1);
  write_be32(header, 1);
  header.push_back(16);
  header.push_back(0);
  header.push_back(0);
  header.push_back(0);
  header.push_back(0);
  append_chunk("IHDR", header);
  append_chunk("IDAT", compressed);
  append_chunk("IEND", string());
  return png;
}

void RequireResizeRefused(const string& encoded, int32_t long_side, int32_t quality) {
  REQUIRE_THROWS_AS(ResizeEncodedImage(encoded, {long_side, quality}), InvalidInputException);
}

void RequireResizeOptionsRefused() {
  const auto jpeg = SampleJpeg();
  RequireResizeRefused(jpeg, 0, 85);
  RequireResizeRefused(jpeg, 32, -1);
  RequireResizeRefused(jpeg, 32, 101);
}

void RequireUnreadableResizeNamed() {
  try {
    ResizeEncodedImage("not an image", {64, 85});
    FAIL("bytes that are not an image were accepted");
  } catch (const InvalidInputException& error) {
    REQUIRE((string(error.what()).find("image_resize expects a JPEG, PNG, or WebP image") !=
             string::npos));
  }
}

}

TEST_CASE("a compressed image decodes into the requested plane", "[image_decode]") {
  auto source = ImageFrame("jpeg", SampleJpeg());
  REQUIRE(!source.data.empty());

  auto gray = DecodeImageToPlane(source, "gray8");
  auto rgb = DecodeImageToPlane(source, "rgb8");
  auto mono = DecodeImageToPlane(source, "mono16");

  REQUIRE(!gray.empty());
  REQUIRE((rgb.size() == gray.size() * 3));
  REQUIRE((mono.size() == gray.size() * 2));
}

TEST_CASE("a compressed colour image decodes into the requested RGB plane", "[image_decode]") {
  const auto png = MakePng(2, 1);
  const auto rgb = DecodeImageToPlane(ImageFrame("png", png), "rgb8");
  const string expected("\x00\x00\x00\x25\x0B\x07", 6);
  REQUIRE((rgb == expected));
}

TEST_CASE("a 16-bit compressed image keeps its mono16 sample", "[image_decode]") {
  const auto png = MakeMono16Png(0x1234);
  const auto plane = DecodeImageToPlane(ImageFrame("png", png), "mono16");
  REQUIRE((plane.size() == 2));
  REQUIRE((static_cast<unsigned char>(plane[0]) == 0x34));
  REQUIRE((static_cast<unsigned char>(plane[1]) == 0x12));
}

TEST_CASE("a compressed image must declare the frame size its payload decodes to",
          "[image_decode]") {
  auto source = ImageFrame("jpeg", SampleJpeg());
  const auto size = JpegDimensions(source.data);

  source.width = size.width;
  source.height = size.height;
  const auto plane = DecodeImageToPlane(source, "gray8");
  REQUIRE((plane.size() == static_cast<size_t>(size.width) * static_cast<size_t>(size.height)));

  source.width = size.width + 16;
  try {
    DecodeImageToPlane(source, "gray8");
    FAIL("an IMAGE that declares a wider frame than its payload was accepted");
  } catch (const InvalidInputException& error) {
    const auto message = string(error.what());
    REQUIRE((message.find("declares " + std::to_string(size.width + 16) + " x " +
                          std::to_string(size.height)) != string::npos));
    REQUIRE((message.find("decodes to " + std::to_string(size.width) + " x " +
                          std::to_string(size.height)) != string::npos));
  }

  source.width = size.width;
  source.height = size.height + 16;
  REQUIRE_THROWS_AS(DecodeImageToPlane(source, "gray8"), InvalidInputException);
}

TEST_CASE("a compressed image may leave either declared dimension unset", "[image_decode]") {
  auto source = ImageFrame("jpeg", SampleJpeg());
  const auto size = JpegDimensions(source.data);
  const auto expected = DecodeImageToPlane(source, "gray8");

  source.width = size.width;
  REQUIRE((DecodeImageToPlane(source, "gray8") == expected));

  source.width = 0;
  source.height = size.height;
  REQUIRE((DecodeImageToPlane(source, "gray8") == expected));
}

TEST_CASE("asking for the encoding the frame already has returns its bytes", "[image_decode]") {
  auto source = ImageFrame("jpeg", SampleJpeg());

  REQUIRE((DecodeImageToPlane(source, "jpeg") == source.data));

  const auto expected = source.data;
  DataChunk chunk;
  chunk.Initialize(Allocator::DefaultAllocator(), {ImageType()});
  chunk.SetChildCardinality(1);
  chunk.data[0].SetValue(0, MakeImage(source));
  const auto borrowed = ReadImage(chunk, 0, 0);
  REQUIRE(borrowed.BorrowsPayload());
  REQUIRE(borrowed.data.empty());
  const auto rebuilt = MakeImage(borrowed);
  REQUIRE((StringValue::Get(StructValue::GetChildren(rebuilt)[5]) == expected));
  REQUIRE((DecodeImageToPlane(borrowed, "jpeg") == expected));
}

TEST_CASE("a target encoding that is not a plane is refused", "[image_decode]") {
  auto source = ImageFrame("jpeg", SampleJpeg());

  REQUIRE_THROWS_AS(DecodeImageToPlane(source, "dng"), InvalidInputException);
}

TEST_CASE("image_resize shrinks a JPEG to the named long side", "[image_decode]") {
  const auto jpeg = SampleJpeg();
  const auto resized = ResizeEncodedImage(jpeg, {32, 85});
  REQUIRE((static_cast<unsigned char>(resized[0]) == 0xFF));
  REQUIRE((static_cast<unsigned char>(resized[1]) == 0xD8));
  const auto size = JpegDimensions(resized);
  REQUIRE((size.width == 32));
  REQUIRE((size.height == 32));
  REQUIRE((resized.size() < jpeg.size()));
}

TEST_CASE("image_resize shrinks a PNG and keeps its aspect ratio", "[image_decode]") {
  const auto png = MakePng(120, 80);
  const auto resized = ResizeEncodedImage(png, {60, 85});
  const auto size = JpegDimensions(resized);
  REQUIRE((size.width == 60));
  REQUIRE((size.height == 40));
}

TEST_CASE("image_resize leaves an image that already fits alone", "[image_decode]") {
  const auto jpeg = SampleJpeg();
  REQUIRE((ResizeEncodedImage(jpeg, {4096, 85}) == jpeg));
  REQUIRE((ResizeEncodedImage(SampleJpeg(), {64, 85}) == jpeg));
}

TEST_CASE("image_resize encodes at the quality it is given", "[image_decode]") {
  const auto png = MakePng(240, 180);
  const auto worst = ResizeEncodedImage(png, {120, 30});
  const auto better = ResizeEncodedImage(png, {120, 85});
  REQUIRE((worst.size() < better.size()));
}

TEST_CASE("image_resize refuses what it cannot read and options out of range", "[image_decode]") {
  RequireResizeRefused("not an image", 64, 85);
  RequireResizeOptionsRefused();
  RequireUnreadableResizeNamed();
}

TEST_CASE("a compressed image above the decoded pixel limit is refused before decoding",
          "[image_decode]") {
  const auto png = MakeOversizedPng(16385, 16384);
  REQUIRE_THROWS_AS(DecodeImageToPlane(ImageFrame("png", png), "gray8"), InvalidInputException);
  REQUIRE_THROWS_AS(ResizeEncodedImage(png, {64, 85}), InvalidInputException);
}

TEST_CASE("an encoded image format is sniffed from its magic bytes", "[image_decode]") {
  REQUIRE((SniffEncodedImageFormat(SampleJpeg()) == EncodedImageFormat::JPEG));
  REQUIRE((SniffEncodedImageFormat(MakePng(2, 1)) == EncodedImageFormat::PNG));
  REQUIRE((SniffEncodedImageFormat(string("RIFF\x00\x00\x00\x00WEBP", 12)) ==
           EncodedImageFormat::WEBP));

  REQUIRE((SniffEncodedImageFormat(string()) == EncodedImageFormat::UNKNOWN));
  REQUIRE((SniffEncodedImageFormat("not an image") == EncodedImageFormat::UNKNOWN));
  REQUIRE((SniffEncodedImageFormat(string("\xFF\xD8", 2)) == EncodedImageFormat::UNKNOWN));
  REQUIRE((SniffEncodedImageFormat(string("\x89PNG\r\n\x1a", 7)) == EncodedImageFormat::UNKNOWN));
  REQUIRE((SniffEncodedImageFormat(string("RIFF\x00\x00\x00\x00WEB", 11)) ==
           EncodedImageFormat::UNKNOWN));

  REQUIRE((string(EncodedImageMimeType(EncodedImageFormat::JPEG)) == "image/jpeg"));
  REQUIRE((string(EncodedImageMimeType(EncodedImageFormat::PNG)) == "image/png"));
  REQUIRE((string(EncodedImageMimeType(EncodedImageFormat::WEBP)) == "image/webp"));
}

TEST_CASE("a padded gray frame asked for its own encoding loses the row padding",
          "[image_decode]") {
  auto source =
      ImageFrame(3, 2, 5, "gray8", string("\x01\x02\x03\xAA\xAA\x04\x05\x06\xBB\xBB", 10));

  const auto plane = DecodeImageToPlane(source, "gray8");
  REQUIRE((plane.size() == 6));
  for (size_t index = 0; index < plane.size(); index++) {
    REQUIRE((static_cast<unsigned char>(plane[index]) == static_cast<unsigned char>(index + 1)));
  }

  auto packed = ImageFrame(2, 1, 4, "mono16", string("\x01\x01\x02\x02", 4));
  REQUIRE((DecodeImageToPlane(packed, "gray8") == string("\x01\x02", 2)));
}

TEST_CASE("a padded mono16 frame asked for its own encoding loses the row padding",
          "[image_decode]") {
  auto source =
      ImageFrame(2, 2, 6, "mono16", string("\x01\x00\x02\x00\xAA\xAA\x03\x00\x04\x00\xBB\xBB", 12));

  const auto plane = DecodeImageToPlane(source, "mono16");
  REQUIRE((plane.size() == 8));
  for (size_t index = 0; index < plane.size() / 2; index++) {
    REQUIRE(
        (static_cast<unsigned char>(plane[index * 2]) == static_cast<unsigned char>(index + 1)));
    REQUIRE((static_cast<unsigned char>(plane[index * 2 + 1]) == 0));
  }
}

TEST_CASE("a packed frame asked for its own encoding must carry a full set of rows",
          "[image_decode]") {
  auto source = ImageFrame(4, 2, 4, "gray8", string("\x01\x02\x03\x04\x05\x06", 6));

  REQUIRE_THROWS_AS(DecodeImageToPlane(source, "gray8"), InvalidInputException);
}

TEST_CASE("a packed frame asked for its own encoding must carry a positive size",
          "[image_decode]") {
  auto source = ImageFrame(0, 2, 0, "gray8", "");

  REQUIRE_THROWS_AS(DecodeImageToPlane(source, "gray8"), InvalidInputException);

  source.width = 4;
  source.height = -1;
  source.step = 4;
  source.data = string(8, '\0');
  REQUIRE_THROWS_AS(DecodeImageToPlane(source, "gray8"), InvalidInputException);
}

TEST_CASE("a frame whose width times height times channels wraps 32 bits is refused",
          "[image_decode]") {
  auto source = ImageFrame(8, 1024, 6, "mono16", string(16, '\0'));
  REQUIRE_THROWS_AS(DecodeImageToPlane(source, "mono16"), InvalidInputException);

  source.width = 65536;
  source.height = 65536;
  REQUIRE_THROWS_AS(DecodeImageToPlane(source, "mono16"), InvalidInputException);

  source.width = 65536;
  source.height = 65536;
  source.step = 0;
  source.data.clear();
  REQUIRE_THROWS_AS(DecodeImageToPlane(source, "mono16"), InvalidInputException);
}

TEST_CASE("a depth frame whose byte count wraps 32 bits is refused", "[image_decode]") {
  using hyleon::media::CheckedDepthBytes;
  using hyleon::media::ResizeFrameBuffer;

  REQUIRE((CheckedDepthBytes(2, 3, "test frame") == 12));
  REQUIRE_THROWS_AS(CheckedDepthBytes(0, 3, "test frame"), InvalidInputException);
  REQUIRE_THROWS_AS(CheckedDepthBytes(65536, 65536, "test frame"), InvalidInputException);
  REQUIRE_THROWS_AS(CheckedDepthBytes(65535, 65535, "test frame"), InvalidInputException);
  REQUIRE_THROWS_AS(CheckedDepthBytes(0xFFFFFFFFU, 1, "test frame"), InvalidInputException);

  string plane;
  ResizeFrameBuffer(plane, 2, 3, 2, "test frame");
  REQUIRE((plane.size() == 12));

  string wrapped;
  REQUIRE_THROWS_AS(ResizeFrameBuffer(wrapped, 65536, 65536, 2, "test frame"),
                    InvalidInputException);
  REQUIRE(wrapped.empty());
}

TEST_CASE("a readable stream reports its packet and then its end", "[image_decode]") {
  const auto jpeg = SampleJpeg();
  FaultInjectingReader reader{const_uchar_ptr_cast(jpeg.data()), jpeg.size(), 0, jpeg.size()};
  FormatContextState state;
  auto* format = OpenFormatContext({&reader, ReadFaultInjecting, nullptr}, state,
                                   "cannot read the image: open the stream",
                                   "cannot read the image: read the stream");
  const AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "FFmpeg packet"));

  REQUIRE((NextPacket(format, packet.get(), "cannot read the packet") == AvReadStatus::PACKET));
  av_packet_unref(packet.get());
  REQUIRE(
      (NextPacket(format, packet.get(), "cannot read the packet") == AvReadStatus::EndOfStream));
}

TEST_CASE("a storage that refuses every read is refused before any frame is decoded",
          "[image_decode]") {
  const auto jpeg = SampleJpeg();
  FaultInjectingReader reader{const_uchar_ptr_cast(jpeg.data()), jpeg.size(), 0, 0};
  FormatContextState state;

  REQUIRE_THROWS(OpenFormatContext({&reader, ReadFaultInjecting, nullptr}, state,
                                   "cannot read the image: open the stream",
                                   "cannot read the image: read the stream"));
}

TEST_CASE("an image that carries no frame still reports a missing frame", "[image_decode]") {
  REQUIRE_THROWS_AS(DecodeImageToPlane(ImageFrame("jpeg", string()), "gray8"),
                    InvalidInputException);
}

TEST_CASE("image_pixels returns the bytes of a SQL image that already carries the asked encoding",
          "[image_decode]") {
  ::hyleon::testing::EngineFixture fixture;
  const auto bytes = ::hyleon::testing::QueryRowsAsText(
      fixture.Session(),
      "SELECT hex(image_pixels({'width': 2, 'height': 1, 'step': 2, 'encoding': 'jpeg', "
      "'is_bigendian': false, 'data': '\\xFF\\xD8\\xFF\\xE0'::BLOB}, 'jpeg'))");
  REQUIRE((bytes.size() == 1));
  REQUIRE((bytes[0] == "FFD8FFE0"));
}

}
