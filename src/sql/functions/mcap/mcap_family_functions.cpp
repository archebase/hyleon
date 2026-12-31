#include "hyleon/sql/functions/mcap_family_functions.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "hyleon/sql/functions/mcap_channel_plan.hpp"
#include "hyleon/sql/functions/mcap_chunk_windows.hpp"
#include "hyleon/sql/functions/mcap_container.hpp"
#include "hyleon/sql/functions/mcap_episode.hpp"
#include "hyleon/sql/functions/mcap_family_reader.hpp"
#include "hyleon/sql/functions/mcap_function_common.hpp"
#include "hyleon/sql/functions/mcap_row_writer.hpp"

using namespace ::duckdb;

namespace hyleon::sql {
namespace {

struct FamilySource : public McapReaderSource<McapFamilyReader> {
  McapFamily family = McapFamily::All;
  std::map<std::string, idx_t> topic_ordinals;
};

struct FamilyGlobalState : GlobalTableFunctionState {
  idx_t track_index = 0;
  idx_t offset = 0;
  std::map<std::string, idx_t> emitted;
};

idx_t TopicOrdinal(const FamilySource& source, const std::string& topic) {
  const auto found = source.topic_ordinals.find(topic);
  return found == source.topic_ordinals.end() ? 0 : found->second;
}

unique_ptr<FunctionData> BindFamily(ClientContext& context, TableFunctionBindInput& input,
                                    McapFamily family, const char* function) {
  const auto location = ResolveEpisodeLocation(context, input, function, true);
  auto source = make_uniq<FamilySource>();
  source->family = family;
  source->location = location;
  source->summary = OpenEpisodeSummary(source->location);
  for (const auto& topic : McapChannelPlan(*source->summary, family).topics) {
    source->topic_ordinals.emplace(topic.topic, source->topic_ordinals.size());
  }
  return source;
}

unique_ptr<GlobalTableFunctionState> InitFamilyScan(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<FamilyGlobalState>();
}

template <class SAMPLE, class EMIT>
void ScanTracks(McapFamilyReader& reader, const std::vector<McapTrack<SAMPLE>>& tracks,
                FamilyGlobalState& state, DataChunk& output, EMIT emit) {
  McapRowWriter writer(output);
  idx_t count = 0;
  const auto capacity = writer.RowCapacity();
  while (count < capacity) {
    if (state.track_index >= tracks.size()) {
      if (!reader.LoadNextChunk()) {
        break;
      }
      state.track_index = 0;
      state.offset = 0;
      continue;
    }
    const auto& track = tracks[state.track_index];
    if (state.offset >= track.samples.size()) {
      state.track_index++;
      state.offset = 0;
      continue;
    }
    emit(track, track.samples[state.offset], state, count, writer);
    state.offset++;
    count++;
  }
  writer.Finish(count);
}

unique_ptr<FunctionData> ImuBind(ClientContext& context, TableFunctionBindInput& input,
                                 vector<duckdb::LogicalType>& return_types,
                                 vector<Identifier>& names) {
  const auto list = duckdb::LogicalType::LIST(duckdb::LogicalType::DOUBLE);
  return_types = {duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  duckdb::LogicalType::DOUBLE,
                  list,
                  list,
                  list};
  names = {"source_topic",
           "sample_index",
           "log_time_ns",
           "orientation_x",
           "orientation_y",
           "orientation_z",
           "orientation_w",
           "angular_velocity_x",
           "angular_velocity_y",
           "angular_velocity_z",
           "linear_acceleration_x",
           "linear_acceleration_y",
           "linear_acceleration_z",
           "orientation_covariance",
           "angular_velocity_covariance",
           "linear_acceleration_covariance"};
  return BindFamily(context, input, McapFamily::Imu, "mcap_imu_samples");
}

void ImuExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
             DataChunk& output) {
  const auto& source = input.bind_data->Cast<FamilySource>();
  auto& state = input.global_state->Cast<FamilyGlobalState>();
  const auto reader_lock = source.LockedReader(McapFamily::Imu, McapTimeWindow{});
  auto& reader = *source.reader;
  ScanTracks(reader, reader.ImuTracks(), state, output,
             [&](const McapTrack<McapImuSample>& track, const McapImuSample& sample,
                 FamilyGlobalState& scan, idx_t count, McapRowWriter& writer) {
               writer.SetRow(count);
               writer.Append(track.topic.topic);
               writer.Append(static_cast<int64_t>(scan.emitted[track.topic.topic]++));
               writer.Append(CheckedNs(sample.log_time_ns));
               for (idx_t axis = 0; axis < 4; axis++) {
                 writer.Append(sample.orientation.at(axis));
               }
               for (idx_t axis = 0; axis < 3; axis++) {
                 writer.Append(sample.angular_velocity.at(axis));
               }
               for (idx_t axis = 0; axis < 3; axis++) {
                 writer.Append(sample.linear_acceleration.at(axis));
               }
               writer.AppendList(sample.orientation_covariance);
               writer.AppendList(sample.angular_velocity_covariance);
               writer.AppendList(sample.linear_acceleration_covariance);
             });
}

unique_ptr<FunctionData> ImagesBind(ClientContext& context, TableFunctionBindInput& input,
                                    vector<duckdb::LogicalType>& return_types,
                                    vector<Identifier>& names) {
  return_types = {
      duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER, duckdb::LogicalType::BIGINT,
      duckdb::LogicalType::BIGINT,  duckdb::LogicalType::INTEGER, duckdb::LogicalType::INTEGER,
      duckdb::LogicalType::INTEGER, duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BOOLEAN,
      duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BLOB};
  names = {"source_topic", "image_index", "sample_index", "log_time_ns", "width", "height",
           "step",         "encoding",    "is_bigendian", "data_bytes",  "data"};
  return BindFamily(context, input, McapFamily::Images, "mcap_images");
}

void ImagesExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                DataChunk& output) {
  const auto& source = input.bind_data->Cast<FamilySource>();
  auto& state = input.global_state->Cast<FamilyGlobalState>();
  const auto reader_lock = source.LockedReader(McapFamily::Images, McapTimeWindow{});
  auto& reader = *source.reader;
  ScanTracks(reader, reader.ImageTracks(), state, output,
             [&](const McapTrack<McapImageSample>& track, const McapImageSample& sample,
                 FamilyGlobalState& scan, idx_t count, McapRowWriter& writer) {
               writer.SetRow(count);
               writer.Append(track.topic.topic);
               const auto image_index = scan.emitted[track.topic.topic]++;
               writer.Append(static_cast<int32_t>(image_index));
               writer.Append(static_cast<int64_t>(image_index));
               writer.Append(CheckedNs(sample.log_time_ns));
               writer.Append(CheckedInt32(sample.width, "an image width", track.topic.topic));
               writer.Append(CheckedInt32(sample.height, "an image height", track.topic.topic));
               writer.Append(CheckedInt32(sample.step, "an image step", track.topic.topic));
               writer.Append(sample.encoding);
               writer.Append(sample.is_bigendian);
               writer.Append(static_cast<int64_t>(sample.data.size()));
               writer.Append(sample.data.data(), sample.data.size());
             });
}

