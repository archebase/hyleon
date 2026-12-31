#include "hyleon/media/frame_rate.hpp"
#include <cmath>
#include <cstdint>
#include <vector>

using namespace ::duckdb;

extern "C" {
#include <libavutil/rational.h>
}

#include <algorithm>
#include <limits>
#include <numeric>

namespace hyleon::media {

TimeSpan TimeSpan::Between(uint64_t start_ns, uint64_t end_ns, const char* what) {
  constexpr auto kLimit = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  if (end_ns >= start_ns) {
    const auto forward = end_ns - start_ns;
    if (forward > kLimit) {
      throw InvalidInputException(
          "%s: %llu ns to %llu ns is more than %lld ns, the longest span a "
          "BIGINT carries",
          what, start_ns, end_ns, std::numeric_limits<int64_t>::max());
    }
    return FromNanoseconds(static_cast<int64_t>(forward));
  }
  const auto backward = start_ns - end_ns;
  if (backward > kLimit) {
    throw InvalidInputException(
        "%s: %llu ns to %llu ns is more than %lld ns backwards, the longest "
        "span a BIGINT carries",
        what, start_ns, end_ns, std::numeric_limits<int64_t>::max());
  }
  return FromNanoseconds(-static_cast<int64_t>(backward));
}

double FrameRateFromSpan(int64_t frames, TimeSpan span) {
  if (frames < 2) {
    return 0;
  }
  const auto span_ns = span.Nanoseconds();
  if (span_ns <= 0) {
    return 0;
  }
  return static_cast<double>(frames - 1) * 1e9 / static_cast<double>(span_ns);
}

double FrameRateFromIntervals(const std::vector<TimeSpan>& intervals) {
  const auto median = MedianInterval(intervals);
  if (median.Nanoseconds() <= 0) {
    return 0;
  }
  return 1e9 / static_cast<double>(median.Nanoseconds());
}

TimeSpan MedianInterval(const std::vector<TimeSpan>& intervals) {
  std::vector<TimeSpan> ordered(intervals);
  std::sort(ordered.begin(), ordered.end(),
            [](TimeSpan left, TimeSpan right) { return left.Nanoseconds() < right.Nanoseconds(); });
  const auto count = ordered.size();
  if (count == 0) {
    return {};
  }
  if (count % 2 == 1) {
    return ordered[count / 2];
  }
  const auto lower = ordered[count / 2 - 1].Nanoseconds();
  const auto upper = ordered[count / 2].Nanoseconds();
  return TimeSpan::FromNanoseconds(std::midpoint(lower, upper));
}

AVRational ToAvRational(double fps) {
  if (!std::isfinite(fps) || fps <= 0) {
    return AVRational{0, 1};
  }
  return av_d2q(fps, 1001);
}

AVRational ToWholeFpsAvRational(int64_t fps) {
  if (fps < 1) {
    throw InvalidInputException("a frame rate of %lld frames per second is not positive", fps);
  }
  if (fps > std::numeric_limits<int>::max()) {
    throw InvalidInputException("a frame rate of %lld frames per second is beyond %d", fps,
                                std::numeric_limits<int>::max());
  }
  return AVRational{1, static_cast<int>(fps)};
}

}
