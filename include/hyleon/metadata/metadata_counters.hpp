#pragma once

#include <cstdint>

namespace hyleon::metadata {

struct MetadataStatementCounts {
  int64_t statements = 0;
  int64_t prepares = 0;
  int64_t reuse = 0;
};

class MetadataStatementCounters {
public:
  MetadataStatementCounters() = default;
  ~MetadataStatementCounters() = default;

  MetadataStatementCounters(const MetadataStatementCounters&) = delete;
  MetadataStatementCounters& operator=(const MetadataStatementCounters&) = delete;
  MetadataStatementCounters(MetadataStatementCounters&&) = delete;
  MetadataStatementCounters& operator=(MetadataStatementCounters&&) = delete;

  static void Enable();
  static void Reset();
  [[nodiscard]] static MetadataStatementCounts Read();
};

}
