#include "duckdb/hyleon/functions/mcap/mcap_episode.hpp"

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <deque>
#include <memory>

#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_channel_plan.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_windows.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_codec.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_container.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_family_reader.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_format.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_h264.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_source.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::mcap {
namespace {

std::string BuildSegment(const std::vector<McapVideoFrame>& frames, size_t first, size_t count,
                         const McapH264ParameterSets& sets) {
  std::vector<std::string_view> payloads;
  payloads.reserve(count);
  for (size_t index = 0; index < count; index++) {
    payloads.push_back(frames[first + index].annexb);
  }
  return McapH264Segment(sets, payloads);
}

std::set<std::string> VideoTopicsOf(const McapSummary& summary) {
  std::set<std::string> topics;
  const McapChannelPlan plan(summary, McapFamily::Video);
  for (const auto& topic : plan.topics) {
    topics.insert(topic.topic);
  }
  return topics;
}

}

namespace {

LanceObjectLocation UnresolvedLocation(const std::string& path) {
  LanceObjectLocation location;
  location.uri = path;
  return location;
}

}

McapEpisode::McapEpisode(const std::string& uri) : McapEpisode(UnresolvedLocation(uri)) {}

McapSummary ReadEpisodeSummary(const LanceObjectLocation& location) {
  const auto size = McapObjectSize(location);
  if (size < kMcapFooterAndMagicBytes) {
    throw InvalidInputException("the episode at \"%s\" is too short to be an mcap container",
                                location.uri);
  }
  const auto tail =
      ReadMcapObjectRange(location, size - kMcapFooterAndMagicBytes, kMcapFooterAndMagicBytes);
  const auto footer = ReadMcapFooter(tail);
  if (footer.summary_start == 0 || footer.summary_start >= size - kMcapFooterAndMagicBytes) {
    return {};
  }
  const auto summary_bytes = ReadMcapObjectRange(
      location, footer.summary_start, size - kMcapFooterAndMagicBytes - footer.summary_start);
  const auto header_bytes = ReadMcapObjectRange(location, 0, std::min<uint64_t>(size, 512));
  return ReadMcapSummary({.header = header_bytes, .summary = summary_bytes, .object_size = size});
}

McapEpisode::McapEpisode(const LanceObjectLocation& location) {
  LoadWholeFile(location);
}

void McapEpisode::LoadWholeFile(const LanceObjectLocation& location) {
  const auto summary = std::make_shared<const McapSummary>();
  McapFamilyReader samples(location, summary, McapFamily::All);
  auto messages = ScanMcapWholeFileMessages(location, McapObjectSize(location),
                                            [&](const McapWholeFileRecord& entry) {
                                              samples.ConsumeWholeFileEntry(entry);
                                              return true;
                                            });
  std::vector<McapVideoTrack> tracks;
  VisitWholeFileMessages(
      messages, [&](const McapTopic& topic, const std::vector<McapMessageView>& channel_messages) {
        if (!FamilyWants(McapFamily::Video, topic)) {
          return;
        }
        for (const auto& message : channel_messages) {
          AppendVideoFrame(topic, message, tracks);
        }
      });
  MergeVideoTracks(tracks);
  topics_ = std::move(messages.scan.topics);
  for (idx_t index = 0; index < topics_.size(); index++) {
    channels_[topics_[index].channel_id] = index;
  }
  for (const auto& counted : messages.scan.counts) {
    const auto index = channels_.find(counted.first);
    if (index == channels_.end()) {
      continue;
    }
    auto& topic = topics_[index->second];
    topic.message_count = counted.second.message_count;
    topic.first_log_time_ns = counted.second.first_log_time_ns;
    topic.last_log_time_ns = counted.second.last_log_time_ns;
    if (!topic.first_log_time_ns.has_value() || !topic.last_log_time_ns.has_value()) {
      continue;
    }
    if (message_count_ == 0 || *topic.first_log_time_ns < start_time_ns_) {
      start_time_ns_ = *topic.first_log_time_ns;
    }
    if (message_count_ == 0 || *topic.last_log_time_ns > end_time_ns_) {
      end_time_ns_ = *topic.last_log_time_ns;
    }
    message_count_ += topic.message_count;
  }
  profile_ = messages.scan.profile;
  library_ = messages.scan.library;
  if (messages.scan.has_statistics && messages.scan.statistics_message_count != message_count_) {
    throw InvalidInputException("mcap: statistics claim %llu messages but %llu were read",
                                messages.scan.statistics_message_count, message_count_);
  }
  MergeSampleTracks(samples.ImuTracks(), imu_tracks_);
  MergeSampleTracks(samples.ImageTracks(), image_tracks_);
  MergeSampleTracks(samples.CameraInfoTracks(), camera_info_tracks_);
  MergeSampleTracks(samples.CompressedImageTracks(), compressed_image_tracks_);
  MergeSampleTracks(samples.PoseTracks(), pose_tracks_);
}

