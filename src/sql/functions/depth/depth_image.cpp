#include "hyleon/sql/functions/depth_image.hpp"
#include <array>
#include "hyleon/media/ffmpeg_frame.hpp"
#include "hyleon/media/ffmpeg_guard.hpp"
using namespace ::duckdb;
extern "C" {
#include <libavcodec/codec.h>
#include <libavcodec/codec_id.h>
#include <libavcodec/defs.h>
#include <libavcodec/packet.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
}
#include <string>
#include <utility>

#include "hyleon/sql/functions/depth_compression.hpp"

#include "duckdb/common/exception.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/media/camera_geometry.hpp"
#include "hyleon/types/hyleon_types.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <string_view>
using namespace hyleon::media;
using namespace hyleon::types;
using namespace ::hyleon::common;

namespace hyleon::sql {

namespace {

using hyleon::media::AllocOrThrow;
using hyleon::media::AvCodecContextPtr;
using hyleon::media::AvFramePtr;
using hyleon::media::AvPacketPtr;
using hyleon::media::AvReceiveStatus;
using hyleon::media::CheckAv;
using hyleon::media::CheckAvCodec;
using hyleon::media::CheckDecodedPixelBudget;
using hyleon::media::ConfigureFFmpegLogging;
using hyleon::media::GuardAvCallback;
using hyleon::media::ReceiveFrame;
using hyleon::media::ReceivePacket;
using std::string;

constexpr std::array<char, 8> kAbdepth1Magic = {'A', 'B', 'D', 'E', 'P', 'T', 'H', '1'};
constexpr size_t kAbdepth1HeaderSize = 32;
constexpr size_t kFfmpegLogLineSize = 1024;

void CopyRows(char* target, size_t target_stride, const char* source, size_t source_stride,
              size_t row_bytes, size_t rows) {
  if (target_stride == row_bytes && source_stride == row_bytes) {
    std::memcpy(target, source, row_bytes * rows);
    return;
  }
  if (rows == 0) {
    return;
  }
  const std::span<char> target_rows(target, (rows - 1) * target_stride + row_bytes);
  const std::span<const char> source_rows(source, (rows - 1) * source_stride + row_bytes);
  for (size_t y = 0; y < rows; y++) {
    std::memcpy(target_rows.subspan(y * target_stride, row_bytes).data(),
                source_rows.subspan(y * source_stride, row_bytes).data(), row_bytes);
  }
}

std::mutex& FfmpegCaptureMutex() {
  static std::mutex mutex;
  return mutex;
}

std::map<void*, string>& FfmpegCapturedErrors() {
  static std::map<void*, string> captured;
  return captured;
}

int& FfmpegCaptureUsers() {
  static int users = 0;
  return users;
}

string FormatFfmpegLogLine(const char* fmt, va_list args) {
  std::array<char, kFfmpegLogLineSize> line{};
  va_list args_copy;
  va_copy(args_copy, args);
  const int written = std::vsnprintf(line.data(), line.size(), fmt, args_copy);
  va_end(args_copy);
  if (written < 0) {
    return {};
  }
  return {line.data(), std::min(static_cast<size_t>(written), line.size() - 1)};
}

void StripFfmpegLogLineEnding(string& line) {
  line.resize(::hyleon::common::TrimTrailingNewlines(line).size());
}

bool RecordFfmpegLogLine(void* avcl, const char* fmt, va_list args) {
  const std::lock_guard<std::mutex> guard(FfmpegCaptureMutex());
  auto& captured = FfmpegCapturedErrors();
  auto entry = captured.find(avcl);
  if (entry == captured.end() || !entry->second.empty()) {
    return false;
  }
  string line = FormatFfmpegLogLine(fmt, args);
  if (line.empty()) {
    return true;
  }
  StripFfmpegLogLineEnding(line);
  entry->second = std::move(line);
  return true;
}

void CaptureFfmpegLog(void* avcl, int level, const char* fmt, va_list args) {
  GuardAvCallback([&] {
    if (level <= AV_LOG_ERROR && RecordFfmpegLogLine(avcl, fmt, args)) {
      return;
    }
    av_log_default_callback(avcl, level, fmt, args);
  });
}

class ScopedFfmpegErrorCapture {
public:
  explicit ScopedFfmpegErrorCapture(void* avcl) : avcl_(avcl) {
    const std::lock_guard<std::mutex> guard(FfmpegCaptureMutex());
    if (++FfmpegCaptureUsers() == 1) {
      av_log_set_callback(CaptureFfmpegLog);
    }
    FfmpegCapturedErrors()[avcl_] = string();
  }