unique_ptr<FunctionData> CameraInfosBind(ClientContext& context, TableFunctionBindInput& input,
                                         vector<duckdb::LogicalType>& return_types,
                                         vector<Identifier>& names) {
  const auto list = duckdb::LogicalType::LIST(duckdb::LogicalType::DOUBLE);
  return_types = {duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::INTEGER,
                  duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::INTEGER,
                  duckdb::LogicalType::INTEGER,
                  duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::VARCHAR,
                  list,
                  list,
                  list,
                  list};
  names = {"source_topic",
           "camera_index",
           "sample_index",
           "log_time_ns",
           "width",
           "height",
           "frame_id",
           "distortion_model",
           "k",
           "r",
           "p",
           "d"};
  return BindFamily(context, input, McapFamily::CameraInfos, "mcap_camera_infos");
}

void CameraInfosExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                     DataChunk& output) {
  const auto& source = input.bind_data->Cast<FamilySource>();
  auto& state = input.global_state->Cast<FamilyGlobalState>();
  const auto reader_lock = source.LockedReader(McapFamily::CameraInfos, McapTimeWindow{});
  auto& reader = *source.reader;
  ScanTracks(
      reader, reader.CameraInfoTracks(), state, output,
      [&](const McapTrack<McapCameraInfoSample>& track, const McapCameraInfoSample& sample,
          FamilyGlobalState& scan, idx_t count, McapRowWriter& writer) {
        writer.SetRow(count);
        writer.Append(track.topic.topic);
        writer.Append(static_cast<int32_t>(TopicOrdinal(source, track.topic.topic)));
        writer.Append(static_cast<int64_t>(scan.emitted[track.topic.topic]++));
        writer.Append(CheckedNs(sample.log_time_ns));
        writer.Append(CheckedInt32(sample.width, "a camera info width", track.topic.topic));
        writer.Append(CheckedInt32(sample.height, "a camera info height", track.topic.topic));
        writer.Append(sample.frame_id);
        writer.Append(sample.distortion_model);
        writer.AppendList(sample.k);
        writer.AppendList(sample.r);
        writer.AppendList(sample.p);
        writer.AppendList(sample.distortion);
      });
}

