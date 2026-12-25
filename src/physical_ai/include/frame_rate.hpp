#ifndef HYLEON_PHYSICAL_AI_FRAME_RATE_HPP
#define HYLEON_PHYSICAL_AI_FRAME_RATE_HPP

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "duckdb.hpp"

struct AVRational;

namespace duckdb::physical_ai {

class TimeSpan {
public:
  TimeSpan() = default;

  static TimeSpan FromSeconds(double seconds) {
    TimeSpan span;
    span.ns_ = SecondsToNs(seconds);
    return span;
  }

  static TimeSpan FromMicroseconds(int64_t micros) {
    TimeSpan span;
    span.ns_ = MicrosToNs(micros);
    return span;
  }

  static TimeSpan FromNanoseconds(int64_t nanos) {
    TimeSpan span;
    span.ns_ = nanos;
    return span;
  }

  static TimeSpan Between(uint64_t start_ns, uint64_t end_ns, const char* what);

  [[nodiscard]] int64_t Nanoseconds() const {
    return ns_;
  }

  [[nodiscard]] int64_t Microseconds() const {
    return ns_ / 1000;
  }

  [[nodiscard]] double Seconds() const {
    return static_cast<double>(ns_) / 1e9;
  }

private:
  static int64_t SecondsToNs(double seconds) {
    if (!std::isfinite(seconds)) {
      throw InvalidInputException("%f s is not finite and has no nanosecond span", seconds);
    }
    const double nanoseconds = seconds * 1e9;
    constexpr double kLimit = 9223372036854775808.0;
    if (nanoseconds < -kLimit || nanoseconds >= kLimit) {
      throw InvalidInputException("%f s is beyond the range a time span carries", seconds);
    }
    return std::llround(nanoseconds);
  }

  static int64_t MicrosToNs(int64_t micros) {
    constexpr auto kLimit = std::numeric_limits<int64_t>::max() / 1000;
    if (micros > kLimit || micros < -kLimit) {
      throw InvalidInputException("%s us is beyond the range a time span carries",
                                  std::to_string(micros).c_str());
    }
    return micros * 1000;
  }

  int64_t ns_ = 0;
};

double FrameRateFromSpan(int64_t frames, TimeSpan span);

inline double FrameRateFromSpanNs(int64_t frames, int64_t span_ns) {
  return FrameRateFromSpan(frames, TimeSpan::FromNanoseconds(span_ns));
}

double FrameRateFromIntervals(const std::vector<TimeSpan>& intervals);

TimeSpan MedianInterval(const std::vector<TimeSpan>& intervals);

AVRational ToAvRational(double fps);

AVRational ToWholeFpsAvRational(int64_t fps);

}

#endif
