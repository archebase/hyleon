#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "exception_classify.hpp"
#include "physical_ai_types.hpp"
#include "resize_options.hpp"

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

namespace duckdb::physical_ai {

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

enum class AvErrorKind : uint8_t { SUCCESS, OUT_OF_MEMORY, STORAGE, CODEC };

inline AvErrorKind ClassifyAvError(int ret) {
  if (ret == AVERROR(ENOMEM)) {
    return AvErrorKind::OUT_OF_MEMORY;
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
    case AvErrorKind::OUT_OF_MEMORY:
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
    case AvErrorKind::OUT_OF_MEMORY:
      throw OutOfMemoryException("%s: %s", what, FormatFFmpegError(ret));
    case AvErrorKind::STORAGE:
    case AvErrorKind::CODEC:
      break;
  }
  throw InvalidInputException("%s: %s", what, FormatFFmpegError(ret));
}

enum class AvReceiveStatus : uint8_t { DATA, NEED_INPUT, END_OF_STREAM };

inline AvReceiveStatus ClassifyReceiveResult(int ret, const char* what) {
  if (ret == AVERROR(EAGAIN)) {
    return AvReceiveStatus::NEED_INPUT;
  }
  if (ret == AVERROR_EOF) {
    return AvReceiveStatus::END_OF_STREAM;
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

enum class AvReadStatus : uint8_t { PACKET, END_OF_STREAM };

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
  return ReadPacket(format, packet, what) < 0 ? AvReadStatus::END_OF_STREAM : AvReadStatus::PACKET;
}

inline void SeekFormatStart(AVFormatContext* format, const string& what) {
  const auto ret = av_seek_frame(format, -1, 0, AVSEEK_FLAG_BACKWARD);
  if (ret == AVERROR(EINVAL) || ret == AVERROR(EPERM)) {
    throw InvalidInputException("%s: the container cannot be rewound", what);
  }
  CheckAv(ret, what);
}

template <class T>
T* AllocOrThrow(T* pointer, const char* what) {
  if (pointer == nullptr) {
    throw OutOfMemoryException("failed to allocate %s", what);
  }
  return pointer;
}

template <class T, void (*Release)(T**)>
struct AvDeleter {
  void operator()(T* pointer) const {
    if (pointer != nullptr) {
      Release(&pointer);
    }
  }
};

struct AvIOContextDeleter {
  void operator()(AVIOContext* context) const {
    if (context != nullptr) {
      auto* buffer = context->buffer;
      av_free(buffer);
      context->buffer = nullptr;
      avio_context_free(&context);
    }
  }
};

struct AvSwsContextDeleter {
  void operator()(SwsContext* context) const {
    if (context != nullptr) {
      sws_freeContext(context);
    }
  }
};

using AvFormatContextPtr =
    std::unique_ptr<AVFormatContext, AvDeleter<AVFormatContext, avformat_close_input>>;
using AvCodecContextPtr =
    std::unique_ptr<AVCodecContext, AvDeleter<AVCodecContext, avcodec_free_context>>;
using AvFramePtr = std::unique_ptr<AVFrame, AvDeleter<AVFrame, av_frame_free>>;
using AvPacketPtr = std::unique_ptr<AVPacket, AvDeleter<AVPacket, av_packet_free>>;
using AvIOContextPtr = std::unique_ptr<AVIOContext, AvIOContextDeleter>;
using AvSwsContextPtr = std::unique_ptr<SwsContext, AvSwsContextDeleter>;

struct AvBufferDeleter {
  void operator()(uint8_t* block) const {
    av_free(block);
  }
};

struct AvExtradataBlock {
  std::unique_ptr<uint8_t, AvBufferDeleter> block;
  size_t size = 0;
};

inline AVPixelFormat PlaneFormat(const string& encoding) {
  if (encoding == "gray8") {
    return AV_PIX_FMT_GRAY8;
  }
  if (encoding == "rgb8") {
    return AV_PIX_FMT_RGB24;
  }
  if (encoding == kMono16Encoding) {
    return AV_PIX_FMT_GRAY16LE;
  }
  return AV_PIX_FMT_NONE;
}

inline int SwsFlagsFor(ImageSize source, ImageSize target) {
  const bool scaled = source.width != target.width || source.height != target.height;
  return scaled ? SWS_LANCZOS : SWS_BILINEAR;
}

inline AvSwsContextPtr CreateFrameScaler(const AVFrame* frame, ImageSize target,
                                         AVPixelFormat format) {
  AvSwsContextPtr scaler(sws_getContext(
      frame->width, frame->height, static_cast<AVPixelFormat>(frame->format), target.width,
      target.height, format, SwsFlagsFor({frame->width, frame->height}, target), nullptr, nullptr,
      nullptr));
  AllocOrThrow(scaler.get(), "FFmpeg colour conversion context");
  return scaler;
}

inline string ConvertFrameToPackedPlane(const AVFrame* frame, ImageSize target,
                                        AVPixelFormat format) {
  CheckDecodedPixelBudget(target, "cannot convert the frame");
  const auto scaler = CreateFrameScaler(frame, target, format);
  const auto stride = av_image_get_linesize(format, target.width, 0);
  CheckAv(stride, "cannot convert the frame: measure the target plane");
  auto plane = GuardAllocation("cannot convert the frame", [&] {
    return string(static_cast<size_t>(stride) * static_cast<size_t>(target.height), '\0');
  });
  std::array<uint8_t*, 4> rows = {data_ptr_cast(plane.data()), nullptr, nullptr, nullptr};
  std::array<int, 4> strides = {stride, 0, 0, 0};
  CheckAv(sws_scale(scaler.get(), frame->data, frame->linesize, 0, frame->height, rows.data(),
                    strides.data()),
          "cannot convert the frame: scale the pixels");
  return plane;
}

inline string EncodeFrameToMjpeg(const AVFrame* frame, ImageSize target, int qscale) {
  constexpr AVPixelFormat TARGET_FORMAT = AV_PIX_FMT_YUVJ420P;
  if (frame->width <= 0 || frame->height <= 0) {
    throw InvalidInputException("cannot encode the frame: the frame has no pixels");
  }
  CheckDecodedPixelBudget(target, "cannot encode the frame");
  const auto scaler = CreateFrameScaler(frame, target, TARGET_FORMAT);

  AvFramePtr converted(AllocOrThrow(av_frame_alloc(), "FFmpeg converted frame"));
  converted->format = TARGET_FORMAT;
  converted->width = target.width;
  converted->height = target.height;
  converted->color_range = AVCOL_RANGE_JPEG;
  converted->quality = FF_QP2LAMBDA * qscale;
  CheckAv(av_frame_get_buffer(converted.get(), 32),
          "cannot encode the frame: allocate the converted frame");
  CheckAv(sws_scale(scaler.get(), frame->data, frame->linesize, 0, frame->height, converted->data,
                    converted->linesize),
          "cannot encode the frame: scale the pixels");

  const auto* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
  if (codec == nullptr) {
    throw InvalidInputException("cannot encode the frame: no MJPEG encoder is available");
  }
  AvCodecContextPtr encoder(AllocOrThrow(avcodec_alloc_context3(codec), "FFmpeg MJPEG encoder"));
  encoder->codec_type = AVMEDIA_TYPE_VIDEO;
  encoder->codec_id = AV_CODEC_ID_MJPEG;
  encoder->pix_fmt = TARGET_FORMAT;
  encoder->width = target.width;
  encoder->height = target.height;
  encoder->time_base = AVRational{1, 25};
  encoder->color_range = AVCOL_RANGE_JPEG;
  encoder->flags = static_cast<int>(static_cast<unsigned int>(encoder->flags) |
                                    static_cast<unsigned int>(AV_CODEC_FLAG_QSCALE));
  encoder->global_quality = FF_QP2LAMBDA * qscale;
  CheckAvCodec(avcodec_open2(encoder.get(), codec, nullptr),
               "cannot encode the frame: open the MJPEG encoder");

  AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "FFmpeg MJPEG packet"));
  CheckAvCodec(avcodec_send_frame(encoder.get(), converted.get()),
               "cannot encode the frame: feed the converted frame");
  if (ReceivePacket(encoder.get(), packet.get(),
                    "cannot encode the frame: read the encoded frame") != AvReceiveStatus::DATA) {
    throw InternalException("cannot encode the frame: the MJPEG encoder produced no packet");
  }
  return GuardAllocation("cannot encode the frame", [&] {
    return string(const_char_ptr_cast(packet->data), static_cast<size_t>(packet->size));
  });
}