McapGopReader::McapGopReader(LanceObjectLocation location,
                             std::shared_ptr<const McapSummary> summary, uint32_t gop_frames,
                             McapTimeWindow window, bool whole_gops)
    : video_topics_(VideoTopicsOf(*summary)),
      reader_(std::move(location), std::move(summary), window, whole_gops),
      gop_frames_(gop_frames),
      window_(window),
      whole_gops_(whole_gops) {
  if (gop_frames == 0) {
    throw InvalidInputException("mcap: a GOP cannot be empty");
  }
}

bool McapGopReader::Next(McapVideoGop& out) {
  while (ready_.empty()) {
    if (!Fill()) {
      return false;
    }
  }
  out = std::move(ready_.front());
  ready_.pop_front();
  return true;
}

void McapGopReader::Close(const std::string& topic) {
  auto& pending = pending_[topic];
  if (pending.frames.empty()) {
    return;
  }
  McapVideoGop gop;
  gop.topic = topic;
  gop.gop_index = pending.gop_index++;
  gop.first_frame_index = pending.first_frame_index;
  gop.frame_count = static_cast<uint32_t>(pending.frames.size());
  gop.starts_with_keyframe = pending.frames.front().is_keyframe;
  gop.start_log_time_ns = pending.frames.front().log_time_ns;
  gop.end_log_time_ns = pending.frames.back().log_time_ns;
  std::vector<std::string_view> payloads;
  payloads.reserve(pending.frames.size());
  for (const auto& frame : pending.frames) {
    payloads.push_back(frame.data);
  }
  const McapH264ParameterSets sets{pending.sps, pending.pps};
  gop.segment = McapH264Segment(sets, payloads);
  gop.prefix_bytes = McapH264PrefixBytes(sets);
  size_t offset = gop.prefix_bytes;
  for (size_t index = 0; index < pending.frames.size(); index++) {
    const auto& frame = pending.frames[index];
    McapVideoGop::Frame entry;
    entry.frame_index = static_cast<uint32_t>(frame.frame_index);
    entry.frame_index_in_gop = static_cast<uint32_t>(index);
    entry.is_keyframe = frame.is_keyframe;
    entry.log_time_ns = frame.log_time_ns;
    entry.sequence = frame.sequence;
    entry.publish_time_ns = frame.publish_time_ns;
    entry.payload_prefix = frame.payload_prefix;
    entry.payload_suffix = frame.payload_suffix;
    entry.source_timestamp_ns = frame.source_timestamp_ns;
    entry.offset = offset;
    entry.size = frame.data.size();
    offset += frame.data.size();
    gop.frames.push_back(entry);
  }
  pending.frames.clear();
  if (EmitGop(gop)) {
    ready_.push_back(std::move(gop));
  }
}

bool McapGopReader::EmitGop(const McapVideoGop& gop) const {
  if (!whole_gops_) {
    return true;
  }
  if (window_.end_ns != 0 && gop.start_log_time_ns > window_.end_ns) {
    return false;
  }
  return true;
}

