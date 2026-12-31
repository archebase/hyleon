#include "hyleon/sql/functions/fmp4_encode.hpp"
#include <array>
#include "hyleon/media/ffmpeg_frame.hpp"
#include "hyleon/media/ffmpeg_guard.hpp"
#include "hyleon/media/ffmpeg_io.hpp"
using namespace ::duckdb;
extern "C" {
#include <libavcodec/codec.h>
#include <libavcodec/packet.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
}
#include <cerrno>
#include <cstdint>
#include <memory>
#include <string>

#include "hyleon/media/frame_rate.hpp"

#include "duckdb/common/exception.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

#include <cstring>
#include <span>
#include <string_view>
using namespace hyleon::media;
using namespace ::hyleon::common;

namespace hyleon::sql {

using hyleon::media::AllocOrThrow;
using hyleon::media::AvCodecContextPtr;
using hyleon::media::AvFramePtr;
using hyleon::media::AvIOContextPtr;
using hyleon::media::AvPacketPtr;
using hyleon::media::AvReceiveStatus;
using hyleon::media::AvSwsContextPtr;
using hyleon::media::CheckAv;
using hyleon::media::CheckAvCodec;
using hyleon::media::CheckedFrameBytes;
using hyleon::media::ConfigureFFmpegLogging;
using hyleon::media::GuardAvCallback;
using hyleon::media::ReceivePacket;

namespace {

constexpr int kIoBytes = 64 * 1024;

struct OutputFormatDeleter {
  void operator()(AVFormatContext* context) const {
    if (context != nullptr) {
      avformat_free_context(context);
    }
  }
};

struct DictionaryDeleter {
  void operator()(AVDictionary* entries) const {
    if (entries != nullptr) {
      av_dict_free(&entries);
    }
  }
};

using OutputFormatPtr = std::unique_ptr<AVFormatContext, OutputFormatDeleter>;
using DictionaryPtr = std::unique_ptr<AVDictionary, DictionaryDeleter>;

idx_t FragmentStart(const string& container) {
  idx_t offset = 0;
  while (offset + 8 <= container.size()) {
    const auto size = ReadBigEndianU32(container, static_cast<size_t>(offset));
    const auto type = std::string_view(container).substr(static_cast<size_t>(offset) + 4, 4);
    if (type == "moof") {
      return offset;
    }
    if (size < 8) {
      break;
    }
    offset += size;
  }
  throw InvalidInputException("fmp4: the muxed container carries no fragment");
}
int WriteToMemory(void* opaque, const uint8_t* buffer, int size) {
  return GuardAvCallback(AVERROR(ENOMEM), [&] {
    static_cast<string*>(opaque)->append(const_char_ptr_cast(buffer), static_cast<size_t>(size));
    return size;
  });
}

idx_t ChannelsOf(const string& encoding) {
  if (encoding == "rgb8") {
    return 3;
  }
  if (encoding == "gray8") {
    return 1;
  }
  throw InvalidInputException("fmp4: encoding %s is not one of rgb8, gray8", encoding);
}

struct FrameLayout {
  uint32_t width = 0;
  uint32_t height = 0;
  string encoding;
  idx_t channels = 0;
  bool color = false;
};

FrameLayout InspectFrames(const vector<EncodeImage>& images) {
  FrameLayout layout;
  layout.width = images[0].width;
  layout.height = images[0].height;
  layout.encoding = images[0].encoding;
  layout.channels = ChannelsOf(layout.encoding);
  layout.color = layout.channels == 3;
  for (const auto& image : images) {
    if (image.width != layout.width || image.height != layout.height) {
      throw InvalidInputException("fmp4: every frame of a run must have the same size");
    }
    if (image.encoding != layout.encoding) {
      throw InvalidInputException("fmp4: every frame of a run must have the same encoding");
    }
    const uint64_t expected = hyleon::media::CheckedFrameBytes(layout.width, layout.height,
                                                               layout.channels, "fmp4: a frame");
    if (image.data.size() != expected) {
      throw InvalidInputException("fmp4: a %ux%u %s frame holds %llu bytes, %llu given",
                                  layout.width, layout.height, layout.encoding.c_str(), expected,
                                  image.data.size());
    }
  }
  if (layout.color && (layout.width % 2 != 0 || layout.height % 2 != 0)) {
    throw InvalidInputException("fmp4: H.264 4:2:0 needs an even width and height, %ux%u given",
                                layout.width, layout.height);
  }
  return layout;
}

hyleon::media::AvCodecContextPtr OpenEncoder(const AVCodec* codec,
                                             const vector<EncodeImage>& images,
                                             const FrameLayout& layout,
                                             const Fmp4EncodeOptions& settings) {
  hyleon::media::AvCodecContextPtr context(
      AllocOrThrow(avcodec_alloc_context3(codec), "an fmp4 H.264 encoder"));
  context->width = static_cast<int>(layout.width);
  context->height = static_cast<int>(layout.height);
  context->pix_fmt = layout.color ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_GRAY8;
  context->time_base = AVRational{1, 1000000};
  context->gop_size = static_cast<int>(images.size());
  context->max_b_frames = 0;
  context->flags = static_cast<int>(static_cast<unsigned int>(context->flags) |
                                    static_cast<unsigned int>(AV_CODEC_FLAG_GLOBAL_HEADER));
  if (settings.bitrate_kbps > 0) {
    context->bit_rate = static_cast<int64_t>(settings.bitrate_kbps) * 1000;
  }
  hyleon::media::CheckAv(av_opt_set(context->priv_data, "preset", settings.preset.c_str(), 0),
                         "fmp4: cannot set the preset option");
  if (settings.bitrate_kbps == 0) {
    hyleon::media::CheckAv(
        av_opt_set(context->priv_data, "crf", std::to_string(settings.crf).c_str(), 0),
        "fmp4: cannot set the crf option");
  }
  if (settings.threads > 0) {
    hyleon::media::CheckAv(av_opt_set_int(context.get(), "threads", settings.threads, 0),
                           "fmp4: cannot set the threads option");
  }
  if (settings.keyint_min > 0) {
    hyleon::media::CheckAv(av_opt_set_int(context.get(), "keyint_min", settings.keyint_min, 0),
                           "fmp4: cannot set the keyint_min option");
  }
  if (!settings.scenecut) {
    hyleon::media::CheckAv(av_opt_set_int(context->priv_data, "sc_threshold", 0, 0),
                           "fmp4: cannot set the sc_threshold option");
  }
  double fps = settings.fps;
  if (fps <= 0) {
    fps = hyleon::media::FrameRateFromSpan(
        static_cast<int64_t>(images.size()),
        hyleon::media::TimeSpan::FromMicroseconds(images.back().pts_us - images.front().pts_us));
  }
  if (fps > 0) {
    context->framerate = hyleon::media::ToAvRational(fps);
  }
  hyleon::media::CheckAvCodec(avcodec_open2(context.get(), codec, nullptr),
                              "fmp4: cannot open the H.264 encoder");
  return context;
}

void WritePackets(AVCodecContext& context, AVFormatContext& format, AVStream& stream,
                  bool single_frame) {
  while (true) {
    hyleon::media::AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "an fmp4 packet"));
    if (hyleon::media::ReceivePacket(&context, packet.get(),
                                     "fmp4: cannot read a packet from the encoder") !=
        hyleon::media::AvReceiveStatus::DATA) {
      return;
    }
    if (single_frame && context.framerate.num > 0 && context.framerate.den > 0) {
      packet->duration = av_rescale_q(1, av_inv_q(context.framerate), context.time_base);
    }
    av_packet_rescale_ts(packet.get(), context.time_base, stream.time_base);
    packet->stream_index = stream.index;
    hyleon::media::CheckAv(av_interleaved_write_frame(&format, packet.get()),
                           "fmp4: cannot write a fragment");
  }
}

