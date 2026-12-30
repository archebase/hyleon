#include "duckdb/hyleon/functions/video/mp4_copy.hpp"
extern "C" {
#include <libavcodec/codec_id.h>
#include <libavcodec/defs.h>
#include <libavcodec/packet.h>
#include <libavformat/avio.h>
#include <libavutil/mem.h>
}

#include "duckdb/hyleon/media/ffmpeg_support.hpp"
#include "duckdb/hyleon/media/frame_rate.hpp"
#include "hyleon/common/failure/exception_classify.hpp"

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/hyleon/extension/copy_options.hpp"
#include "duckdb/hyleon/media/h264_nal.hpp"
#include "duckdb/hyleon/media/h264_sps.hpp"
#include "duckdb/hyleon/storage/io_transfer.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/pgwire/temp_file.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::failure;
using namespace ::hyleon::pgwire;

namespace duckdb::hyleon::functions::video {

using duckdb::hyleon::extension::CopyOptionTable;
using duckdb::hyleon::media::AllocOrThrow;
using duckdb::hyleon::media::AvPacketPtr;
using duckdb::hyleon::media::CheckAv;
using duckdb::hyleon::media::H264FirstNalOfType;
using duckdb::hyleon::media::H264NalPayload;
using duckdb::hyleon::media::H264NalUnit;
using duckdb::hyleon::media::H264NalUnits;
using duckdb::hyleon::media::kH264NalTypeIdrSlice;
using duckdb::hyleon::media::kH264NalTypePps;
using duckdb::hyleon::media::kH264NalTypeSps;

namespace {

struct Mp4CopyBindData : public FunctionData {
  idx_t data_column = DConstants::INVALID_INDEX;
  int32_t fps = 30;

  [[nodiscard]] unique_ptr<FunctionData> Copy() const override {
    return make_uniq<Mp4CopyBindData>(*this);
  }

  [[nodiscard]] bool Equals(const FunctionData& other) const override {
    const auto& that = other.Cast<Mp4CopyBindData>();
    return data_column == that.data_column && fps == that.fps;
  }
};

struct Mp4CopyLocalState : public LocalFunctionData {};

struct Mp4CopyGlobalState : public GlobalFunctionData {
  Mp4CopyGlobalState() = default;
  std::string path;
  ::hyleon::pgwire::TempFile staged;
  AVFormatContext* format = nullptr;
  AVStream* stream = nullptr;
  int32_t fps = 30;
  int64_t frame_index = 0;
  bool header_written = false;
  bool key_frame_seen = false;

