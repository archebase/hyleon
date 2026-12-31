#pragma once

#include "hyleon/sql/functions/depth_compression.hpp"
#include "hyleon/types/hyleon_types.hpp"

#include <cstdint>
namespace hyleon::types {}
using namespace hyleon::types;

namespace hyleon::sql {
using namespace ::duckdb;

enum class DepthCodec : std::uint8_t { RVL, PNG, FFV1 };

string CompressDepthPng(const string& depth, DepthSize size);
DepthImage DecompressDepthPng(const string& png);

string CompressDepthFfv1(const string& depth, DepthSize size);
DepthImage DecompressDepthFfv1(const string& abdepth1);

string CompressDepthImage(DepthCodec codec, const hyleon::types::ImageValue& image);

hyleon::types::ImageValue DecompressDepthImage(DepthCodec codec, const string& blob);

}