  ~ScopedFfmpegErrorCapture() {
    const std::lock_guard<std::mutex> guard(FfmpegCaptureMutex());
    FfmpegCapturedErrors().erase(avcl_);
    if (--FfmpegCaptureUsers() == 0) {
      av_log_set_callback(av_log_default_callback);
    }
  }

  ScopedFfmpegErrorCapture(const ScopedFfmpegErrorCapture&) = delete;
  ScopedFfmpegErrorCapture& operator=(const ScopedFfmpegErrorCapture&) = delete;
  ScopedFfmpegErrorCapture(ScopedFfmpegErrorCapture&&) = delete;
  ScopedFfmpegErrorCapture& operator=(ScopedFfmpegErrorCapture&&) = delete;

  [[nodiscard]] bool HasError() const {
    const std::lock_guard<std::mutex> guard(FfmpegCaptureMutex());
    auto entry = FfmpegCapturedErrors().find(avcl_);
    return entry != FfmpegCapturedErrors().end() && !entry->second.empty();
  }

  [[nodiscard]] string Errors() const {
    const std::lock_guard<std::mutex> guard(FfmpegCaptureMutex());
    auto entry = FfmpegCapturedErrors().find(avcl_);
    return entry == FfmpegCapturedErrors().end() ? string() : entry->second;
  }

private:
  void* avcl_;
};

void SwapEndian16Into(const char* in, size_t bytes, char* out) {
  size_t const n = bytes / 2;
  const std::span<const char> input(in, bytes);
  const std::span<char> output(out, bytes);
  for (size_t i = 0; i < n; i++) {
    output[i * 2] = input[i * 2 + 1];
    output[i * 2 + 1] = input[i * 2];
  }
}

void SwapEndian16(const string& in, string& out) {
  out.resize(in.size());
  SwapEndian16Into(in.data(), in.size(), out.data());
}

string EncodeGray16(const string& depth, DepthSize size, AVCodecID codec_id, AVPixelFormat pix_fmt,
                    string* out_extradata, bool swap_bytes = false) {
  const uint32_t width = size.width;
  const uint32_t height = size.height;
  RequireDepthPixelBytes(size, depth.size());

  const AVCodec* const codec = avcodec_find_encoder(codec_id);
  if (codec == nullptr) {
    throw InvalidInputException("FFmpeg encoder is not available");
  }
  hyleon::media::AvCodecContextPtr context(
      AllocOrThrow(avcodec_alloc_context3(codec), "FFmpeg codec context"));
  context->codec_type = AVMEDIA_TYPE_VIDEO;
  context->codec_id = codec_id;
  context->pix_fmt = pix_fmt;
  context->width = static_cast<int>(width);
  context->height = static_cast<int>(height);
  context->time_base = AVRational{1, 1};
  context->gop_size = 1;
  hyleon::media::CheckAvCodec(avcodec_open2(context.get(), codec, nullptr),
                              "failed to open FFmpeg encoder");

  hyleon::media::AvFramePtr frame(AllocOrThrow(av_frame_alloc(), "FFmpeg frame"));
  frame->format = pix_fmt;
  frame->width = static_cast<int>(width);
  frame->height = static_cast<int>(height);
  hyleon::media::CheckAv(av_frame_get_buffer(frame.get(), 0),
                         "failed to allocate FFmpeg frame buffer");
  if (static_cast<size_t>(frame->linesize[0]) < static_cast<size_t>(width) * 2) {
    throw InvalidInputException("FFmpeg frame buffer is too small");
  }
  size_t const row_bytes = static_cast<size_t>(width) * 2;
  const auto frame_stride = static_cast<size_t>(frame->linesize[0]);
  if (swap_bytes && frame_stride == row_bytes) {
    SwapEndian16Into(depth.data(), row_bytes * height, char_ptr_cast(frame->data[0]));
  } else if (swap_bytes) {
    auto* target = char_ptr_cast(frame->data[0]);
    const std::span<const char> depth_rows(depth.data(), depth.size());
    const std::span<char> frame_rows(target, (height - 1) * frame_stride + row_bytes);
    for (size_t y = 0; y < height; y++) {
      SwapEndian16Into(depth_rows.subspan(y * row_bytes, row_bytes).data(), row_bytes,
                       frame_rows.subspan(y * frame_stride, row_bytes).data());
    }
  } else {
    CopyRows(char_ptr_cast(frame->data[0]), frame_stride, depth.data(), row_bytes, row_bytes,
             height);
  }

  hyleon::media::AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "FFmpeg packet"));
  hyleon::media::CheckAvCodec(avcodec_send_frame(context.get(), frame.get()),
                              "failed to send frame to FFmpeg encoder");
  if (hyleon::media::ReceivePacket(context.get(), packet.get(),
                                   "failed to receive packet from FFmpeg encoder") !=
      hyleon::media::AvReceiveStatus::DATA) {
    throw InternalException(
        "failed to receive packet from FFmpeg encoder: the encoder produced no packet");
  }