bool McapGopReader::Fill() {
  if (done_) {
    return false;
  }
  McapAccessUnit unit;
  while (reader_.Next(unit)) {
    const std::string& topic = unit.topic;
    if (whole_gops_ && window_.end_ns != 0 && unit.is_keyframe &&
        unit.log_time_ns > window_.end_ns && !video_topics_.empty()) {
      crossed_.insert(topic);
      if (crossed_.size() >= video_topics_.size()) {
        CloseAll();
        done_ = true;
        return !ready_.empty();
      }
    }
    auto& pending = pending_[topic];
    if (!pending.frames.empty() && (unit.is_keyframe || pending.frames.size() >= gop_frames_)) {
      Close(topic);
    }
    const bool opens_group = pending.frames.empty();
    pending.frames.push_back(std::move(unit));
    if (opens_group) {
      pending.first_frame_index = static_cast<uint32_t>(pending.frames.back().frame_index);
    }
    auto& sets = parameter_sets_[topic];
    sets.Merge(pending.frames.back().data);
    if (opens_group) {
      pending.sps = sets.sps;
      pending.pps = sets.pps;
    }
    if (!ready_.empty()) {
      return true;
    }
  }
  CloseAll();
  return !ready_.empty();
}

void McapGopReader::CloseAll() {
  for (auto& entry : pending_) {
    Close(entry.first);
  }
}

McapAccessUnitReader::McapAccessUnitReader(LanceObjectLocation location,
                                           std::shared_ptr<const McapSummary> summary,
                                           McapTimeWindow window, bool whole_gops)
    : location_(std::move(location)),
      summary_(std::move(summary)),
      window_(window),
      whole_gops_(whole_gops),
      plan_(*summary_, McapFamily::Video) {
  if (plan_.whole_file) {
    ScanWholeFile();
    return;
  }

  for (const auto& topic : plan_.topics) {
    channels_[topic.channel_id] = topic.topic;
    frame_counts_[topic.channel_id] = 0;
  }
  if (channels_.empty()) {
    return;
  }

  if (whole_gops_) {
    return;
  }

  cursor_.emplace(
      location_, summary_, [this](const McapChunkSummary& chunk) { return plan_.Accepts(chunk); },
      window_);
}

void McapAccessUnitReader::ScanWholeFile() {
  whole_file_ = true;
  const auto messages = ScanMcapWholeFileMessages(location_, McapObjectSize(location_));
  VisitWholeFileMessages(
      messages, [&](const McapTopic& topic, const std::vector<McapMessageView>& channel_messages) {
        if (!FamilyWants(McapFamily::Video, topic)) {
          return;
        }
        channels_.emplace(topic.channel_id, topic.topic);
        frame_counts_.emplace(topic.channel_id, 0);
        for (const auto& message : channel_messages) {
          if (auto unit = ReadWholeFileUnit(message, topic.channel_id); unit.has_value()) {
            rows_.push_back(std::move(*unit));
          }
        }
      });
}

std::optional<McapAccessUnit> McapAccessUnitReader::ReadWholeFileUnit(
    const McapMessageView& message, uint16_t channel_id) {
  const auto video = DecodeCompressedVideo(message.payload);
  if (video.format != "h264") {
    return std::nullopt;
  }
  auto annexb = H264AnnexB(video.data);
  if (annexb.empty()) {
    return std::nullopt;
  }
  McapAccessUnit unit;
  unit.topic = channels_.find(channel_id)->second;
  unit.frame_index = frame_counts_[channel_id]++;
  unit.log_time_ns = message.log_time_ns;
  unit.sequence = message.sequence;
  unit.publish_time_ns = message.publish_time_ns;
  const auto framing = SplitCompressedVideo(message.payload);
  unit.payload_prefix = framing.prefix;
  unit.payload_suffix = framing.suffix;
  unit.source_timestamp_ns = video.has_timestamp ? video.timestamp_ns : 0;
  unit.frame_id = std::string(video.frame_id);
  unit.is_keyframe = ScanH264(annexb).has_idr;
  unit.data = std::move(annexb);
  return unit;
}

