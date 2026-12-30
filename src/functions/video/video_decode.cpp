#include "duckdb/hyleon/functions/video/video_decode.hpp"
extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}
#include <cstdint>

#include "duckdb/hyleon/media/ffmpeg_support.hpp"
#include "duckdb/hyleon/media/resize_options.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_map>
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;

namespace duckdb::hyleon::functions::video {

using duckdb::hyleon::media::AllocOrThrow;
using duckdb::hyleon::media::AvFramePtr;
using duckdb::hyleon::media::AvioBytes;
using duckdb::hyleon::media::AvPacketPtr;
using duckdb::hyleon::media::AvReadStatus;
using duckdb::hyleon::media::AvReceiveStatus;
using duckdb::hyleon::media::CheckAvCodec;
using duckdb::hyleon::media::ConfigureFFmpegLogging;
using duckdb::hyleon::media::ConvertFrameToPackedPlane;
using duckdb::hyleon::media::EncodeFrameToMjpeg;
using duckdb::hyleon::media::FormatContextState;
using duckdb::hyleon::media::FormatFFmpegError;
using duckdb::hyleon::media::NextPacket;
using duckdb::hyleon::media::OpenDecoder;
using duckdb::hyleon::media::OpenFormatContext;
using duckdb::hyleon::media::PlaneFormat;
using duckdb::hyleon::media::ReadAvioBytes;
using duckdb::hyleon::media::ReceiveFrame;
using duckdb::hyleon::media::SeekAvioBytes;

namespace {

bool AllTargetsDecoded(const unordered_map<int64_t, string>& decoded,
                       const vector<int64_t>& unique_indices, bool capture_all) {
  return !capture_all && decoded.size() == unique_indices.size();
}

string EncodeFrame(const AVFrame* frame, const string& encoding,
                   duckdb::hyleon::media::ResizeOptions options) {
  const auto target =
      duckdb::hyleon::media::FitWithin({frame->width, frame->height}, options.max_dim);
  duckdb::hyleon::media::CheckDecodedPixelBudget(target, "failed to encode video frame");
  if (encoding == "jpeg") {
    return EncodeFrameToMjpeg(frame, target,
                              duckdb::hyleon::media::MjpegQScaleFor(options.quality));
  }
  const auto plane_format = PlaneFormat(encoding);
  if (plane_format == AV_PIX_FMT_NONE) {
    throw InvalidInputException("frame format %s is not one of jpeg, gray8, rgb8, mono16",
                                encoding);
  }
  return ConvertFrameToPackedPlane(frame, target, plane_format);
}

void MaybeCaptureFrame(const AVFrame* frame, int64_t decoded_frame_index,
                       const unordered_set<int64_t>& target_lookup,
                       unordered_map<int64_t, string>& decoded_frames, bool capture_all,
                       const string& encoding, duckdb::hyleon::media::ResizeOptions options) {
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
  duckdb::hyleon::media::ResizeOptions options{};
};

void DrainDecoder(AVCodecContext* decoder, AVFrame* frame, const FrameCaptureRequest& request,
                  int64_t& decoded_frame_index, unordered_map<int64_t, string>& decoded_frames) {
  while (true) {
    if (ReceiveFrame(decoder, frame, "failed to decode video frame") != AvReceiveStatus::DATA) {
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
                                              duckdb::hyleon::media::ResizeOptions options) {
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

  AvioBytes input{const_data_ptr_cast(data.data()), data.size(), 0};
  FormatContextState format_state;
  auto* format_context = OpenFormatContext({&input, ReadAvioBytes, SeekAvioBytes}, format_state,
                                           "failed to open fMP4 init segment and media fragment",
                                           "failed to read fMP4 stream info");

  int video_stream_index = -1;
  auto decoder_context =
      OpenDecoder(format_context, video_stream_index,
                  {"fMP4 media fragment does not contain a video stream",
                   "fMP4 media fragment carries no known decoder",
                   "failed to copy video codec parameters", "failed to open video decoder"});
  auto* decoder = decoder_context.get();

  AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "FFmpeg packet"));
  AvFramePtr const frame(AllocOrThrow(av_frame_alloc(), "FFmpeg video frame"));

  const FrameCaptureRequest request{&target_lookup, &unique_indices, capture_all, &encoding,
                                    options};

  unordered_map<int64_t, string> decoded_frames;
  decoded_frames.reserve(unique_indices.size());
  int64_t decoded_frame_index = 0;

  while (!AllTargetsDecoded(decoded_frames, unique_indices, capture_all)) {
    if (NextPacket(format_context, packet.get(), "failed to read a " + container + " packet") ==
        AvReadStatus::EndOfStream) {
      CheckAvCodec(avcodec_send_packet(decoder, nullptr), "failed to flush video decoder");
      DrainDecoder(decoder, frame.get(), request, decoded_frame_index, decoded_frames);
      break;
    }

    if (packet->stream_index == video_stream_index) {
      const auto ret = avcodec_send_packet(decoder, packet.get());
      if (ret < 0) {
        av_packet_unref(packet.get());
        throw InvalidInputException("failed to send packet to video decoder: %s",
                                    FormatFFmpegError(ret));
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
  const duckdb::hyleon::media::ResizeOptions options{max_dim, quality};
  duckdb::hyleon::media::ValidateResizeOptions(options, true);
  ConfigureFFmpegLogging();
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
  const duckdb::hyleon::media::ResizeOptions options{max_dim, quality};
  duckdb::hyleon::media::ValidateResizeOptions(options, true);
  ConfigureFFmpegLogging();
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
  ConfigureFFmpegLogging();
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
