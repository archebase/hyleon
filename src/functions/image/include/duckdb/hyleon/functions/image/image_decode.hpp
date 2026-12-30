#pragma once

#include "duckdb/hyleon/media/resize_options.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::image {

struct GrayPlaneView {
  const char* data = nullptr;
  idx_t size = 0;
  string storage;
};

string DecodeImageToPlane(const ImageValue& source, const string& encoding);

GrayPlaneView DecodeImageToGrayView(const ImageValue& source);

string ResizeEncodedImage(const string& image, const ResizeOptions& options);

}
