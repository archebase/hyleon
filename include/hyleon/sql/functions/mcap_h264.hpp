#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace hyleon::sql {
using namespace ::duckdb;

struct McapH264Scan {
  bool has_idr = false;
  std::string_view sps;
  std::string_view pps;
  int width = 0;
  int height = 0;
};

struct McapH264ParameterSets {
  std::string sps;
  std::string pps;
  void Merge(std::string_view annexb);
};

std::string H264AnnexB(std::string_view access_unit);

McapH264Scan ScanH264(std::string_view annexb);

std::size_t McapH264PrefixBytes(const McapH264ParameterSets& sets);

void AppendMcapH264Prefixes(std::string& out, const McapH264ParameterSets& sets);

std::string McapH264Segment(const McapH264ParameterSets& sets,
                            std::span<const std::string_view> payloads);

}
