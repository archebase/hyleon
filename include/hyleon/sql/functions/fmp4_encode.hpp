#pragma once

#include "duckdb/common/common.hpp"

namespace hyleon::sql {

using duckdb::vector;
using std::string;

struct EncodeImage {
  uint32_t width = 0;
  uint32_t height = 0;
  string encoding;
  int64_t pts_us = 0;
  string data;
};

struct Fmp4Segment {
  string init;
  string fragment;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t frames = 0;
};

struct Fmp4EncodeOptions {
  uint32_t bitrate_kbps = 0;
  string preset = "veryfast";
  int32_t crf = 23;
  int32_t threads = 0;
  int32_t keyint_min = 0;
  bool scenecut = false;
  double fps = 0;
};

Fmp4Segment EncodeImagesAsFmp4(const vector<EncodeImage>& images, uint32_t bitrate_kbps = 0);

Fmp4Segment EncodeImagesAsFmp4(const vector<EncodeImage>& images,
                               const Fmp4EncodeOptions& settings);

}
