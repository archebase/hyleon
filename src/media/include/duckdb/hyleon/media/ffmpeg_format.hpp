#pragma once

#include "duckdb/hyleon/media/ffmpeg_frame.hpp"
#include "duckdb/hyleon/media/ffmpeg_guard.hpp"
#include "duckdb/hyleon/media/ffmpeg_io.hpp"

namespace duckdb::hyleon::media {

struct FormatContextState {
  AvIOContextPtr avio_context;
  AvFormatContextPtr format_context;
};

inline AVFormatContext* OpenFormatContext(const AvioSource& source, FormatContextState& state,
                                          const string& open_error,
                                          const string& stream_info_error) {
  ConfigureFFmpegLogging();
  constexpr size_t kAvioBufferSize = 32768;
  state.avio_context =
      CreateAvIOContext(kAvioBufferSize, 0, source.opaque, source.read, nullptr, source.seek);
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

}