  ~Mp4CopyGlobalState() override {
    if (format != nullptr) {
      if ((static_cast<unsigned int>(format->oformat->flags) &
           static_cast<unsigned int>(AVFMT_NOFILE)) == 0 &&
          format->pb != nullptr) {
        avio_closep(&format->pb);
      }
      avformat_free_context(format);
      format = nullptr;
    }
  }
  Mp4CopyGlobalState(const Mp4CopyGlobalState&) = delete;
  Mp4CopyGlobalState& operator=(const Mp4CopyGlobalState&) = delete;
  Mp4CopyGlobalState(Mp4CopyGlobalState&&) = delete;
  Mp4CopyGlobalState& operator=(Mp4CopyGlobalState&&) = delete;
};

void CopyToTarget(FileSystem& fs, const std::string& source, const std::string& target) {
  HyleonRunOrTranslateFailure("cannot write " + target, [&] {
    auto input = fs.OpenFile(source, FileFlags::FILE_FLAGS_READ);
    auto output = duckdb::hyleon::storage::OpenExclusiveFile(fs, target);
    duckdb::hyleon::storage::CopyFileBytes(fs, *input, *output, target);
    output->Close();
  });
}
::hyleon::pgwire::TempFile StagedTempFile(ClientContext& context, const std::string& target) {
  auto& fs = FileSystem::GetFileSystem(context);
  std::string directory;
  ::hyleon::pgwire::ConfiguredTempDirectory(context, directory);
  if (directory.empty()) {
    const std::error_code standard_error = ::hyleon::pgwire::StandardTempDirectory(directory);
    if (standard_error || directory.empty()) {
      throw InvalidInputException("cannot write %s: no temporary directory is available", target);
    }
  }
  if (!fs.DirectoryExists(directory)) {
    fs.CreateDirectory(directory);
  }
  int descriptor = -1;
  std::string path;
  const std::error_code created =
      ::hyleon::pgwire::CreateTempFile(directory, "hyleon_mp4_", ".mp4", descriptor, path);
  if (created) {
    throw InvalidInputException("cannot write %s: no temporary file could be created in %s: %s",
                                target, directory, created.message());
  }
  return {path, descriptor};
}

std::string DecoderConfiguration(std::string_view sps, std::string_view pps) {
  if (sps.size() < 4) {
    throw InvalidInputException("the SPS is too short to describe the stream");
  }
  if (sps.size() > std::numeric_limits<uint16_t>::max()) {
    throw InvalidInputException(
        "the SPS of %llu bytes does not fit the 16-bit length of the mp4 decoder configuration",
        sps.size());
  }
  if (pps.size() > std::numeric_limits<uint16_t>::max()) {
    throw InvalidInputException(
        "the PPS of %llu bytes does not fit the 16-bit length of the mp4 decoder configuration",
        pps.size());
  }
  std::string record;
  record.push_back(1);
  record.push_back(sps[1]);
  record.push_back(sps[2]);
  record.push_back(sps[3]);
  record.push_back(static_cast<char>(0xFCU | 0x03U));
  record.push_back(static_cast<char>(0xE0U | 0x01U));
  WriteBigEndianU16(record, static_cast<uint16_t>(sps.size()));
  record.append(sps);
  record.push_back(1);
  WriteBigEndianU16(record, static_cast<uint16_t>(pps.size()));
  record.append(pps);
  return record;
}

std::string LengthPrefixed(std::string_view annexb, const std::vector<H264NalUnit>& units,
                           bool& is_key_frame) {
  std::string sample;
  sample.reserve(annexb.size());
  for (const auto& unit : units) {
    if (unit.type == kH264NalTypeSps || unit.type == kH264NalTypePps) {
      continue;
    }
    const auto bytes = H264NalPayload(annexb, unit);
    if (unit.type == kH264NalTypeIdrSlice) {
      is_key_frame = true;
    }
    WriteBigEndianU32(sample, static_cast<uint32_t>(bytes.size()));
    sample.append(bytes.data(), bytes.size());
  }
  return sample;
}

const CopyOptionTable& kMp4CopyOptions() {
  static const CopyOptionTable table = {
      {"fps", LogicalType::BIGINT},
  };
  return table;
}

void Mp4CopyOptions([[maybe_unused]] ClientContext& context, CopyOptionsInput& input) {
  kMp4CopyOptions().Register(input);
}

unique_ptr<FunctionData> Mp4CopyBind([[maybe_unused]] ClientContext& context,
                                     CopyFunctionBindInput& input, const vector<Identifier>& names,
                                     [[maybe_unused]] const vector<LogicalType>& sql_types) {
  auto bind = make_uniq<Mp4CopyBindData>();
  for (idx_t index = 0; index < names.size(); index++) {
    if (names[index] == "data") {
      bind->data_column = index;
      break;
    }
  }
  if (bind->data_column == DConstants::INVALID_INDEX) {
    throw InvalidInputException(
        "COPY FORMAT mp4 needs a data column: the query must select one named data");
  }
  const auto fps = duckdb::hyleon::extension::IntegerOption(input.info, "fps", 30);
  if (fps < 1) {
    throw InvalidInputException("fps must be at least 1, %lld given", fps);
  }
  if (fps > std::numeric_limits<int32_t>::max()) {
    throw InvalidInputException("fps must be at most %d, %lld given",
                                std::numeric_limits<int32_t>::max(), fps);
  }
  bind->fps = static_cast<int32_t>(fps);
  return bind;
}

unique_ptr<GlobalFunctionData> Mp4CopyInitGlobal(ClientContext& context, FunctionData& data,
                                                 const string& file_path) {
  auto& bind = data.Cast<Mp4CopyBindData>();
  auto state = make_uniq<Mp4CopyGlobalState>();
  state->fps = bind.fps;
  state->path = file_path;
  state->staged = StagedTempFile(context, file_path);
  state->staged.Close();

  AVFormatContext* format = nullptr;
  CheckAv(avformat_alloc_output_context2(&format, nullptr, "mp4", state->staged.Path().c_str()),
          "cannot create the mp4 muxer");
  AllocOrThrow(format, "an mp4 muxer");
  state->format = format;
  state->stream = AllocOrThrow(avformat_new_stream(format, nullptr), "an mp4 video stream");
  state->stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
  state->stream->codecpar->codec_id = AV_CODEC_ID_H264;
  state->stream->time_base = duckdb::hyleon::media::ToWholeFpsAvRational(bind.fps);
  return state;
}

void StartFile(Mp4CopyGlobalState& state, std::string_view sps, std::string_view pps) {
  const auto record = DecoderConfiguration(sps, pps);
  state.stream->codecpar->extradata =
      AllocOrThrow(static_cast<uint8_t*>(av_mallocz(record.size() + AV_INPUT_BUFFER_PADDING_SIZE)),
                   "an mp4 decoder configuration");
  std::memcpy(state.stream->codecpar->extradata, record.data(), record.size());
  state.stream->codecpar->extradata_size = static_cast<int>(record.size());
  const auto size = duckdb::hyleon::media::ParseH264SpsDimensions(sps);
  state.stream->codecpar->width = size.width;
  state.stream->codecpar->height = size.height;

  if ((static_cast<unsigned int>(state.format->oformat->flags) &
       static_cast<unsigned int>(AVFMT_NOFILE)) == 0) {
    CheckAv(avio_open(&state.format->pb, state.staged.Path().c_str(), AVIO_FLAG_WRITE),
            "cannot write " + state.path);
  }
  CheckAv(avformat_write_header(state.format, nullptr), "cannot write " + state.path);
  state.header_written = true;
}

void Mp4CopySink([[maybe_unused]] ExecutionContext& context, FunctionData& data,
                 GlobalFunctionData& global, [[maybe_unused]] LocalFunctionData& local,
                 DataChunk& input) {
  auto& bind = data.Cast<Mp4CopyBindData>();
  auto& state = global.Cast<Mp4CopyGlobalState>();
  const duckdb::hyleon::types::StringColumnReader payload_reader(input.data[bind.data_column]);
  for (idx_t row = 0; row < input.size(); row++) {
    const auto annexb = payload_reader.Get(row);
    if (annexb.empty()) {
      continue;
    }
    const auto units = H264NalUnits(annexb);
    if (units.empty()) {
      throw InvalidInputException("an access unit must hold at least one NAL unit");
    }

    if (!state.header_written) {
      const auto* sps_unit = H264FirstNalOfType(units, kH264NalTypeSps);
      const auto* pps_unit = H264FirstNalOfType(units, kH264NalTypePps);
      if (sps_unit == nullptr || pps_unit == nullptr) {
        throw InvalidInputException(
            "the first access unit must carry the SPS and the PPS that the file declares");
      }
      StartFile(state, H264NalPayload(annexb, *sps_unit), H264NalPayload(annexb, *pps_unit));
    }

    bool key_frame = false;
    const auto sample = LengthPrefixed(annexb, units, key_frame);
    if (sample.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
      throw InvalidInputException("an access unit of %llu bytes is too large for an mp4 sample",
                                  sample.size());
    }
    AvPacketPtr packet(AllocOrThrow(av_packet_alloc(), "an mp4 packet"));
    CheckAv(av_new_packet(packet.get(), static_cast<int>(sample.size())),
            "cannot allocate an mp4 packet");
    if (!sample.empty()) {
      std::memcpy(packet->data, sample.data(), sample.size());
    }
    packet->pts = state.frame_index;
    packet->dts = state.frame_index;
    packet->stream_index = state.stream->index;
    if (key_frame) {
      packet->flags = static_cast<int>(static_cast<unsigned int>(packet->flags) |
                                       static_cast<unsigned int>(AV_PKT_FLAG_KEY));
    }
    av_packet_rescale_ts(packet.get(), duckdb::hyleon::media::ToWholeFpsAvRational(state.fps),
                         state.stream->time_base);
    const auto written = av_interleaved_write_frame(state.format, packet.get());
    if (written < 0) {
      CheckAv(written, "cannot write " + state.path);
    }
    state.frame_index++;
  }
}

void Mp4CopyCombine([[maybe_unused]] ExecutionContext& context, [[maybe_unused]] FunctionData& data,
                    [[maybe_unused]] GlobalFunctionData& global,
                    [[maybe_unused]] LocalFunctionData& local) {}

void Mp4CopyFinalize(ClientContext& context, [[maybe_unused]] FunctionData& data,
                     GlobalFunctionData& global) {
  auto& state = global.Cast<Mp4CopyGlobalState>();
  if (!state.header_written) {
    throw InvalidInputException("no access unit was written, so there is no mp4 to finish");
  }
  state.header_written = false;
  CheckAv(av_write_trailer(state.format), "cannot write " + state.path);
  if ((static_cast<unsigned int>(state.format->oformat->flags) &
       static_cast<unsigned int>(AVFMT_NOFILE)) == 0 &&
      state.format->pb != nullptr) {
    avio_closep(&state.format->pb);
  }

  auto& fs = FileSystem::GetFileSystem(context);
  CopyToTarget(fs, state.staged.Path(), state.path);
  if (!fs.TryRemoveFile(state.staged.Path())) {
    throw IOException("the temporary mp4 at %s could not be removed after %s was written",
                      state.staged.Path(), state.path);
  }
  state.staged.Remove();
}

}

void RegisterMp4Copy(ExtensionLoader& loader) {
  CopyFunction copy("mp4");
  copy.copy_options = Mp4CopyOptions;
  copy.copy_to_bind = Mp4CopyBind;
  copy.copy_to_initialize_local = [](ExecutionContext&,
                                     FunctionData&) -> unique_ptr<LocalFunctionData> {
    return make_uniq<Mp4CopyLocalState>();
  };
  copy.copy_to_initialize_global = Mp4CopyInitGlobal;
  copy.copy_to_sink = Mp4CopySink;
  copy.copy_to_combine = Mp4CopyCombine;
  copy.copy_to_finalize = Mp4CopyFinalize;
  loader.RegisterFunction(copy);
}

}
