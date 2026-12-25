#include "frame_rate.hpp"

extern "C" {
#include <libavutil/rational.h>
}

#include "catch.hpp"

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace duckdb {
namespace {

using physical_ai::FrameRateFromIntervals;
using physical_ai::FrameRateFromSpan;
using physical_ai::FrameRateFromSpanNs;
using physical_ai::MedianInterval;
using physical_ai::TimeSpan;
using physical_ai::ToAvRational;
using physical_ai::ToWholeFpsAvRational;

std::vector<TimeSpan> MillisecondIntervals(const std::vector<int64_t>& millis) {
  std::vector<TimeSpan> intervals;
  intervals.reserve(millis.size());
  for (const auto value : millis) {
    intervals.push_back(TimeSpan::FromNanoseconds(value * 1000000));
  }
  return intervals;
}

}

TEST_CASE("a jittered series reads differently as a span and as a median", "[frame_rate]") {
  const auto intervals = MillisecondIntervals({33, 33, 50});
  const auto span = TimeSpan::FromNanoseconds(116000000);
  REQUIRE((FrameRateFromSpan(4, span) == Approx(25.8620689655).epsilon(1e-9)));
  REQUIRE((FrameRateFromIntervals(intervals) == Approx(30.303030303).epsilon(1e-9)));
  REQUIRE((MedianInterval(intervals).Nanoseconds() == 33000000));
  REQUIRE((MedianInterval(intervals).Microseconds() == 33000));
  REQUIRE((MedianInterval(intervals).Seconds() == Approx(0.033).epsilon(1e-12)));
}

TEST_CASE("an even count of intervals takes the midpoint of the two middle ones", "[frame_rate]") {
  REQUIRE((MedianInterval(MillisecondIntervals({40, 20, 30, 10})).Nanoseconds() == 25000000));
  REQUIRE((MedianInterval(MillisecondIntervals({1, 2})).Microseconds() == 1500));
  REQUIRE((MedianInterval({}).Nanoseconds() == 0));
  REQUIRE((FrameRateFromIntervals({}) == 0.0));
}

TEST_CASE("a series that does not advance measures zero", "[frame_rate]") {
  REQUIRE((FrameRateFromSpan(2, TimeSpan::FromNanoseconds(1000)) == 1e9 / 1000.0));
  REQUIRE((FrameRateFromSpan(2, TimeSpan::FromNanoseconds(0)) == 0.0));
  REQUIRE((FrameRateFromSpan(2, TimeSpan::FromNanoseconds(-1000)) == 0.0));
  REQUIRE((FrameRateFromSpan(1, TimeSpan::FromNanoseconds(1000)) == 0.0));
  REQUIRE((FrameRateFromSpan(0, TimeSpan::FromNanoseconds(1000)) == 0.0));
  REQUIRE((FrameRateFromIntervals(MillisecondIntervals({0})) == 0.0));
  REQUIRE((FrameRateFromIntervals(MillisecondIntervals({-5, -1})) == 0.0));
}

TEST_CASE("nanoseconds, microseconds and seconds are the same span", "[frame_rate]") {
  const auto from_ns = TimeSpan::FromNanoseconds(116000000);
  const auto from_us = TimeSpan::FromMicroseconds(116000);
  const auto from_s = TimeSpan::FromSeconds(0.116);
  const auto between =
      TimeSpan::Between(1000000000ULL, 1116000000ULL, "frame_rate: a video channel span");
  REQUIRE((from_us.Nanoseconds() == from_ns.Nanoseconds()));
  REQUIRE((from_s.Nanoseconds() == from_ns.Nanoseconds()));
  REQUIRE((between.Nanoseconds() == from_ns.Nanoseconds()));
  REQUIRE((FrameRateFromSpan(4, from_us) == FrameRateFromSpan(4, from_ns)));
  REQUIRE((FrameRateFromSpan(4, from_s) == FrameRateFromSpan(4, from_ns)));
  REQUIRE((FrameRateFromSpan(4, between) == FrameRateFromSpan(4, from_ns)));
  REQUIRE((FrameRateFromSpanNs(4, 116000000) == FrameRateFromSpan(4, from_us)));

  std::vector<TimeSpan> microsecond_intervals;
  microsecond_intervals.push_back(TimeSpan::FromMicroseconds(33000));
  microsecond_intervals.push_back(TimeSpan::FromMicroseconds(33000));
  microsecond_intervals.push_back(TimeSpan::FromMicroseconds(50000));
  REQUIRE((FrameRateFromIntervals(microsecond_intervals) ==
           FrameRateFromIntervals(MillisecondIntervals({33, 33, 50}))));
}

TEST_CASE("a span past a BIGINT is refused in either direction", "[frame_rate]") {
  const auto beyond = (static_cast<uint64_t>(1) << 63U) + 1U;
  REQUIRE_THROWS_AS(TimeSpan::Between(0, beyond, "frame_rate: a video channel span"),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(TimeSpan::Between(beyond, 1, "frame_rate: a video channel span"),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(TimeSpan::FromMicroseconds(std::numeric_limits<int64_t>::max()),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(TimeSpan::FromMicroseconds(std::numeric_limits<int64_t>::min()),
                    duckdb::InvalidInputException);
  const auto widest = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  REQUIRE((TimeSpan::Between(0, widest, "frame_rate: a video channel span").Nanoseconds() ==
           std::numeric_limits<int64_t>::max()));
  REQUIRE((TimeSpan::Between(widest, 0, "frame_rate: a video channel span").Nanoseconds() ==
           -std::numeric_limits<int64_t>::max()));
}

TEST_CASE("a seconds span past a BIGINT is refused instead of wrapping", "[frame_rate]") {
  REQUIRE_THROWS_AS(TimeSpan::FromSeconds(9.3e9), duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(TimeSpan::FromSeconds(-9.3e9), duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(TimeSpan::FromSeconds(1e300), duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(TimeSpan::FromSeconds(NAN), duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(TimeSpan::FromSeconds(HUGE_VAL), duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(TimeSpan::FromSeconds(-HUGE_VAL), duckdb::InvalidInputException);
  const auto widest = static_cast<double>(std::numeric_limits<int64_t>::max()) / 1e9;
  REQUIRE((TimeSpan::FromSeconds(9223372036.0).Nanoseconds() == 9223372036000000000LL));
  REQUIRE_THROWS_AS(TimeSpan::FromSeconds(widest), duckdb::InvalidInputException);
}

TEST_CASE("a median interval at the int64 edge keeps the midpoint inside the range",
          "[frame_rate]") {
  const auto highest = std::numeric_limits<int64_t>::max();
  const auto lowest = std::numeric_limits<int64_t>::min();
  REQUIRE((MedianInterval({TimeSpan::FromNanoseconds(highest), TimeSpan::FromNanoseconds(highest)})
               .Nanoseconds() == highest));
  REQUIRE((MedianInterval({TimeSpan::FromNanoseconds(lowest), TimeSpan::FromNanoseconds(lowest)})
               .Nanoseconds() == lowest));
  REQUIRE((MedianInterval({TimeSpan::FromNanoseconds(lowest), TimeSpan::FromNanoseconds(highest)})
               .Nanoseconds() == -1));
  REQUIRE(
      (MedianInterval({TimeSpan::FromNanoseconds(highest - 2), TimeSpan::FromNanoseconds(highest)})
           .Nanoseconds() == highest - 1));
}

TEST_CASE("a derived frame rate becomes a rational the two writers agreed to differ on",
          "[frame_rate]") {
  const auto slow = ToAvRational(29.97);
  REQUIRE((slow.num == 989));
  REQUIRE((slow.den == 33));
  REQUIRE((static_cast<double>(slow.num) / slow.den == Approx(29.97).epsilon(1e-3)));
  REQUIRE((slow.den <= 1001));
  const auto regular = ToAvRational(30.0);
  REQUIRE((regular.num == 30));
  REQUIRE((regular.den == 1));
  REQUIRE((ToAvRational(0.0).num == 0));
  REQUIRE((ToAvRational(-1.0).den == 1));

  const auto whole = ToWholeFpsAvRational(30);
  REQUIRE((whole.num == 1));
  REQUIRE((whole.den == 30));
  REQUIRE_THROWS_AS(ToWholeFpsAvRational(0), duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(ToWholeFpsAvRational(-5), duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(ToWholeFpsAvRational(static_cast<int64_t>(std::numeric_limits<int>::max()) + 1),
                    duckdb::InvalidInputException);
}

}
