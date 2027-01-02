#pragma once

#include "hyleon/media/ffmpeg_format.hpp"
#include "hyleon/media/ffmpeg_frame.hpp"
#include "hyleon/media/ffmpeg_guard.hpp"
#include "hyleon/media/ffmpeg_io.hpp"

namespace hyleon::media {

using duckdb::InvalidInputException;

struct DecoderOpenErrors {
  const char* no_stream = nullptr;
  const char* no_decoder = nullptr;
  const char* copy_parameters = nullptr;
  const char* open = nullptr;
};

inline AvCodecContextPtr OpenDecoder(AVFormatContext* format_context, int& video_stream_index,
                                     const DecoderOpenErrors& errors, int64_t max_pixels = 0,
                                     const char* pixel_limit_what = nullptr) {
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
  if (max_pixels > 0) {
    if (codec_context->width > 0 && codec_context->height > 0) {
      CheckDecodedPixelBudget({codec_context->width, codec_context->height},
                              pixel_limit_what == nullptr ? errors.open : pixel_limit_what);
    }
    codec_context->max_pixels = max_pixels;
  }
  CheckAvCodec(avcodec_open2(codec_context.get(), decoder, nullptr), errors.open);
  return codec_context;
}

}
