#pragma once

#include "duckdb/common/common.hpp"

namespace hyleon::sql {

using duckdb::vector;
using std::string;

struct DecodedVideoFrame {
  int64_t frame_index = 0;
  string data;
};

void RequireNonNegativeFrameIndex(int64_t frame_index);
void RequireNonNegativeFrameIndexes(const vector<int64_t>& frame_indices);

vector<string> DecodeH264FramesToJpeg(const string& annexb, const vector<int64_t>& frame_indices);

vector<string> DecodeFmp4FramesToFormat(const string& init, const string& fragment,
                                        const vector<int64_t>& frame_indices,
                                        const string& encoding, int64_t max_dim = 0,
                                        int32_t quality = 0);
vector<string> DecodeH264FramesToFormat(const string& annexb, const vector<int64_t>& frame_indices,
                                        const string& encoding, int64_t max_dim = 0,
                                        int32_t quality = 0);

vector<DecodedVideoFrame> DecodeH264AllFrames(const string& annexb, const string& encoding);

}