void EncodeFrame(AVCodecContext& context, AVFormatContext& format, AVStream& stream,
                 SwsContext* scaler, const EncodeImage& image, const FrameLayout& layout,
                 bool single_frame) {
  hyleon::media::AvFramePtr frame(AllocOrThrow(av_frame_alloc(), "an fmp4 frame"));
  frame->format = context.pix_fmt;
  frame->width = static_cast<int>(layout.width);
  frame->height = static_cast<int>(layout.height);
  frame->pts = image.pts_us;
  hyleon::media::CheckAv(av_frame_get_buffer(frame.get(), 32),
                         "fmp4: cannot allocate a frame buffer");
  if (layout.color) {
    std::array<const uint8_t*, AV_NUM_DATA_POINTERS> source{};
    source[0] = const_data_ptr_cast(image.data.data());
    std::array<int, AV_NUM_DATA_POINTERS> source_linesize{};
    source_linesize[0] = static_cast<int>(layout.width * layout.channels);
    const auto scaled = sws_scale(scaler, source.data(), source_linesize.data(), 0,
                                  static_cast<int>(layout.height), frame->data, frame->linesize);
    if (scaled <= 0) {
      throw InvalidInputException("fmp4: cannot convert a frame to 4:2:0");
    }
  } else {
    const auto stride = static_cast<size_t>(frame->linesize[0]);
    const auto row_bytes = static_cast<size_t>(layout.width) * layout.channels;
    if (row_bytes > stride) {
      throw InvalidInputException("fmp4: a frame row of " + std::to_string(row_bytes) +
                                  " byte(s) does not fit the " + std::to_string(stride) +
                                  " byte stride");
    }
    const auto needed =
        static_cast<size_t>(layout.height - 1) * static_cast<size_t>(layout.width) + row_bytes;
    if (image.data.size() < needed) {
      throw InvalidInputException("fmp4: the frame carries " + std::to_string(image.data.size()) +
                                  " byte(s) but its layout needs " + std::to_string(needed));
    }
    const std::span<char> target(char_ptr_cast(frame->data[0]), stride * layout.height);
    const std::span<const char> source(image.data.data(), image.data.size());
    for (uint32_t row = 0; row < layout.height; row++) {
      memcpy(target.subspan(row * stride, layout.width).data(),
             source.subspan(static_cast<size_t>(row) * layout.width, layout.width).data(),
             layout.width);
    }
  }
  hyleon::media::CheckAvCodec(avcodec_send_frame(&context, frame.get()),
                              "fmp4: cannot hand a frame to the encoder");
  WritePackets(context, format, stream, single_frame);
}

}

