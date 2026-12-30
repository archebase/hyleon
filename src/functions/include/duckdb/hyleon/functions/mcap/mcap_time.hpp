#pragma once

#include <cstdint>
#include <limits>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/media/frame_rate.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;

namespace duckdb::hyleon::functions::mcap {

enum class McapSpanCount : uint64_t {};
enum class McapSpanStart : uint64_t {};
enum class McapSpanEnd : uint64_t {};

inline int64_t SignedDeltaNs(uint64_t origin_ns, uint64_t sample_ns) {
  if (sample_ns >= origin_ns) {
    const auto forward = sample_ns - origin_ns;
    if (forward > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      throw InvalidInputException(
          "mcap: log_time_ns %llu is more than %lld ns after %llu, which a BIGINT cannot carry",
          sample_ns, std::numeric_limits<int64_t>::max(), origin_ns);
    }
    return static_cast<int64_t>(forward);
  }
  const auto backward = origin_ns - sample_ns;
  if (backward > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return std::numeric_limits<int64_t>::min();
  }
  return -static_cast<int64_t>(backward);
}

inline double SpanFps(McapSpanCount count, McapSpanStart start, McapSpanEnd end) {
  const auto span = TimeSpan::Between(static_cast<uint64_t>(start), static_cast<uint64_t>(end),
                                      "mcap: a video channel span");
  return FrameRateFromSpan(static_cast<int64_t>(static_cast<uint64_t>(count)), span);
}

}
