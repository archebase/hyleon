#pragma once

#include "physical_ai_types.hpp"
#include "resize_options.hpp"

namespace duckdb::physical_ai {

struct GrayPlaneView {
  const char* data = nullptr;
  idx_t size = 0;
  string storage;
};

string DecodeImageToPlane(const ImageValue& source, const string& encoding);

GrayPlaneView DecodeImageToGrayView(const ImageValue& source);

string ResizeEncodedImage(const string& image, const ResizeOptions& options);

}
