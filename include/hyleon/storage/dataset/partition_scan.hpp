#pragma once

#include "duckdb/planner/filter/constant_filter.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/partition_bounds.hpp"

#include <optional>
#include <string>
#include <vector>
using namespace ::hyleon::metadata;

namespace hyleon::storage {
using namespace ::duckdb;

struct LancePartitionLeaf {
  ::hyleon::metadata::PartitionRange range;
  std::string location;
};

struct LancePartitionSelection {
  std::vector<LancePartitionLeaf> selected;
  bool full_scan = false;
  [[nodiscard]] std::size_t pruned_count(std::size_t total) const {
    return total >= selected.size() ? total - selected.size() : 0;
  }
};

struct LancePartitionScanPlan {
  std::vector<LancePartitionLeaf> leaves;
  LancePartitionSelection selection;

  [[nodiscard]] std::size_t selected_count() const {
    return selection.selected.size();
  }
  [[nodiscard]] std::size_t pruned_count() const {
    return selection.pruned_count(leaves.size());
  }
  [[nodiscard]] const char* mode() const {
    return selection.full_scan ? "full-scan" : "predicate";
  }
};

inline std::vector<LancePartitionLeaf> PartitionLeavesFromMetadata(
    const std::vector<::hyleon::metadata::PartitionInfo>& partitions) {
  std::vector<LancePartitionLeaf> leaves;
  leaves.reserve(partitions.size());
  for (const auto& partition : partitions) {
    if (partition.status != "ACTIVE") {
      continue;
    }
    leaves.push_back({{partition.lower_bound, partition.upper_bound}, partition.location});
  }
  return leaves;
}

inline LancePartitionSelection SelectLancePartitionLeaves(
    const std::vector<LancePartitionLeaf>& leaves, std::optional<int64_t> lower,
    std::optional<int64_t> upper) {
  std::vector<::hyleon::metadata::PartitionRange> ranges;
  ranges.reserve(leaves.size());
  for (const auto& leaf : leaves) {
    ranges.push_back(leaf.range);
  }
  auto ranges_selected = ::hyleon::metadata::SelectPartitionRanges(ranges, lower, upper);
  LancePartitionSelection result;
  result.full_scan = !lower.has_value() && !upper.has_value();
  for (const auto& range : ranges_selected) {
    for (const auto& leaf : leaves) {
      if (leaf.range.lower == range.lower && leaf.range.upper == range.upper) {
        result.selected.push_back(leaf);
        break;
      }
    }
  }
  return result;
}

inline std::pair<std::optional<int64_t>, std::optional<int64_t>> PartitionBoundsFromFilter(
    const duckdb::TableFilter* filter) {
  if (filter == nullptr ||
      filter->filter_type != duckdb::TableFilterType::LEGACY_CONSTANT_COMPARISON) {
    return {std::nullopt, std::nullopt};
  }
  const auto& comparison = filter->Cast<duckdb::LegacyConstantFilter>();
  if (comparison.constant.IsNull() ||
      comparison.constant.type().id() != duckdb::LogicalTypeId::BIGINT) {
    return {std::nullopt, std::nullopt};
  }
  const int64_t value = comparison.constant.GetValue<int64_t>();
  switch (comparison.comparison_type) {
    case duckdb::ExpressionType::COMPARE_EQUAL:
      return {value, value};
    case duckdb::ExpressionType::COMPARE_GREATERTHAN:
    case duckdb::ExpressionType::COMPARE_GREATERTHANOREQUALTO:
      return {value, std::nullopt};
    case duckdb::ExpressionType::COMPARE_LESSTHAN:
    case duckdb::ExpressionType::COMPARE_LESSTHANOREQUALTO:
      return {std::nullopt, value};
    default:
      return {std::nullopt, std::nullopt};
  }
}

}