  if (out_extradata != nullptr && context->extradata != nullptr && context->extradata_size > 0) {
    out_extradata->assign(const_char_ptr_cast(context->extradata), context->extradata_size);
  }
  return {const_char_ptr_cast(packet->data), static_cast<size_t>(packet->size)};
}

void CheckDeclaredDepthSize(DepthSize size) {
  CheckDepthDimensions(size, "declared depth size");
}

void CheckDecodedDepthFrame(const AVFrame& frame) {
  hyleon::media::CheckDecodedPixelBudget({frame.width, frame.height}, "decoded depth frame");
}

DepthImage DecodeGray16(const string& data, const string& extradata, DepthSize size,
                        AVCodecID codec_id, AVPixelFormat pix_fmt) {
  const uint32_t width = size.width;
  const uint32_t height = size.height;
  if (data.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    throw InvalidInputException("a depth packet of %llu bytes is too large for FFmpeg",
                                data.size());
  }
  if (extradata.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    throw InvalidInputException("depth extradata of %llu bytes is too large for FFmpeg",
                                extradata.size());
  }
  const AVCodec* const codec = avcodec_find_decoder(codec_id);
  if (codec == nullptr) {
    throw InvalidInputException("FFmpeg decoder is not available");
  }
  hyleon::media::AvCodecContextPtr context(
      AllocOrThrow(avcodec_alloc_context3(codec), "FFmpeg codec context"));
  const ScopedFfmpegErrorCapture captured_errors(context.get());
  context->codec_type = AVMEDIA_TYPE_VIDEO;
  context->codec_id = codec_id;
  context->pix_fmt = pix_fmt;
  if (width != 0 && height != 0) {
    CheckDeclaredDepthSize(size);
    context->width = static_cast<int>(width);
    context->height = static_cast<int>(height);
  }
  if (!extradata.empty()) {
    context->extradata = static_cast<uint8_t*>(AllocOrThrow(
        av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE), "FFmpeg extradata"));
    std::memcpy(context->extradata, extradata.data(), extradata.size());
    context->extradata_size = static_cast<int>(extradata.size());
  }
  hyleon::media::CheckAvCodec(avcodec_open2(context.get(), codec, nullptr),
                              "failed to open FFmpeg decoder");

  hyleon::media::AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "FFmpeg packet"));
  hyleon::media::AvFramePtr frame(AllocOrThrow(av_frame_alloc(), "FFmpeg frame"));
  hyleon::media::CheckAv(av_new_packet(packet.get(), static_cast<int>(data.size())),
                         "failed to allocate FFmpeg packet");
  if (!data.empty()) {
    std::memcpy(packet->data, data.data(), data.size());
  }
  hyleon::media::CheckAvCodec(avcodec_send_packet(context.get(), packet.get()),
                              "failed to send packet to FFmpeg decoder");
  if (hyleon::media::ReceiveFrame(context.get(), frame.get(),
                                  "failed to receive frame from FFmpeg decoder") !=
      hyleon::media::AvReceiveStatus::DATA) {
    throw InvalidInputException(
        "failed to receive frame from FFmpeg decoder: the payload carries no complete frame");
  }

  if (frame->format != pix_fmt) {
    throw InvalidInputException("decoded depth frame is not 16-bit grayscale");
  }
  CheckDecodedDepthFrame(*frame);
  if (captured_errors.HasError()) {
    throw InvalidInputException("decoded depth payload is corrupt: %s",
                                captured_errors.Errors().c_str());
  }
  DepthImage image;
  image.width = static_cast<uint32_t>(frame->width);
  image.height = static_cast<uint32_t>(frame->height);
  hyleon::media::ResizeFrameBuffer(image.pixels, image.width, image.height, 2,
                                   "decoded depth frame");
  size_t const row = static_cast<size_t>(image.width) * 2;
  CopyRows(image.pixels.data(), row, const_char_ptr_cast(frame->data[0]),
           static_cast<size_t>(frame->linesize[0]), row, image.height);
  return image;
}

