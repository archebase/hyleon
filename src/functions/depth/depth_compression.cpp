#include "duckdb/hyleon/functions/depth/depth_compression.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/media/ffmpeg_support.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
using namespace ::hyleon::common::bytes;

namespace duckdb::hyleon::functions::depth {

void ThrowCorruptDepthStream() {
  throw InvalidInputException("truncated or corrupt depth stream");
}

void CheckDepthDimensions(DepthSize size, const char* what) {
  if (size.width == 0 || size.height == 0) {
    throw InvalidInputException("%s of %u x %u is not positive", what, size.width, size.height);
  }
  constexpr auto kMaxDepthDimension = static_cast<uint32_t>((std::numeric_limits<int32_t>::max)());
  if (size.width > kMaxDepthDimension || size.height > kMaxDepthDimension) {
    throw InvalidInputException("%s of %u x %u exceeds the FFmpeg dimension limit of %d", what,
                                size.width, size.height, (std::numeric_limits<int32_t>::max)());
  }
  duckdb::hyleon::media::CheckDecodedPixelBudget(
      {static_cast<int32_t>(size.width), static_cast<int32_t>(size.height)}, what);
}

void RequireDepthPixelBytes(DepthSize size, size_t bytes) {
  const uint64_t expected =
      duckdb::hyleon::media::CheckedDepthBytes(size.width, size.height, "depth");
  if (bytes != expected) {
    throw InvalidInputException("depth must hold width * height uint16 pixels");
  }
}

namespace {

using std::string;

constexpr int kNibblesPerWord = 8;

constexpr int kMaxVleGroups = 11;

constexpr int32_t kMaxPixelDelta =
    (std::numeric_limits<int16_t>::max)() - (std::numeric_limits<int16_t>::min)();

uint32_t ZigZag(int32_t delta) {
  return (static_cast<uint32_t>(delta) << 1U) ^ (0U - (static_cast<uint32_t>(delta) >> 31U));
}

int32_t UnZigZag(uint32_t code) {
  return static_cast<int32_t>((code >> 1U) ^ (0U - (code & 1U)));
}

class VleWriter {
public:
  void Write(uint32_t value) {
    do {
      uint32_t nibble = value & 0x7U;
      value >>= 3U;
      if (value != 0) {
        nibble |= 0x8U;
      }
      word_ = (word_ << 4U) | nibble;
      if (++nibbles_ == kNibblesPerWord) {
        words_.push_back(word_);
        word_ = 0;
        nibbles_ = 0;
      }
    } while (value != 0);
  }

  void Flush(string& out) const {
    for (uint32_t const word : words_) {
      WriteU32(out, word);
    }
    if (nibbles_ != 0) {
      WriteU32(out, word_ << (4U * (kNibblesPerWord - nibbles_)));
    }
  }

private:
  std::vector<uint32_t> words_;
  uint32_t word_ = 0;
  int nibbles_ = 0;
};

class VleReader {
public:
  explicit VleReader(std::string_view data_p) : data_(data_p) {}

  uint32_t Read() {
    uint32_t value = 0;
    int bits = 29;
    for (int group = 0; group + 1 < kMaxVleGroups; group++) {
      if (nibbles_ == 0) {
        LoadWord();
      }
      uint32_t const nibble = word_ & 0xf0000000U;
      value |= (nibble << 1U) >> static_cast<unsigned>(bits);
      word_ <<= 4U;
      nibbles_--;
      bits -= 3;
      if ((nibble & 0x80000000U) == 0) {
        return value;
      }
    }
    if (nibbles_ == 0) {
      LoadWord();
    }
    uint32_t const nibble = word_ & 0xf0000000U;
    word_ <<= 4U;
    nibbles_--;
    if ((nibble & 0xc0000000U) != 0) {
      throw InvalidInputException("depth stream carries an over-wide variable-length integer");
    }
    return value | ((nibble >> 28U) << 30U);
  }

private:
  void LoadWord() {
    if (pos_ + 4 > data_.size()) {
      ThrowCorruptDepthStream();
    }
    word_ = ReadU32(data_, pos_);
    pos_ += 4;
    nibbles_ = kNibblesPerWord;
  }

  std::string_view data_;
  size_t pos_ = 0;
  uint32_t word_ = 0;
  int nibbles_ = 0;
};

}

string CompressDepth(const string& depth, DepthSize size) {
  const uint32_t width = size.width;
  const uint32_t height = size.height;
  RequireDepthPixelBytes(size, depth.size());
  auto const count = static_cast<size_t>(depth.size() / 2);
  const auto bytes = std::string_view(depth);

  string out;
  out.reserve(depth.size());
  WriteU32(out, width);
  WriteU32(out, height);

  VleWriter writer;
  size_t i = 0;
  int16_t previous = 0;
  while (i < count) {
    size_t zeros = 0;
    while (i < count && static_cast<int16_t>(ReadU16(bytes, i * 2)) == 0) {
      zeros++;
      i++;
    }
    writer.Write(static_cast<uint32_t>(zeros));
    size_t nonzeros = 0;
    while (i + nonzeros < count && static_cast<int16_t>(ReadU16(bytes, (i + nonzeros) * 2)) != 0) {
      nonzeros++;
    }
    writer.Write(static_cast<uint32_t>(nonzeros));
    for (size_t j = 0; j < nonzeros; j++) {
      auto const current = static_cast<int16_t>(ReadU16(bytes, i * 2));
      i++;
      int32_t const delta = static_cast<int32_t>(current) - previous;
      writer.Write(ZigZag(delta));
      previous = current;
    }
  }
  writer.Flush(out);
  return out;
}

DepthImage DecompressDepth(const string& data) {
  if (data.size() < 8) {
    throw InvalidInputException("data must carry width and height");
  }
  DepthImage image;
  image.width = ReadU32(data, 0);
  image.height = ReadU32(data, 4);
  CheckDepthDimensions({image.width, image.height}, "depth image");
  uint64_t const declared = static_cast<uint64_t>(image.width) * image.height;
  auto const count = static_cast<size_t>(declared);
  duckdb::hyleon::media::ResizeFrameBuffer(image.pixels, image.width, image.height, 2,
                                           "depth image");
  char* const bytes = image.pixels.data();

  const std::string_view payload = std::string_view(data).substr(8);
  VleReader reader(payload);
  int16_t previous = 0;
  size_t i = 0;
  while (i < count) {
    uint32_t const zeros = reader.Read();
    if (zeros > count - i) {
      ThrowCorruptDepthStream();
    }
    for (uint32_t j = 0; j < zeros; j++) {
      WriteI16(bytes, i * 2, 0);
      i++;
    }
    if (i == count) {
      break;
    }
    uint32_t const nonzeros = reader.Read();
    if (nonzeros > count - i) {
      ThrowCorruptDepthStream();
    }
    for (uint32_t j = 0; j < nonzeros; j++) {
      int32_t const delta = UnZigZag(reader.Read());
      if (delta < -kMaxPixelDelta || delta > kMaxPixelDelta) {
        ThrowCorruptDepthStream();
      }
      int32_t const value = static_cast<int32_t>(previous) + delta;
      if (value < (std::numeric_limits<int16_t>::min)() ||
          value > (std::numeric_limits<int16_t>::max)()) {
        ThrowCorruptDepthStream();
      }
      previous = static_cast<int16_t>(value);
      WriteI16(bytes, i * 2, previous);
      i++;
    }
  }
  return image;
}

}