struct AvioBytes {
  const uint8_t* data = nullptr;
  size_t size = 0;
  size_t position = 0;
};

inline int ReadAvioBytes(void* opaque, uint8_t* buffer, int buffer_size) {
  return GuardAvCallback(AVERROR(EIO), [&] {
    auto* input = static_cast<AvioBytes*>(opaque);
    const size_t remaining = input->size - input->position;
    if (remaining == 0) {
      return AVERROR_EOF;
    }
    const auto copied =
        static_cast<int>(std::min<size_t>(remaining, static_cast<size_t>(buffer_size)));
    std::memcpy(buffer,
                std::span(input->data, input->size)
                    .subspan(input->position, static_cast<size_t>(copied))
                    .data(),
                static_cast<size_t>(copied));
    input->position += static_cast<size_t>(copied);
    return copied;
  });
}

template <class T>
inline int64_t ResolveAvioSeekTarget(const T& input, int64_t offset, int whence) {
  const auto size = static_cast<int64_t>(input.size);
  int64_t target = 0;
  switch (whence) {
    case SEEK_SET:
      target = offset;
      break;
    case SEEK_CUR:
      target = static_cast<int64_t>(input.position) + offset;
      break;
    case SEEK_END:
      target = size + offset;
      break;
    default:
      return AVERROR(EINVAL);
  }
  if (target < 0 || target > size) {
    return AVERROR(EINVAL);
  }
  return target;
}

