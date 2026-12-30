#include "duckdb/hyleon/functions/quality/video_probe.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
extern "C" {
#include <libavcodec/codec_id.h>
#include <libavcodec/packet.h>
#include <libavutil/error.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
}

#include "duckdb/hyleon/media/ffmpeg_support.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::quality {

using duckdb::hyleon::media::AllocOrThrow;
using duckdb::hyleon::media::AvioFile;
using duckdb::hyleon::media::AvPacketPtr;
using duckdb::hyleon::media::AvReadStatus;
using duckdb::hyleon::media::FormatContextState;
using duckdb::hyleon::media::FormatFFmpegError;
using duckdb::hyleon::media::NextPacket;
using duckdb::hyleon::media::OpenFormatContext;
using duckdb::hyleon::media::ReadAvioFile;
using duckdb::hyleon::media::SeekAvioFile;
using duckdb::hyleon::media::SeekFormatStart;

namespace {

struct VideoProbeBindData : TableFunctionData {
  std::vector<VideoProbeStream> rows;
};

struct VideoProbeGlobalState : GlobalTableFunctionState {
  idx_t offset = 0;
};

struct FrameCountOutcome {
  int status = AVERROR_EOF;
};

FrameCountOutcome CountPacketFrames(AVFormatContext* format, std::vector<VideoProbeStream>& rows,
                                    const std::vector<size_t>& pending) {
  FrameCountOutcome outcome;
  if (pending.empty()) {
    return outcome;
  }
  std::vector<int64_t> counts(pending.size(), 0);
  bool counted = false;
  bool rewound = true;
  try {
    SeekFormatStart(format, "video_probe cannot rewind the container");
  } catch (const InvalidInputException&) {
    rewound = false;
  }
  if (rewound) {
    AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "video_probe packet"));
    while (NextPacket(format, packet.get(), "video_probe cannot count the frames") ==
           AvReadStatus::PACKET) {
      for (size_t i = 0; i < pending.size(); i++) {
        if (rows[pending[i]].stream_index == packet->stream_index) {
          counts[i]++;
          break;
        }
      }
      av_packet_unref(packet.get());
    }
    counted = true;
  }
  for (size_t i = 0; i < pending.size(); i++) {
    if (counted) {
      rows[pending[i]].frame_count = counts[i];
    } else {
      rows[pending[i]].frame_count_unknown = true;
    }
  }
  return outcome;
}

}

std::vector<VideoProbeStream> ProbeVideoStreams(ClientContext& context, FileSystem& file_system,
                                                const std::string& path) {
  auto file = file_system.OpenFile(path, FileFlags::FILE_FLAGS_READ);
  const auto size = file->GetFileSize();
  if (size == 0) {
    throw InvalidInputException("video_probe needs a non-empty file, %s is empty", path);
  }
  AvioFile input;
  input.file = file.get();
  input.size = size;

  FormatContextState format_state;
  auto* format = OpenFormatContext({&input, ReadAvioFile, SeekAvioFile}, format_state,
                                   "video_probe cannot open " + path,
                                   "video_probe cannot read stream info from " + path);

  std::vector<VideoProbeStream> rows;
  std::vector<size_t> pending;
  std::span<AVStream* const> const streams(format->streams, format->nb_streams);
  for (unsigned int index = 0; index < format->nb_streams; index++) {
    auto* stream = streams[index];
    const auto* parameters = stream->codecpar;
    if (parameters->codec_type != AVMEDIA_TYPE_VIDEO) {
      continue;
    }
    VideoProbeStream row;
    row.stream_index = static_cast<int32_t>(index);
    row.codec = avcodec_get_name(parameters->codec_id);
    row.width = parameters->width;
    row.height = parameters->height;
    const auto* pixel_format = av_get_pix_fmt_name(static_cast<AVPixelFormat>(parameters->format));
    row.pixel_format = pixel_format == nullptr ? std::string() : std::string(pixel_format);
    const auto rate = av_guess_frame_rate(format, stream, nullptr);
    row.fps_unknown = rate.num <= 0 || rate.den <= 0;
    if (!row.fps_unknown) {
      row.fps = av_q2d(rate);
    }
    if (stream->duration != AV_NOPTS_VALUE) {
      row.duration_s = static_cast<double>(stream->duration) * av_q2d(stream->time_base);
    } else if (format->duration != AV_NOPTS_VALUE) {
      row.duration_s = static_cast<double>(format->duration) / AV_TIME_BASE;
    } else {
      row.duration_s_unknown = true;
    }
    if (stream->nb_frames > 0) {
      row.frame_count = stream->nb_frames;
    } else {
      pending.push_back(rows.size());
    }
    rows.push_back(std::move(row));
  }
  const auto outcome = CountPacketFrames(format, rows, pending);
  if (!pending.empty() && outcome.status != AVERROR_EOF) {
    DUCKDB_LOG_WARNING(context,
                       "video_probe: cannot count the frames of %s: FFmpeg returned %d (%s)", path,
                       outcome.status, FormatFFmpegError(outcome.status));
  }
  if (rows.empty()) {
    throw InvalidInputException("video_probe found no video stream in %s", path);
  }
  return rows;
}

