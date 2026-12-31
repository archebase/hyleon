#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/media/resize_options.hpp"
#include "hyleon/types/hyleon_types.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
#include <array>
}

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>

namespace hyleon::media {

using duckdb::InvalidInputException;
using duckdb::IOException;
using duckdb::OutOfMemoryException;
using hyleon::common::HyleonDescribeCaughtException;
using hyleon::common::HyleonIsFatalException;
using std::string;

constexpr uint64_t kMaxDecodedPixels = 1ULL << 28U;

inline void CheckDecodedPixelBudget(ImageSize size, const char* what) {
  if (size.width <= 0 || size.height <= 0) {
    throw InvalidInputException("%s: the frame has no pixels (%d x %d)", what, size.width,
                                size.height);
  }
  const auto pixels = static_cast<uint64_t>(size.width) * static_cast<uint64_t>(size.height);
  if (pixels > kMaxDecodedPixels) {
    throw InvalidInputException("%s: %d x %d exceeds the decoded pixel limit of %llu", what,
                                size.width, size.height, kMaxDecodedPixels);
  }
}

template <class ALLOCATOR>
auto GuardAllocation(const char* what, const ALLOCATOR& allocator) -> decltype(allocator()) {
  try {
    return allocator();
  } catch (const std::bad_alloc&) {
    throw OutOfMemoryException("%s: the decoded pixels do not fit in memory", what);
  } catch (const std::length_error&) {
    throw OutOfMemoryException("%s: the decoded pixels do not fit in memory", what);
  }
}

inline void CheckDecodedBytes(uint64_t bytes, uint64_t limit, const char* what) {
  if (bytes > limit) {
    throw InvalidInputException("%s: %llu bytes exceed the %llu bytes the payload declares", what,
                                bytes, limit);
  }
}

inline uint64_t CheckedFrameBytes(uint64_t width, uint64_t height, uint64_t channels,
                                  const char* what) {
  if (width == 0 || height == 0 || channels == 0) {
    throw InvalidInputException("%s: %llu x %llu x %llu has no pixels", what, width, height,
                                channels);
  }
  if (width > kMaxDecodedPixels || height > kMaxDecodedPixels) {
    throw InvalidInputException("%s: %llu x %llu x %llu exceeds the decoded pixel limit of %llu",
                                what, width, height, channels, kMaxDecodedPixels);
  }
  const auto pixels = width * height;
  if (pixels > kMaxDecodedPixels || channels > kMaxDecodedPixels / pixels) {
    throw InvalidInputException("%s: %llu x %llu x %llu overflows the addressable frame buffer",
                                what, width, height, channels);
  }
  return pixels * channels;
}

inline uint64_t CheckedDepthBytes(uint32_t width, uint32_t height, const char* what) {
  return CheckedFrameBytes(width, height, 2, what);
}

template <class CONTAINER>
void ResizeFrameBuffer(CONTAINER& buffer, uint64_t width, uint64_t height, uint64_t channels,
                       const char* what) {
  const uint64_t bytes = CheckedFrameBytes(width, height, channels, what);
  if (bytes > static_cast<uint64_t>(buffer.max_size())) {
    throw OutOfMemoryException("%s: the %llu byte frame does not fit in memory", what, bytes);
  }
  GuardAllocation(what, [&] {
    buffer.resize(static_cast<size_t>(bytes));
    return 0;
  });
}

template <class CALLBACK>
auto GuardFailedAllocation(const char* what, const CALLBACK& callback) -> decltype(callback()) {
  try {
    return callback();
  } catch (const std::bad_alloc& error) {
    throw OutOfMemoryException("%s: %s", what, error.what());
  } catch (const std::length_error& error) {
    throw OutOfMemoryException("%s: %s", what, error.what());
  }
}

inline std::string& last_ffmpeg_callback_error() {
  static thread_local std::string reason;
  return reason;
}

template <class CALLBACK>
auto GuardAvCallback(int failure, const CALLBACK& callback) -> decltype(callback()) {
  try {
    return callback();
  } catch (const std::exception& error) {
    last_ffmpeg_callback_error() =
        std::string(error.what()) + (HyleonIsFatalException(error) ? " (fatal)" : " (recovered)");
    return static_cast<decltype(callback())>(failure);
  } catch (...) {
    last_ffmpeg_callback_error() =
        HyleonDescribeCaughtException("the ffmpeg callback failed without a reason");
    return static_cast<decltype(callback())>(failure);
  }
}

template <class CALLBACK>
void GuardAvCallback(const CALLBACK& callback) {
  GuardAvCallback(0, [&] {
    callback();
    return 0;
  });
}

inline void ConfigureFFmpegLogging() {
  static std::once_flag log_once;
  std::call_once(log_once, []() { av_log_set_level(AV_LOG_ERROR); });
}

inline string FormatFFmpegError(int code) {
  std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
  av_strerror(code, buffer.data(), buffer.size());
  return {buffer.data()};
}

enum class AvErrorKind : uint8_t { SUCCESS, OutOfMemory, STORAGE, CODEC };

inline AvErrorKind ClassifyAvError(int ret) {
  if (ret == AVERROR(ENOMEM)) {
    return AvErrorKind::OutOfMemory;
  }
  if (ret == AVERROR(EIO) || ret == AVERROR(ENOSPC) || ret == AVERROR(EDQUOT) ||
      ret == AVERROR(EACCES) || ret == AVERROR(EPERM)) {
    return AvErrorKind::STORAGE;
  }
  if (ret >= 0) {
    return AvErrorKind::SUCCESS;
  }
  return AvErrorKind::CODEC;
}

inline void CheckAv(int ret, const string& what) {
  switch (ClassifyAvError(ret)) {
    case AvErrorKind::SUCCESS:
      return;
    case AvErrorKind::OutOfMemory:
      throw OutOfMemoryException("%s: %s", what, FormatFFmpegError(ret));
    case AvErrorKind::STORAGE:
      throw IOException("%s: %s", what, FormatFFmpegError(ret));
    case AvErrorKind::CODEC:
      break;
  }
  throw InvalidInputException("%s: %s", what, FormatFFmpegError(ret));
}

inline void CheckAvCodec(int ret, const string& what) {
  switch (ClassifyAvError(ret)) {
    case AvErrorKind::SUCCESS:
      return;
    case AvErrorKind::OutOfMemory:
      throw OutOfMemoryException("%s: %s", what, FormatFFmpegError(ret));
    case AvErrorKind::STORAGE:
    case AvErrorKind::CODEC:
      break;
  }
  throw InvalidInputException("%s: %s", what, FormatFFmpegError(ret));
}

enum class AvReceiveStatus : uint8_t { DATA, NeedInput, EndOfStream };

inline AvReceiveStatus ClassifyReceiveResult(int ret, const char* what) {
  if (ret == AVERROR(EAGAIN)) {
    return AvReceiveStatus::NeedInput;
  }
  if (ret == AVERROR_EOF) {
    return AvReceiveStatus::EndOfStream;
  }
  CheckAv(ret, what);
  return AvReceiveStatus::DATA;
}

inline AvReceiveStatus ReceiveFrame(AVCodecContext* context, AVFrame* frame, const char* what) {
  return ClassifyReceiveResult(avcodec_receive_frame(context, frame), what);
}

inline AvReceiveStatus ReceivePacket(AVCodecContext* context, AVPacket* packet, const char* what) {
  return ClassifyReceiveResult(avcodec_receive_packet(context, packet), what);
}

enum class AvReadStatus : uint8_t { PACKET, EndOfStream };

inline int ReadPacket(AVFormatContext* format, AVPacket* packet, const string& what) {
  const auto ret = av_read_frame(format, packet);
  if (ret == AVERROR_EOF) {
    return -1;
  }
  if (ret < 0) {
    CheckAv(ret, what);
  }
  return ret;
}

inline AvReadStatus NextPacket(AVFormatContext* format, AVPacket* packet, const string& what) {
  return ReadPacket(format, packet, what) < 0 ? AvReadStatus::EndOfStream : AvReadStatus::PACKET;
}

inline void SeekFormatStart(AVFormatContext* format, const string& what) {
  const auto ret = av_seek_frame(format, -1, 0, AVSEEK_FLAG_BACKWARD);
  if (ret == AVERROR(EINVAL) || ret == AVERROR(EPERM)) {
    throw InvalidInputException("%s: the container cannot be rewound", what);
  }
  CheckAv(ret, what);
}

}
