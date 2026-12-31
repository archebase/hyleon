#include "hyleon/sql/functions/video_decode.hpp"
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
#include <cstdint>

#include "hyleon/media/ffmpeg_support.hpp"
#include "hyleon/media/resize_options.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_map>
using namespace hyleon::media;

namespace hyleon::sql {

using hyleon::media::AllocOrThrow;
using hyleon::media::AvFramePtr;
using hyleon::media::AvioBytes;
using hyleon::media::AvPacketPtr;
using hyleon::media::AvReadStatus;
using hyleon::media::AvReceiveStatus;
using hyleon::media::CheckAvCodec;
using hyleon::media::ConfigureFFmpegLogging;
using hyleon::media::ConvertFrameToPackedPlane;
using hyleon::media::EncodeFrameToMjpeg;
using hyleon::media::FormatContextState;
using hyleon::media::FormatFFmpegError;
using hyleon::media::NextPacket;
using hyleon::media::OpenDecoder;
using hyleon::media::OpenFormatContext;
using hyleon::media::PlaneFormat;
using hyleon::media::ReadAvioBytes;
using hyleon::media::ReceiveFrame;
using hyleon::media::SeekAvioBytes;

namespace {

bool AllTargetsDecoded(const unordered_map<int64_t, string>& decoded,
                       const vector<int64_t>& unique_indices, bool capture_all) {
  return !capture_all && decoded.size() == unique_indices.size();
}

string EncodeFrame(const AVFrame* frame, const string& encoding,
                   hyleon::media::ResizeOptions options) {
  const auto target = hyleon::media::FitWithin({frame->width, frame->height}, options.max_dim);
  hyleon::media::CheckDecodedPixelBudget(target, "failed to encode video frame");
  if (encoding == "jpeg") {
    return hyleon::media::EncodeFrameToMjpeg(frame, target,
                                             hyleon::media::MjpegQScaleFor(options.quality));
  }
  const auto plane_format = hyleon::media::PlaneFormat(encoding);
  if (plane_format == AV_PIX_FMT_NONE) {
    throw InvalidInputException("frame format %s is not one of jpeg, gray8, rgb8, mono16",
                                encoding);
  }
  return hyleon::media::ConvertFrameToPackedPlane(frame, target, plane_format);
}

void MaybeCaptureFrame(const AVFrame* frame, int64_t decoded_frame_index,
                       const unordered_set<int64_t>& target_lookup,
                       unordered_map<int64_t, string>& decoded_frames, bool capture_all,
                       const string& encoding, hyleon::media::ResizeOptions options) {
  if (!capture_all && target_lookup.find(decoded_frame_index) == target_lookup.end()) {
    return;
  }
  if (decoded_frames.find(decoded_frame_index) != decoded_frames.end()) {
    return;
  }
  decoded_frames.emplace(decoded_frame_index, EncodeFrame(frame, encoding, options));
}

struct FrameCaptureRequest {
  const unordered_set<int64_t>* target_lookup = nullptr;
  const vector<int64_t>* unique_indices = nullptr;
  bool capture_all = false;
  const string* encoding = nullptr;
  hyleon::media::ResizeOptions options{};
};

void DrainDecoder(AVCodecContext* decoder, AVFrame* frame, const FrameCaptureRequest& request,
                  int64_t& decoded_frame_index, unordered_map<int64_t, string>& decoded_frames) {
  while (true) {
    if (hyleon::media::ReceiveFrame(decoder, frame, "failed to decode video frame") !=
        hyleon::media::AvReceiveStatus::DATA) {
      return;
    }

    MaybeCaptureFrame(frame, decoded_frame_index, *request.target_lookup, decoded_frames,
                      request.capture_all, *request.encoding, request.options);
    av_frame_unref(frame);
    decoded_frame_index++;

    if (AllTargetsDecoded(decoded_frames, *request.unique_indices, request.capture_all)) {
      return;
    }
  }
}

}

namespace {

unordered_map<int64_t, string> DecodeFrameMap(const string& data,
                                              const vector<int64_t>& frame_indices,
                                              const string& container, const string& encoding,
                                              hyleon::media::ResizeOptions options) {
  const bool capture_all = frame_indices.empty();
  vector<int64_t> unique_indices = frame_indices;
  std::sort(unique_indices.begin(), unique_indices.end());
  unique_indices.erase(std::unique(unique_indices.begin(), unique_indices.end()),
                       unique_indices.end());

  unordered_set<int64_t> target_lookup;
  for (auto frame_index : unique_indices) {
    RequireNonNegativeFrameIndex(frame_index);
    target_lookup.insert(frame_index);
  }

  hyleon::media::AvioBytes input{const_data_ptr_cast(data.data()), data.size(), 0};
  hyleon::media::FormatContextState format_state;
  auto* format_context = hyleon::media::OpenFormatContext(
      {&input, hyleon::media::ReadAvioBytes, hyleon::media::SeekAvioBytes}, format_state,
      "failed to open fMP4 init segment and media fragment", "failed to read fMP4 stream info");

  int video_stream_index = -1;
  auto decoder_context =
      OpenDecoder(format_context, video_stream_index,
                  {"fMP4 media fragment does not contain a video stream",
                   "fMP4 media fragment carries no known decoder",
                   "failed to copy video codec parameters", "failed to open video decoder"});
  auto* decoder = decoder_context.get();

  hyleon::media::AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "FFmpeg packet"));
  hyleon::media::AvFramePtr const frame(AllocOrThrow(av_frame_alloc(), "FFmpeg video frame"));

