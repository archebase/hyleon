#include "hyleon/sql/functions/image_decode.hpp"
#include "hyleon/media/ffmpeg_format.hpp"
#include "hyleon/media/ffmpeg_frame.hpp"
#include "hyleon/media/ffmpeg_guard.hpp"
#include "hyleon/media/ffmpeg_io.hpp"

using namespace ::duckdb;

extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}
#include <cstddef>
#include <cstdint>

#include "hyleon/media/ffmpeg_support.hpp"

#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/media/resize_options.hpp"
#include "hyleon/sql/functions/image_format.hpp"
#include "hyleon/types/hyleon_types.hpp"

#include "duckdb/common/exception.hpp"

using namespace hyleon::media;
using namespace hyleon::types;
using namespace ::hyleon::common;

namespace hyleon::sql {

namespace {

bool IsCompressed(const string& encoding) {
  return encoding == "jpeg" || encoding == "png" || encoding == "h264-annexb" ||
         encoding == "mjpeg";
}

hyleon::media::AvFramePtr DecodeFirstFrame(const string& data) {
  hyleon::media::AvioBytes reader{const_data_ptr_cast(data.data()), data.size(), 0};
  hyleon::media::FormatContextState format_state;
  auto* format = hyleon::media::OpenFormatContext(
      {&reader, hyleon::media::ReadAvioBytes, nullptr}, format_state,
      "cannot decode the image: open the stream", "cannot decode the image: read the stream");

  int stream_index = -1;
  auto codec_context = OpenDecoder(format, stream_index,
                                   {"cannot decode the image: the bytes carry no video stream",
                                    "cannot decode the image: the stream carries no known decoder",
                                    "cannot decode the image: configure the decoder",
                                    "cannot decode the image: open the decoder"},
                                   static_cast<int64_t>(hyleon::media::kMaxDecodedPixels),
                                   "cannot decode the image");

  hyleon::media::AvFramePtr frame(hyleon::media::AllocOrThrow(av_frame_alloc(), "FFmpeg frame"));
  hyleon::media::AvPacketPtr packet(
      hyleon::media::AllocOrThrow(av_packet_alloc(), "FFmpeg packet"));

  while (
      hyleon::media::NextPacket(format, packet.get(), "cannot decode the image: read the packet") ==
      hyleon::media::AvReadStatus::PACKET) {
    if (packet->stream_index != stream_index) {
      av_packet_unref(packet.get());
      continue;
    }
    hyleon::media::CheckAvCodec(avcodec_send_packet(codec_context.get(), packet.get()),
                                "cannot decode the image: feed the packet");
    av_packet_unref(packet.get());
    const auto received = hyleon::media::ReceiveFrame(codec_context.get(), frame.get(),
                                                      "cannot decode the image: read the frame");
    if (received == hyleon::media::AvReceiveStatus::NeedInput) {
      continue;
    }
    if (received == hyleon::media::AvReceiveStatus::EndOfStream) {
      break;
    }
    return frame;
  }
  const auto flush = avcodec_send_packet(codec_context.get(), nullptr);
  if (flush != 0 && flush != AVERROR_EOF) {
    hyleon::media::CheckAvCodec(flush, "cannot decode the image: flush the decoder");
  }
  for (;;) {
    const auto received = hyleon::media::ReceiveFrame(codec_context.get(), frame.get(),
                                                      "cannot decode the image: read the frame");
    if (received != hyleon::media::AvReceiveStatus::DATA) {
      break;
    }
    return frame;
  }
  throw InvalidInputException("cannot decode the image: the stream carried no frame");
}

string DecodeCompressedToPlane(const ImageValue& source, const string& encoding, int32_t& width,
                               int32_t& height) {
  auto frame = DecodeFirstFrame(string(ImageBytes(source), ImageByteCount(source)));
  if ((source.width != 0 && source.width != frame->width) ||
      (source.height != 0 && source.height != frame->height)) {
    throw InvalidInputException("IMAGE declares %d x %d but its %s payload decodes to %d x %d",
                                source.width, source.height, source.encoding, frame->width,
                                frame->height);
  }
  width = frame->width;
  height = frame->height;
  hyleon::media::CheckDecodedPixelBudget({width, height}, "cannot decode the image");
  return hyleon::media::ConvertFrameToPackedPlane(frame.get(), {width, height},
                                                  hyleon::media::PlaneFormat(encoding));
}

string GrayToPlane(const string& gray, const string& encoding) {
  if (encoding == "gray8") {
    return gray;
  }
  if (encoding == hyleon::types::kMono16Encoding) {
    string widened(gray.size() * 2, '\0');
    for (size_t index = 0; index < gray.size(); index++) {
      const auto value = static_cast<uint16_t>(static_cast<unsigned char>(gray[index]) * 257U);
      ::hyleon::common::WriteU16At(widened.data(), index * 2, value);
    }
    return widened;
  }
  if (encoding == "rgb8") {
    string rgb(gray.size() * 3, '\0');
    for (size_t index = 0; index < gray.size(); index++) {
      rgb[index * 3] = gray[index];
      rgb[index * 3 + 1] = gray[index];
      rgb[index * 3 + 2] = gray[index];
    }
    return rgb;
  }
  throw InvalidInputException("encoding %s is not a packed pixel plane", encoding);
}

string PackedToGray(const ImageValue& source) {
  auto plane = ImagePlane(source);
  if (source.encoding == "gray8") {
    return plane;
  }
  if (source.encoding == hyleon::types::kMono16Encoding) {
    string gray(plane.size() / 2, '\0');
    for (size_t index = 0; index < gray.size(); index++) {
      gray[index] = plane[index * 2 + 1];
    }
    return gray;
  }
  throw InvalidInputException("encoding %s cannot be narrowed to a grayscale plane",
                              source.encoding);
}

void CheckEncodedImageFormat(const string& data) {
  if (SniffEncodedImageFormat(data) == EncodedImageFormat::UNKNOWN) {
    throw InvalidInputException("image_resize expects a JPEG, PNG, or WebP image");
  }
}

}

string DecodeImageToPlane(const ImageValue& source, const string& encoding) {
  if (source.encoding == encoding) {
    if (BytesPerPixel(encoding) == 0) {
      return {ImageBytes(source), ImageByteCount(source)};
    }
    return ImagePlane(source);
  }
  const auto plane_format = hyleon::media::PlaneFormat(encoding);
  if (plane_format == AV_PIX_FMT_NONE) {
    throw InvalidInputException("encoding %s is not a packed pixel plane", encoding);
  }
  if (IsCompressed(source.encoding)) {
    int32_t width = source.width;
    int32_t height = source.height;
    return DecodeCompressedToPlane(source, encoding, width, height);
  }
  return GrayToPlane(PackedToGray(source), encoding);
}

GrayPlaneView DecodeImageToGrayView(const ImageValue& source) {
  const auto plane_bytes = static_cast<idx_t>(source.width) * static_cast<idx_t>(source.height);
  const char* const bytes = ImageBytes(source);
  if (source.encoding == "gray8" && bytes != nullptr && !source.is_bigendian &&
      source.step == source.width && ImageByteCount(source) >= plane_bytes) {
    GrayPlaneView view;
    view.data = bytes;
    view.size = plane_bytes;
    return view;
  }
  GrayPlaneView view;
  view.storage = DecodeImageToPlane(source, "gray8");
  view.data = view.storage.data();
  view.size = view.storage.size();
  return view;
}

string ResizeEncodedImage(const string& image, const ResizeOptions& options) {
  ValidateResizeOptions(options, false);
  CheckEncodedImageFormat(image);
  auto frame = DecodeFirstFrame(image);
  const auto target = FitWithin({frame->width, frame->height}, options.max_dim);
  hyleon::media::CheckDecodedPixelBudget(target, "cannot resize the image");
  if (target.width == frame->width && target.height == frame->height) {
    return image;
  }
  return hyleon::media::EncodeFrameToMjpeg(frame.get(), target, MjpegQScaleFor(options.quality));
}

}
