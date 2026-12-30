#pragma once

#include "duckdb/hyleon/functions/depth/depth_compression.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include <cstdint>
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::depth {

enum class DepthCodec : std::uint8_t { RVL, PNG, FFV1 };

string CompressDepthPng(const string& depth, DepthSize size);
DepthImage DecompressDepthPng(const string& png);

string CompressDepthFfv1(const string& depth, DepthSize size);
DepthImage DecompressDepthFfv1(const string& abdepth1);

string CompressDepthImage(DepthCodec codec, const duckdb::hyleon::types::ImageValue& image);

duckdb::hyleon::types::ImageValue DecompressDepthImage(DepthCodec codec, const string& blob);

}
