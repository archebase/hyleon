#include "hyleon/metadata/partition_bounds.hpp"
#include <optional>
#include <vector>

#include "catch.hpp"

using namespace ::hyleon::metadata;
using ::hyleon::metadata::PartitionBoundsError;
using ::hyleon::metadata::PartitionRange;
using ::hyleon::metadata::SelectPartitionRanges;
using ::hyleon::metadata::ValidatePartitionRanges;

TEST_CASE("partition ranges must be ordered and non-overlapping", "[metadata][partition]") {
  REQUIRE_NOTHROW(ValidatePartitionRanges({{0, 2500}, {2500, 5000}}));
  REQUIRE_THROWS_AS(ValidatePartitionRanges({{0, 2500}, {2400, 5000}}), PartitionBoundsError);
  REQUIRE_THROWS_AS(ValidatePartitionRanges({{0, 0}}), PartitionBoundsError);
  REQUIRE_THROWS_AS(ValidatePartitionRanges({{5000, 2500}}), PartitionBoundsError);
}

TEST_CASE("partition selection is inclusive at the lower bound and half-open at the upper",
          "[metadata][partition]") {
  const std::vector<PartitionRange> ranges = {{0, 2500}, {2500, 5000}, {5000, 7500}};
  REQUIRE((SelectPartitionRanges(ranges, 2500, 2500).size() == 1));
  REQUIRE((SelectPartitionRanges(ranges, 2500, 2500)[0].lower == 2500));
  REQUIRE((SelectPartitionRanges(ranges, 2499, 2499)[0].lower == 0));
  REQUIRE((SelectPartitionRanges(ranges, std::nullopt, std::nullopt).size() == 3));
  REQUIRE((SelectPartitionRanges(ranges, std::nullopt, 2600).size() == 2));
  REQUIRE((SelectPartitionRanges(ranges, 6000, std::nullopt).size() == 1));
  REQUIRE((SelectPartitionRanges(ranges, 8000, std::nullopt).empty()));
}