  const FrameCaptureRequest request{&target_lookup, &unique_indices, capture_all, &encoding,
                                    options};

  unordered_map<int64_t, string> decoded_frames;
  decoded_frames.reserve(unique_indices.size());
  int64_t decoded_frame_index = 0;

  while (!AllTargetsDecoded(decoded_frames, unique_indices, capture_all)) {
    if (hyleon::media::NextPacket(format_context, packet.get(),
                                  "failed to read a " + container + " packet") ==
        hyleon::media::AvReadStatus::EndOfStream) {
      hyleon::media::CheckAvCodec(avcodec_send_packet(decoder, nullptr),
                                  "failed to flush video decoder");
      DrainDecoder(decoder, frame.get(), request, decoded_frame_index, decoded_frames);
      break;
    }

    if (packet->stream_index == video_stream_index) {
      const auto ret = avcodec_send_packet(decoder, packet.get());
      if (ret < 0) {
        av_packet_unref(packet.get());
        throw InvalidInputException("failed to send packet to video decoder: %s",
                                    hyleon::media::FormatFFmpegError(ret));
      }
      DrainDecoder(decoder, frame.get(), request, decoded_frame_index, decoded_frames);
    }
    av_packet_unref(packet.get());
  }

  if (!capture_all && !AllTargetsDecoded(decoded_frames, unique_indices, capture_all)) {
    throw InvalidInputException("requested frame index is outside the %s frame range", container);
  }
  return decoded_frames;
}

vector<int64_t> OrderedIndices(const unordered_map<int64_t, string>& frames) {
  vector<int64_t> indices;
  indices.reserve(frames.size());
  for (const auto& entry : frames) {
    indices.push_back(entry.first);
  }
  std::sort(indices.begin(), indices.end());
  return indices;
}

string JoinContainer(const string& init, const string& fragment) {
  if (init.empty()) {
    throw InvalidInputException("init segment must not be empty");
  }
  if (fragment.empty()) {
    throw InvalidInputException("media fragment must not be empty");
  }
  string combined;
  combined.reserve(init.size() + fragment.size());
  combined.append(init);
  combined.append(fragment);
  return combined;
}

}

vector<string> DecodeFmp4FramesToFormat(const string& init, const string& fragment,
                                        const vector<int64_t>& frame_indices,
                                        const string& encoding, int64_t max_dim, int32_t quality) {
  const hyleon::media::ResizeOptions options{max_dim, quality};
  hyleon::media::ValidateResizeOptions(options, true);
  hyleon::media::ConfigureFFmpegLogging();
  const auto data = JoinContainer(init, fragment);
  if (frame_indices.empty()) {
    return {};
  }
  auto frames = DecodeFrameMap(data, frame_indices, "fMP4", encoding, options);
  vector<string> result;
  result.reserve(frame_indices.size());
  for (auto frame_index : frame_indices) {
    result.push_back(frames.at(frame_index));
  }
  return result;
}

vector<string> DecodeH264FramesToFormat(const string& annexb, const vector<int64_t>& frame_indices,
                                        const string& encoding, int64_t max_dim, int32_t quality) {
  const hyleon::media::ResizeOptions options{max_dim, quality};
  hyleon::media::ValidateResizeOptions(options, true);
  hyleon::media::ConfigureFFmpegLogging();
  if (annexb.empty()) {
    throw InvalidInputException("H.264 data must not be empty");
  }
  if (frame_indices.empty()) {
    return {};
  }
  auto frames = DecodeFrameMap(annexb, frame_indices, "H.264", encoding, options);
  vector<string> result;
  result.reserve(frame_indices.size());
  for (auto frame_index : frame_indices) {
    result.push_back(frames.at(frame_index));
  }
  return result;
}

vector<string> DecodeH264FramesToJpeg(const string& annexb, const vector<int64_t>& frame_indices) {
  return DecodeH264FramesToFormat(annexb, frame_indices, "jpeg");
}

vector<DecodedVideoFrame> DecodeH264AllFrames(const string& annexb, const string& encoding) {
  hyleon::media::ConfigureFFmpegLogging();
  if (annexb.empty()) {
    throw InvalidInputException("H.264 data must not be empty");
  }
  auto frames = DecodeFrameMap(annexb, {}, "H.264", encoding, {});
  vector<DecodedVideoFrame> result;
  for (const auto frame_index : OrderedIndices(frames)) {
    result.push_back(DecodedVideoFrame{frame_index, frames.at(frame_index)});
  }
  return result;
}

void RequireNonNegativeFrameIndex(int64_t frame_index) {
  if (frame_index < 0) {
    throw InvalidInputException("frame_index must be zero or greater");
  }
}

void RequireNonNegativeFrameIndexes(const vector<int64_t>& frame_indices) {
  for (const auto frame_index : frame_indices) {
    RequireNonNegativeFrameIndex(frame_index);
  }
}

}