inline int64_t SeekAvioBytes(void* opaque, int64_t offset, int whence) {
  return GuardAvCallback(AVERROR(EINVAL), [&] {
    auto* input = static_cast<AvioBytes*>(opaque);
    if (whence == AVSEEK_SIZE) {
      return static_cast<int64_t>(input->size);
    }
    const auto target = ResolveAvioSeekTarget(*input, offset, whence);
    if (target < 0) {
      return target;
    }
    input->position = static_cast<size_t>(target);
    return target;
  });
}

struct AvioFile {
  FileHandle* file = nullptr;
  idx_t size = 0;
  idx_t position = 0;
};

inline int ReadAvioFile(void* opaque, uint8_t* buffer, int buffer_size) {
  return GuardAvCallback(AVERROR(EIO), [&] {
    auto* input = static_cast<AvioFile*>(opaque);
    if (buffer_size <= 0) {
      return 0;
    }
    if (input->position >= input->size) {
      return AVERROR_EOF;
    }
    const auto remaining = input->size - input->position;
    const auto request = std::min<idx_t>(remaining, static_cast<idx_t>(buffer_size));
    const auto read = input->file->Read(buffer, request);
    if (read <= 0) {
      return AVERROR(EIO);
    }
    input->position += static_cast<idx_t>(read);
    return static_cast<int>(read);
  });
}