Fmp4Segment EncodeImagesAsFmp4(const vector<EncodeImage>& images,
                               const Fmp4EncodeOptions& settings) {
  if (images.empty()) {
    throw InvalidInputException("fmp4: an empty run cannot be encoded");
  }
  hyleon::media::ConfigureFFmpegLogging();

  const auto layout = InspectFrames(images);

  const auto* codec = avcodec_find_encoder_by_name("libx264");
  if (codec == nullptr) {
    throw InvalidInputException("fmp4: the build carries no H.264 encoder");
  }
  auto context = OpenEncoder(codec, images, layout, settings);

  string out;
  out.reserve(static_cast<size_t>(kIoBytes) * 4);
  auto io = hyleon::media::CreateAvIOContext(static_cast<size_t>(kIoBytes), 1, &out, nullptr,
                                             WriteToMemory, nullptr);

  AVFormatContext* raw_format = nullptr;
  hyleon::media::CheckAv(avformat_alloc_output_context2(&raw_format, nullptr, "mp4", nullptr),
                         "fmp4: cannot create the mp4 muxer");
  OutputFormatPtr format(raw_format);
  format->pb = io.get();
  format->flags = static_cast<int>(static_cast<unsigned int>(format->flags) |
                                   static_cast<unsigned int>(AVFMT_FLAG_CUSTOM_IO));
  AVStream* const stream =
      AllocOrThrow(avformat_new_stream(format.get(), nullptr), "an fmp4 video stream");
  stream->time_base = context->time_base;
  hyleon::media::CheckAv(avcodec_parameters_from_context(stream->codecpar, context.get()),
                         "fmp4: cannot describe the encoded stream");

  AVDictionary* raw_options = nullptr;
  hyleon::media::CheckAv(
      av_dict_set(&raw_options, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0),
      "fmp4: cannot set the movflags muxer option");
  const auto wrote_header = avformat_write_header(format.get(), &raw_options);
  const DictionaryPtr options(raw_options);
  hyleon::media::CheckAv(wrote_header, "fmp4: cannot write the init segment");

  hyleon::media::AvSwsContextPtr sws_context;
  if (layout.color) {
    sws_context.reset(
        AllocOrThrow(sws_getContext(static_cast<int>(layout.width), static_cast<int>(layout.height),
                                    AV_PIX_FMT_RGB24, static_cast<int>(layout.width),
                                    static_cast<int>(layout.height), AV_PIX_FMT_YUV420P,
                                    SWS_BILINEAR, nullptr, nullptr, nullptr),
                     "an fmp4 colour converter"));
  }

  const bool single_frame = images.size() == 1;
  for (const auto& image : images) {
    EncodeFrame(*context, *format, *stream, sws_context.get(), image, layout, single_frame);
  }
  hyleon::media::CheckAvCodec(avcodec_send_frame(context.get(), nullptr),
                              "fmp4: cannot flush the encoder");
  WritePackets(*context, *format, *stream, single_frame);

  hyleon::media::CheckAv(av_write_trailer(format.get()), "fmp4: cannot close the fragment");

  io.reset();
  format.reset();

  Fmp4Segment segment;
  const auto fragment_start = FragmentStart(out);
  segment.init = out.substr(0, fragment_start);
  segment.fragment = out.substr(fragment_start);
  segment.width = layout.width;
  segment.height = layout.height;
  segment.frames = static_cast<uint32_t>(images.size());
  return segment;
}

Fmp4Segment EncodeImagesAsFmp4(const vector<EncodeImage>& images, uint32_t bitrate_kbps) {
  Fmp4EncodeOptions settings;
  settings.bitrate_kbps = bitrate_kbps;
  return EncodeImagesAsFmp4(images, settings);
}

}