unique_ptr<FunctionData> CompressedBind(ClientContext& context, TableFunctionBindInput& input,
                                        vector<duckdb::LogicalType>& return_types,
                                        vector<Identifier>& names) {
  return_types = {duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER,
                  duckdb::LogicalType::BIGINT,  duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::VARCHAR, duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BLOB};
  names = {"source_topic", "image_index", "sample_index", "log_time_ns",
           "format",       "data_bytes",  "data"};
  return BindFamily(context, input, McapFamily::CompressedImages, "mcap_compressed_images");
}

void CompressedExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
                    DataChunk& output) {
  const auto& source = input.bind_data->Cast<FamilySource>();
  auto& state = input.global_state->Cast<FamilyGlobalState>();
  const auto reader_lock = source.LockedReader(McapFamily::CompressedImages, McapTimeWindow{});
  auto& reader = *source.reader;
  ScanTracks(reader, reader.CompressedImageTracks(), state, output,
             [&](const McapTrack<McapCompressedImageSample>& track,
                 const McapCompressedImageSample& sample, FamilyGlobalState& scan, idx_t count,
                 McapRowWriter& writer) {
               writer.SetRow(count);
               writer.Append(track.topic.topic);
               const auto image_index = scan.emitted[track.topic.topic]++;
               writer.Append(static_cast<int32_t>(image_index));
               writer.Append(static_cast<int64_t>(image_index));
               writer.Append(CheckedNs(sample.log_time_ns));
               writer.Append(sample.format);
               writer.Append(static_cast<int64_t>(sample.data.size()));
               writer.Append(sample.data.data(), sample.data.size());
             });
}

unique_ptr<FunctionData> PosesBind(ClientContext& context, TableFunctionBindInput& input,
                                   vector<duckdb::LogicalType>& return_types,
                                   vector<Identifier>& names) {
  return_types = {
      duckdb::LogicalType::VARCHAR, duckdb::LogicalType::INTEGER, duckdb::LogicalType::BIGINT,
      duckdb::LogicalType::INTEGER, duckdb::LogicalType::BIGINT,  duckdb::LogicalType::DOUBLE,
      duckdb::LogicalType::DOUBLE,  duckdb::LogicalType::DOUBLE,  duckdb::LogicalType::DOUBLE,
      duckdb::LogicalType::DOUBLE,  duckdb::LogicalType::DOUBLE,  duckdb::LogicalType::DOUBLE};
  names = {"source_topic", "pose_index", "sample_index", "element_index",
           "log_time_ns",  "px",         "py",           "pz",
           "qx",           "qy",         "qz",           "qw"};
  return BindFamily(context, input, McapFamily::Poses, "mcap_poses");
}

void PosesExec([[maybe_unused]] ClientContext& context, TableFunctionInput& input,
               DataChunk& output) {
  const auto& source = input.bind_data->Cast<FamilySource>();
  auto& state = input.global_state->Cast<FamilyGlobalState>();
  const auto reader_lock = source.LockedReader(McapFamily::Poses, McapTimeWindow{});
  auto& reader = *source.reader;
  ScanTracks(reader, reader.PoseTracks(), state, output,
             [&](const McapTrack<McapPoseSample>& track, const McapPoseSample& sample,
                 FamilyGlobalState& scan, idx_t count, McapRowWriter& writer) {
               writer.SetRow(count);
               writer.Append(track.topic.topic);
               const auto pose_index = scan.emitted[track.topic.topic]++;
               writer.Append(static_cast<int32_t>(pose_index));
               writer.Append(static_cast<int64_t>(pose_index));
               writer.Append(static_cast<int32_t>(sample.element_index));
               writer.Append(CheckedNs(sample.log_time_ns));
               for (idx_t axis = 0; axis < 3; axis++) {
                 writer.Append(sample.position.at(axis));
               }
               for (idx_t axis = 0; axis < 4; axis++) {
                 writer.Append(sample.orientation.at(axis));
               }
             });
}

}

void RegisterMcapFamilyFunctions(ExtensionLoader& loader) {
  TableFunction const imu("mcap_imu_samples", {duckdb::LogicalType::VARCHAR}, ImuExec, ImuBind,
                          InitFamilyScan);
  loader.RegisterFunction(imu);

  TableFunction const images("mcap_images", {duckdb::LogicalType::VARCHAR}, ImagesExec, ImagesBind,
                             InitFamilyScan);
  loader.RegisterFunction(images);

  TableFunction const camera_infos("mcap_camera_infos", {duckdb::LogicalType::VARCHAR},
                                   CameraInfosExec, CameraInfosBind, InitFamilyScan);
  loader.RegisterFunction(camera_infos);

  TableFunction const compressed("mcap_compressed_images", {duckdb::LogicalType::VARCHAR},
                                 CompressedExec, CompressedBind, InitFamilyScan);
  loader.RegisterFunction(compressed);

  TableFunction const poses("mcap_poses", {duckdb::LogicalType::VARCHAR}, PosesExec, PosesBind,
                            InitFamilyScan);
  loader.RegisterFunction(poses);
}

}
