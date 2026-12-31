#pragma once

#include "duckdb/common/common.hpp"

namespace hyleon::sql {

using duckdb::vector;
using std::string;

struct VideoGop {
  int64_t first_frame = 0;
  int64_t frame_count = 0;
  bool starts_with_key_frame = false;
  string segment;
};

vector<VideoGop> SplitH264Gops(const string& annexb, int32_t gop_frames);

struct VideoAccessUnit {
  int64_t frame_index = 0;
  bool is_key_frame = false;
  string data;
};

vector<VideoAccessUnit> SplitH264AccessUnits(const string& annexb);

}