namespace {

unique_ptr<FunctionData> VideoProbeBind(ClientContext& context, TableFunctionBindInput& input,
                                        vector<LogicalType>& return_types,
                                        vector<Identifier>& names) {
  if (input.inputs.empty() ||
      duckdb::hyleon::extension::Argument(input, 0, "VideoProbeBind").IsNull()) {
    throw InvalidInputException("video_probe needs a container path");
  }
  auto bind = make_uniq<VideoProbeBindData>();
  bind->rows =
      ProbeVideoStreams(context, FileSystem::GetFileSystem(context),
                        duckdb::hyleon::extension::ArgumentString(input, 0, "VideoProbeBind"));
  return_types = {LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::INTEGER,
                  LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::BIGINT,
                  LogicalType::DOUBLE,  LogicalType::DOUBLE};
  names = {"stream_index", "codec",       "width", "height",
           "pixel_format", "frame_count", "fps",   "duration_s"};
  return bind;
}

unique_ptr<GlobalTableFunctionState> VideoProbeInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<VideoProbeGlobalState>();
}

void VideoProbeExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                    DataChunk& output) {
  const auto& bind = input.bind_data->Cast<VideoProbeBindData>();
  auto& state = input.global_state->Cast<VideoProbeGlobalState>();
  idx_t produced = 0;
  while (produced < STANDARD_VECTOR_SIZE && state.offset < bind.rows.size()) {
    const auto& row = bind.rows[state.offset++];
    std::span<int32_t>(FlatVector::GetDataMutable<int32_t>(output.data[0]),
                       produced + 1)[produced] = row.stream_index;
    std::span<string_t>(FlatVector::GetDataMutable<string_t>(output.data[1]),
                        produced + 1)[produced] =
        StringVector::AddString(output.data[1], row.codec);
    std::span<int32_t>(FlatVector::GetDataMutable<int32_t>(output.data[2]),
                       produced + 1)[produced] = row.width;
    std::span<int32_t>(FlatVector::GetDataMutable<int32_t>(output.data[3]),
                       produced + 1)[produced] = row.height;
    std::span<string_t>(FlatVector::GetDataMutable<string_t>(output.data[4]),
                        produced + 1)[produced] =
        StringVector::AddString(output.data[4], row.pixel_format);
    std::span<int64_t>(FlatVector::GetDataMutable<int64_t>(output.data[5]),
                       produced + 1)[produced] = row.frame_count;
    std::span<double>(FlatVector::GetDataMutable<double>(output.data[6]), produced + 1)[produced] =
        row.fps;
    std::span<double>(FlatVector::GetDataMutable<double>(output.data[7]), produced + 1)[produced] =
        row.duration_s;
    if (row.frame_count_unknown) {
      FlatVector::ValidityMutable(output.data[5]).SetInvalid(produced);
    }
    if (row.fps_unknown) {
      FlatVector::ValidityMutable(output.data[6]).SetInvalid(produced);
    }
    if (row.duration_s_unknown) {
      FlatVector::ValidityMutable(output.data[7]).SetInvalid(produced);
    }
    produced++;
  }
  output.SetChildCardinality(produced);
}

}

void RegisterVideoProbe(ExtensionLoader& loader) {
  loader.RegisterFunction(TableFunction("video_probe", {LogicalType::VARCHAR}, VideoProbeExec,
                                        VideoProbeBind, VideoProbeInit));
}

}
