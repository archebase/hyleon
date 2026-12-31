#pragma once

#include "hyleon/media/ffmpeg_guard.hpp"

namespace hyleon::media {

using duckdb::const_char_ptr_cast;
using duckdb::data_ptr_cast;
using duckdb::InternalException;
using duckdb::InvalidInputException;
using duckdb::OutOfMemoryException;
using hyleon::types::kMono16Encoding;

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
  constexpr AVPixelFormat kTargetFormat = AV_PIX_FMT_YUVJ420P;
  if (frame->width <= 0 || frame->height <= 0) {
    throw InvalidInputException("cannot encode the frame: the frame has no pixels");
  }
  CheckDecodedPixelBudget(target, "cannot encode the frame");
  const auto scaler = CreateFrameScaler(frame, target, kTargetFormat);

  AvFramePtr converted(AllocOrThrow(av_frame_alloc(), "FFmpeg converted frame"));
  converted->format = kTargetFormat;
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
  encoder->pix_fmt = kTargetFormat;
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

}
