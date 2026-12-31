#pragma once

#include "duckdb/common/common.hpp"

namespace hyleon::sql {
using namespace ::duckdb;

struct DepthImage {
  uint32_t width = 0;
  uint32_t height = 0;
  string pixels;
};

struct DepthSize {
  uint32_t width = 0;
  uint32_t height = 0;
};

inline DepthSize MakeDepthSize(uint32_t width, uint32_t height) {
  return {width, height};
}

string CompressDepth(const string& depth, DepthSize size);
DepthImage DecompressDepth(const string& data);

void CheckDepthDimensions(DepthSize size, const char* what);

void RequireDepthPixelBytes(DepthSize size, size_t bytes);

[[noreturn]] void ThrowCorruptDepthStream();

}