string BuildAbdepth1(DepthSize size, const string& extradata, const string& payload) {
  const uint32_t width = size.width;
  const uint32_t height = size.height;
  const auto extradata_length = MakeU32(extradata.size(), "ABDEPTH1 extradata bytes");
  const auto payload_length = MakeU32(payload.size(), "ABDEPTH1 payload bytes");
  string out;
  out.reserve(kAbdepth1HeaderSize + extradata.size() + payload.size());
  out.append(kAbdepth1Magic.data(), kAbdepth1Magic.size());
  out.push_back(static_cast<char>(1));
  out.push_back(static_cast<char>(1));
  out.push_back(static_cast<char>(1));
  out.push_back(static_cast<char>(0));
  WriteU32(out, width);
  WriteU32(out, height);
  WriteU32(out, width * 2);
  WriteU32(out, extradata_length);
  WriteU32(out, payload_length);
  out.append(extradata);
  out.append(payload);
  return out;
}

struct Abdepth1Header {
  uint32_t width;
  uint32_t height;
  uint32_t step;
  uint32_t extradata_len;
  uint32_t payload_len;
};

Abdepth1Header ParseAbdepth1(const string& data, string* extradata, string* payload) {
  if (data.size() < kAbdepth1HeaderSize) {
    throw InvalidInputException("ABDEPTH1 payload is shorter than its header");
  }
  if (!HasPrefix(data, std::string_view(kAbdepth1Magic.data(), kAbdepth1Magic.size()))) {
    throw InvalidInputException("ABDEPTH1 payload has a wrong magic");
  }
  auto const version = static_cast<uint8_t>(data[8]);
  auto const codec = static_cast<uint8_t>(data[9]);
  auto const pixfmt = static_cast<uint8_t>(data[10]);
  if (version != 1 || codec != 1 || pixfmt != 1) {
    throw InvalidInputException("ABDEPTH1 version, codec, or pixel format is unsupported");
  }
  Abdepth1Header header{};
  header.width = ReadU32(data, 12);
  header.height = ReadU32(data, 16);
  if (header.width == 0 || header.height == 0) {
    throw InvalidInputException("ABDEPTH1 declares an empty image size");
  }
  header.step = ReadU32(data, 20);
  if (header.step != static_cast<uint32_t>(header.width * 2)) {
    throw InvalidInputException(
        "ABDEPTH1 declares a row stride of %u bytes for a width of %u uint16 pixels", header.step,
        header.width);
  }
  header.extradata_len = ReadU32(data, 24);
  header.payload_len = ReadU32(data, 28);
  size_t const expected = kAbdepth1HeaderSize + header.extradata_len + header.payload_len;
  if (data.size() != expected) {
    throw InvalidInputException("ABDEPTH1 header lengths do not match the payload size");
  }
  std::string_view const bytes(data);
  extradata->assign(bytes.substr(kAbdepth1HeaderSize, header.extradata_len));
  payload->assign(bytes.substr(kAbdepth1HeaderSize + header.extradata_len, header.payload_len));
  return header;
}

}