inline int64_t SeekAvioFile(void* opaque, int64_t offset, int whence) {
  return GuardAvCallback(AVERROR(EINVAL), [&] {
    auto* input = static_cast<AvioFile*>(opaque);
    if (whence == AVSEEK_SIZE) {
      return static_cast<int64_t>(input->size);
    }
    const auto target = ResolveAvioSeekTarget(*input, offset, whence);
    if (target < 0) {
      return target;
    }
    input->file->Seek(static_cast<idx_t>(target));
    input->position = static_cast<idx_t>(target);
    return target;
  });
}

struct AvioSource {
  void* opaque = nullptr;
  int (*read)(void*, uint8_t*, int) = nullptr;
  int64_t (*seek)(void*, int64_t, int) = nullptr;
};

inline AvIOContextPtr CreateAvIOContext(size_t buffer_size, int write_flag, void* opaque,
                                        int (*read)(void*, uint8_t*, int),
                                        int (*write)(void*, const uint8_t*, int),
                                        int64_t (*seek)(void*, int64_t, int)) {
  auto* buffer =
      static_cast<unsigned char*>(AllocOrThrow(av_malloc(buffer_size), "FFmpeg AVIO buffer"));
  AvIOContextPtr context(avio_alloc_context(buffer, static_cast<int>(buffer_size), write_flag,
                                            opaque, read, write, seek));
  if (context == nullptr) {
    av_free(buffer);
    throw OutOfMemoryException("failed to allocate FFmpeg AVIO context");
  }
  return context;
}

struct FormatContextState {
  AvIOContextPtr avio_context;
  AvFormatContextPtr format_context;
};

inline AVFormatContext* OpenFormatContext(const AvioSource& source, FormatContextState& state,
                                          const string& open_error,
                                          const string& stream_info_error) {
  ConfigureFFmpegLogging();
  constexpr size_t AVIO_BUFFER_SIZE = 32768;
  state.avio_context =
      CreateAvIOContext(AVIO_BUFFER_SIZE, 0, source.opaque, source.read, nullptr, source.seek);
  if (source.seek != nullptr) {
    state.avio_context->seekable = AVIO_SEEKABLE_NORMAL;
  }

  state.format_context.reset(AllocOrThrow(avformat_alloc_context(), "FFmpeg format context"));
  state.format_context->pb = state.avio_context.get();
  state.format_context->flags =
      static_cast<int>(static_cast<unsigned int>(state.format_context->flags) |
                       static_cast<unsigned int>(AVFMT_FLAG_CUSTOM_IO));

  auto* context = state.format_context.release();
  const auto open_status = avformat_open_input(&context, nullptr, nullptr, nullptr);
  state.format_context.reset(context);
  CheckAv(open_status, open_error);

  CheckAv(avformat_find_stream_info(state.format_context.get(), nullptr), stream_info_error);
  return state.format_context.get();
}

struct DecoderOpenErrors {
  const char* no_stream = nullptr;
  const char* no_decoder = nullptr;
  const char* copy_parameters = nullptr;
  const char* open = nullptr;
};

inline AvCodecContextPtr OpenDecoder(AVFormatContext* format_context, int& video_stream_index,
                                     const DecoderOpenErrors& errors) {
  const AVCodec* decoder = nullptr;
  const auto stream_index =
      av_find_best_stream(format_context, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
  if (stream_index < 0) {
    throw InvalidInputException("%s", errors.no_stream);
  }
  if (decoder == nullptr) {
    throw InvalidInputException("%s", errors.no_decoder);
  }
  video_stream_index = stream_index;

  AvCodecContextPtr codec_context(
      AllocOrThrow(avcodec_alloc_context3(decoder), "FFmpeg decoder context"));
  const auto* const stream =
      std::span(format_context->streams,
                static_cast<size_t>(format_context->nb_streams))[static_cast<size_t>(stream_index)];
  CheckAvCodec(avcodec_parameters_to_context(codec_context.get(), stream->codecpar),
               errors.copy_parameters);
  CheckAvCodec(avcodec_open2(codec_context.get(), decoder, nullptr), errors.open);
  return codec_context;
}

}