void McapAccessUnitReader::AddChunkRecords(std::string_view records, uint64_t offset) {
  VisitMcapChunkRecord(records, offset, [&](const McapRecord& record) {
    if (record.kind != McapRecord::Kind::Message) {
      return;
    }
    const auto channel = channels_.find(record.channel_id);
    if (channel == channels_.end()) {
      return;
    }
    const auto video = DecodeCompressedVideo(record.payload);
    if (video.format != "h264") {
      return;
    }
    auto annexb = H264AnnexB(video.data);
    if (annexb.empty()) {
      return;
    }
    McapAccessUnit unit;
    unit.topic = channel->second;
    unit.frame_index = frame_counts_[record.channel_id]++;
    unit.log_time_ns = record.log_time_ns;
    unit.sequence = record.sequence;
    unit.publish_time_ns = record.publish_time_ns;
    const auto framing = SplitCompressedVideo(record.payload);
    unit.payload_prefix = framing.prefix;
    unit.payload_suffix = framing.suffix;
    unit.source_timestamp_ns = video.has_timestamp ? video.timestamp_ns : 0;
    unit.frame_id = video.frame_id;
    unit.is_keyframe = ScanH264(annexb).has_idr;
    unit.data = std::move(annexb);
    rows_.push_back(std::move(unit));
  });
}

bool McapAccessUnitReader::LoadChunk() {
  while (true) {
    std::shared_ptr<const std::string> window;
    std::string_view records;
    uint64_t offset = 0;
    if (whole_gops_) {
      if (chunk_index_ >= summary_->chunks.size()) {
        return false;
      }
      const auto& chunk = summary_->chunks[chunk_index_++];
      if (!plan_.Accepts(chunk)) {
        continue;
      }
      window = ChunkCache::Get().ReadChunk(location_, chunk.chunk_start_offset, chunk.chunk_length);
      records = *window;
      offset = chunk.chunk_start_offset;
      AddChunkRecords(records, offset);
      if (!rows_.empty()) {
        return true;
      }
      continue;
    }
    if (!cursor_) {
      return false;
    }
    McapChunkWindowCursor::Chunk chunk;
    if (!cursor_->Next(chunk)) {
      return false;
    }
    records = chunk.bytes;
    offset = chunk.file_offset;
    AddChunkRecords(records, offset);
    if (!rows_.empty()) {
      return true;
    }
  }
}

bool McapAccessUnitReader::Next(McapAccessUnit& out) {
  if (offset_ >= rows_.size()) {
    if (whole_file_) {
      return false;
    }
    rows_.clear();
    offset_ = 0;
    if (!LoadChunk()) {
      return false;
    }
  }
  out = std::move(rows_[offset_++]);
  return true;
}

void McapEpisode::LoadSampleTracks(const LanceObjectLocation& location,
                                   const std::shared_ptr<const McapSummary>& summary,
                                   McapFamily family) {
  McapFamilyReader reader(location, summary, family);
  while (reader.LoadNextChunk()) {
    MergeSampleTracks(reader.ImuTracks(), imu_tracks_);
    MergeSampleTracks(reader.ImageTracks(), image_tracks_);
    MergeSampleTracks(reader.CameraInfoTracks(), camera_info_tracks_);
    MergeSampleTracks(reader.CompressedImageTracks(), compressed_image_tracks_);
    MergeSampleTracks(reader.PoseTracks(), pose_tracks_);
  }
}

McapEpisode::McapEpisode(const LanceObjectLocation& location,
                         const std::shared_ptr<const McapSummary>& summary, McapFamily family) {
  if (family != McapFamily::Video) {
    LoadSampleTracks(location, summary, family);
  }
  if (family == McapFamily::Video || family == McapFamily::All) {
    LoadVideoMessages(location, summary);
  }
}

void McapEpisode::LoadVideoMessages(const LanceObjectLocation& location,
                                    const std::shared_ptr<const McapSummary>& summary) {
  const McapChannelPlan plan(*summary, McapFamily::Video);
  if (plan.whole_file) {
    LoadWholeFile(location);
    return;
  }
  if (plan.topics.empty()) {
    return;
  }
  AppendWantedTopics(plan);
  std::vector<McapVideoTrack> tracks;
  VisitMcapObjectChunks(
      location, McapObjectSize(location), plan, [&](const McapRecord& record, idx_t topic_index) {
        AppendVideoFrame(topics_[topic_index], McapMessageView::FromRecord(record), tracks);
      });
  MergeVideoTracks(tracks);
}

