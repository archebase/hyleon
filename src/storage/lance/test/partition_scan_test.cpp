#include "duckdb/hyleon/storage/lance/dataset/partition_scan.hpp"
#include <optional>
#include <vector>

#include "catch.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "hyleon/metadata/partition_bounds.hpp"
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

TEST_CASE("literal partition filters produce generic bounds", "[partition_scan]") {
  duckdb::LegacyConstantFilter filter(duckdb::ExpressionType::COMPARE_EQUAL,
                                      duckdb::Value::BIGINT(150));
  auto bounds = duckdb::hyleon::storage::lance::dataset::PartitionBoundsFromFilter(&filter);
  REQUIRE(bounds.first.has_value());
  REQUIRE(bounds.second.has_value());
  REQUIRE((bounds.first.value_or(-1) == 150));
  REQUIRE((bounds.second.value_or(-1) == 150));
}

TEST_CASE("partition scan selects intersecting leaves and marks full scan", "[partition_scan]") {
  using ::duckdb::hyleon::storage::lance::dataset::LancePartitionLeaf;
  using ::hyleon::metadata::PartitionRange;
  const std::vector<LancePartitionLeaf> leaves = {
      {{0, 100}, "p0"}, {{100, 200}, "p1"}, {{200, 300}, "p2"}};
  duckdb::hyleon::storage::lance::dataset::LancePartitionScanPlan plan;
  plan.leaves = leaves;
  plan.selection =
      duckdb::hyleon::storage::lance::dataset::SelectLancePartitionLeaves(plan.leaves, 110, 110);
  REQUIRE(!plan.selection.full_scan);
  REQUIRE((plan.selected_count() == 1));
  REQUIRE((plan.pruned_count() == 2));
  REQUIRE((plan.selection.selected[0].location == "p1"));
  plan.selection = duckdb::hyleon::storage::lance::dataset::SelectLancePartitionLeaves(
      plan.leaves, std::nullopt, std::nullopt);
  REQUIRE(plan.selection.full_scan);
  REQUIRE((plan.selected_count() == 3));
  REQUIRE((plan.pruned_count() == 0));
}
