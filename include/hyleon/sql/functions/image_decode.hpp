#pragma once

#include "hyleon/media/resize_options.hpp"
#include "hyleon/types/hyleon_types.hpp"
namespace hyleon::media {}
using namespace hyleon::media;
namespace hyleon::types {}
using namespace hyleon::types;

namespace hyleon::sql {
using namespace ::duckdb;

struct GrayPlaneView {
  const char* data = nullptr;
  idx_t size = 0;
  string storage;
};

string DecodeImageToPlane(const ImageValue& source, const string& encoding);

GrayPlaneView DecodeImageToGrayView(const ImageValue& source);

string ResizeEncodedImage(const string& image, const ResizeOptions& options);

}