string CompressDepthPng(const string& depth, DepthSize size) {
  hyleon::media::ConfigureFFmpegLogging();
  return EncodeGray16(depth, size, AV_CODEC_ID_PNG, AV_PIX_FMT_GRAY16BE, nullptr, true);
}

DepthImage DecompressDepthPng(const string& png) {
  hyleon::media::ConfigureFFmpegLogging();
  if (png.empty()) {
    throw InvalidInputException("PNG data must not be empty");
  }
  auto image =
      DecodeGray16(png, string(), MakeDepthSize(0, 0), AV_CODEC_ID_PNG, AV_PIX_FMT_GRAY16BE);
  string swapped;
  SwapEndian16(image.pixels, swapped);
  image.pixels = std::move(swapped);
  return image;
}

string CompressDepthFfv1(const string& depth, DepthSize size) {
  hyleon::media::ConfigureFFmpegLogging();
  string extradata;
  string const payload =
      EncodeGray16(depth, size, AV_CODEC_ID_FFV1, AV_PIX_FMT_GRAY16LE, &extradata);
  return BuildAbdepth1(size, extradata, payload);
}

DepthImage DecompressDepthFfv1(const string& abdepth1) {
  hyleon::media::ConfigureFFmpegLogging();
  string extradata;
  string payload;
  auto header = ParseAbdepth1(abdepth1, &extradata, &payload);
  return DecodeGray16(payload, extradata, MakeDepthSize(header.width, header.height),
                      AV_CODEC_ID_FFV1, AV_PIX_FMT_GRAY16LE);
}

namespace {

DepthImage DecodeWith(DepthCodec codec, const string& blob) {
  switch (codec) {
    case DepthCodec::RVL:
      return DecompressDepth(blob);
    case DepthCodec::PNG:
      return DecompressDepthPng(blob);
    case DepthCodec::FFV1:
      return DecompressDepthFfv1(blob);
  }
  throw InvalidInputException("unknown depth codec");
}

}

string CompressDepthImage(DepthCodec codec, const hyleon::types::ImageValue& image) {
  static_cast<void>(
      hyleon::media::RequireMono16Image(image, "depth image", image.encoding.c_str()));
  const auto plane = hyleon::types::ImagePlane(image);
  const auto size =
      MakeDepthSize(static_cast<uint32_t>(image.width), static_cast<uint32_t>(image.height));
  switch (codec) {
    case DepthCodec::RVL:
      return CompressDepth(plane, size);
    case DepthCodec::PNG:
      return CompressDepthPng(plane, size);
    case DepthCodec::FFV1:
      return CompressDepthFfv1(plane, size);
  }
  throw InvalidInputException("unknown depth codec");
}

hyleon::types::ImageValue DecompressDepthImage(DepthCodec codec, const string& blob) {
  const auto decoded = DecodeWith(codec, blob);
  if (decoded.width > static_cast<uint32_t>((std::numeric_limits<int32_t>::max)()) / 2) {
    throw InvalidInputException("depth image width of %s pixels overflows the row stride",
                                std::to_string(decoded.width));
  }
  return hyleon::media::MakeMono16Image(static_cast<int32_t>(decoded.width),
                                        static_cast<int32_t>(decoded.height), decoded.pixels);
}

}