void McapEpisode::AppendWantedTopics(const McapChannelPlan& plan) {
  for (const auto& topic : plan.topics) {
    channels_[topic.channel_id] = topics_.size();
    topics_.push_back(topic);
  }
}

void McapEpisode::AppendVideoFrame(const McapTopic& topic, const McapMessageView& message,
                                   std::vector<McapVideoTrack>& tracks) {
  auto& track = FindOrAddTrack(tracks, topic, SameTrackChannel);
  const auto video = DecodeCompressedVideo(message.payload);
  if (video.format != "h264") {
    track.decode_failed = true;
    return;
  }
  if (track.frame_id.empty() && !video.frame_id.empty()) {
    track.frame_id = std::string(video.frame_id);
  }
  auto annexb = H264AnnexB(video.data);
  if (annexb.empty()) {
    return;
  }
  const auto scan = ScanH264(annexb);
  McapVideoFrame frame;
  frame.frame_index = static_cast<uint32_t>(track.frames.size());
  frame.is_keyframe = scan.has_idr;
  frame.log_time_ns = message.log_time_ns;
  frame.sequence = message.sequence;
  frame.publish_time_ns = message.publish_time_ns;
  frame.source_timestamp_ns = video.has_timestamp ? video.timestamp_ns : 0;
  frame.annexb = std::move(annexb);
  track.frames.push_back(std::move(frame));
  if (track.width == 0 && scan.width > 0) {
    track.width = scan.width;
    track.height = scan.height;
  }
}

void McapEpisode::MergeVideoTracks(std::vector<McapVideoTrack>& tracks) {
  for (auto& track : tracks) {
    if (!track.decode_failed && !track.frames.empty()) {
      video_tracks_.push_back(std::move(track));
    }
  }
}

const std::vector<McapVideoGop>& McapEpisode::Gops(idx_t video_index, uint32_t gop_frames) const {
  if (video_index >= video_tracks_.size()) {
    throw InvalidInputException("mcap: video index %llu is outside the %zu video topics",
                                video_index, video_tracks_.size());
  }
  if (gop_frames == 0) {
    throw InvalidInputException("mcap: a GOP cannot be empty");
  }
  const auto key = std::make_pair(video_index, gop_frames);
  const auto found = gops_.find(key);
  if (found != gops_.end()) {
    return found->second;
  }

  auto& frames = video_tracks_[video_index].frames;
  std::vector<McapVideoGop> gops;
  McapH264ParameterSets sets;
  size_t scanned = 0;
  size_t index = 0;
  while (index < frames.size()) {
    size_t run_end = index + 1;
    while (run_end < frames.size() && !frames[run_end].is_keyframe) {
      run_end++;
    }
    {
      const size_t first = index;
      const size_t count = run_end - index;
      for (size_t offset = 0; offset < count; offset += gop_frames) {
        const size_t chunk = std::min<size_t>(gop_frames, count - offset);
        const size_t chunk_first = first + offset;
        while (scanned <= chunk_first) {
          sets.Merge(frames[scanned].annexb);
          scanned++;
        }
        McapVideoGop gop;
        gop.gop_index = static_cast<uint32_t>(gops.size());
        gop.first_frame_index = static_cast<uint32_t>(chunk_first);
        gop.frame_count = static_cast<uint32_t>(chunk);
        gop.starts_with_keyframe = frames[chunk_first].is_keyframe;
        gop.start_log_time_ns = frames[chunk_first].log_time_ns;
        gop.end_log_time_ns = frames[chunk_first + chunk - 1].log_time_ns;
        gop.segment = BuildSegment(frames, chunk_first, chunk, sets);
        for (size_t inner = 0; inner < chunk; inner++) {
          frames[chunk_first + inner].gop_index = gop.gop_index;
          frames[chunk_first + inner].frame_index_in_gop = static_cast<uint32_t>(inner);
        }
        gops.push_back(std::move(gop));
      }
    }
    index = run_end;
  }
  const auto inserted = gops_.insert(std::make_pair(key, std::move(gops)));
  return inserted.first->second;
}

}
