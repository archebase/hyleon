#include "hyleon/sql/functions/video_gop_split.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "duckdb/common/exception.hpp"
#include "hyleon/media/h264_nal.hpp"

using namespace ::duckdb;
using namespace hyleon::media;

namespace hyleon::sql {

namespace {

using hyleon::media::H264NalUnit;
using hyleon::media::H264NalUnits;
using hyleon::media::kH264NalTypeAud;
using hyleon::media::kH264NalTypeIdrSlice;
using hyleon::media::kH264NalTypePps;
using hyleon::media::kH264NalTypeSlice;
using hyleon::media::kH264NalTypeSps;

bool StartsAccessUnit(const string& annexb, const H264NalUnit& unit) {
  if (unit.type != kH264NalTypeSlice && unit.type != kH264NalTypeIdrSlice) {
    return false;
  }
  if (unit.header + 1 >= annexb.size()) {
    return false;
  }
  return (static_cast<unsigned int>(static_cast<unsigned char>(annexb[unit.header + 1])) & 0x80U) !=
         0;
}

struct AccessUnit {
  size_t begin = 0;
  bool key = false;
};

}

vector<VideoGop> SplitH264Gops(const string& annexb, int32_t gop_frames) {
  if (gop_frames < 1) {
    throw InvalidInputException("gop_frames must be at least 1, %d given", gop_frames);
  }
  const auto units = H264NalUnits(annexb);
  if (units.empty()) {
    return {};
  }

  vector<AccessUnit> access_units;
  size_t pending_parameters = string::npos;
  size_t pending_delimiter = string::npos;
  for (const auto& unit : units) {
    if (unit.type == kH264NalTypeSps || unit.type == kH264NalTypePps) {
      if (pending_parameters == string::npos) {
        pending_parameters = unit.begin;
      }
      continue;
    }
    if (unit.type == kH264NalTypeAud) {
      if (pending_delimiter == string::npos) {
        pending_delimiter = unit.begin;
      }
      continue;
    }
    if (!StartsAccessUnit(annexb, unit)) {
      continue;
    }
    AccessUnit access_unit;
    auto begin = unit.begin;
    if (pending_delimiter != string::npos) {
      begin = std::min(begin, pending_delimiter);
    }
    if (pending_parameters != string::npos) {
      begin = std::min(begin, pending_parameters);
    }
    access_unit.begin = begin;
    access_unit.key = unit.type == kH264NalTypeIdrSlice;
    access_units.push_back(access_unit);
    pending_parameters = string::npos;
    pending_delimiter = string::npos;
  }
  if (access_units.empty()) {
    return {};
  }

  vector<VideoGop> gops;
  size_t gop_begin = access_units.front().begin;
  int64_t gop_first_frame = 0;
  int64_t gop_frames_seen = 0;
  size_t gop_first_unit = 0;
  for (size_t index = 0; index < access_units.size(); index++) {
    const bool cut =
        gop_frames_seen > 0 && (access_units[index].key || gop_frames_seen >= gop_frames);
    if (cut) {
      VideoGop gop;
      gop.first_frame = gop_first_frame;
      gop.frame_count = gop_frames_seen;
      gop.starts_with_key_frame = access_units[gop_first_unit].key;
      gop.segment = annexb.substr(gop_begin, access_units[index].begin - gop_begin);
      gops.push_back(std::move(gop));
      gop_first_frame = static_cast<int64_t>(index);
      gop_begin = access_units[index].begin;
      gop_first_unit = index;
      gop_frames_seen = 0;
    }
    gop_frames_seen++;
  }
  VideoGop last;
  last.first_frame = gop_first_frame;
  last.frame_count = gop_frames_seen;
  last.starts_with_key_frame = access_units[gop_first_unit].key;
  last.segment = annexb.substr(gop_begin);
  gops.push_back(std::move(last));
  return gops;
}

vector<VideoAccessUnit> SplitH264AccessUnits(const string& annexb) {
  const auto units = H264NalUnits(annexb);
  if (units.empty()) {
    return {};
  }
  vector<VideoAccessUnit> access_units;
  size_t pending_parameters = string::npos;
  size_t pending_delimiter = string::npos;
  size_t begin = 0;
  for (const auto& unit : units) {
    if (unit.type == kH264NalTypeSps || unit.type == kH264NalTypePps) {
      if (pending_parameters == string::npos) {
        pending_parameters = unit.begin;
      }
      continue;
    }
    if (unit.type == kH264NalTypeAud) {
      if (pending_delimiter == string::npos) {
        pending_delimiter = unit.begin;
      }
      continue;
    }
    if (!StartsAccessUnit(annexb, unit)) {
      continue;
    }
    auto next = unit.begin;
    if (pending_delimiter != string::npos) {
      next = std::min(next, pending_delimiter);
    }
    if (pending_parameters != string::npos) {
      next = std::min(next, pending_parameters);
    }
    if (!access_units.empty()) {
      auto& previous = access_units.back();
      previous.data = annexb.substr(begin, next - begin);
    }
    VideoAccessUnit access_unit;
    access_unit.frame_index = static_cast<int64_t>(access_units.size());
    access_unit.is_key_frame = unit.type == kH264NalTypeIdrSlice;
    begin = next;
    pending_parameters = string::npos;
    pending_delimiter = string::npos;
    access_units.push_back(std::move(access_unit));
  }
  if (!access_units.empty()) {
    access_units.back().data = annexb.substr(begin);
  }
  return access_units;
}

}
