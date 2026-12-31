#pragma once

#include "hyleon/media/resize_options.hpp"
#include "hyleon/types/hyleon_types.hpp"

namespace hyleon::sql {

using duckdb::idx_t;
using hyleon::media::ResizeOptions;
using hyleon::types::ImageValue;
using std::string;

struct GrayPlaneView {
  const char* data = nullptr;
  idx_t size = 0;
  string storage;
};

string DecodeImageToPlane(const ImageValue& source, const string& encoding);

GrayPlaneView DecodeImageToGrayView(const ImageValue& source);

string ResizeEncodedImage(const string& image, const ResizeOptions& options);

}
