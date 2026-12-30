#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/pgwire/catalog_display.hpp"

namespace duckdb::hyleon::storage::lance::catalog::detail {

using namespace ::hyleon::pgwire;

struct ResolvedTable {
  int64_t table_id = 0;
  std::string catalog_name;
  std::string schema_name;
  std::string table_name;
  std::string location;
  bool read_only = false;
  std::string fragments_json;
  int64_t fragments_version = 0;
};

struct ParsedColumnStatistics {
  std::string name;
  std::optional<int64_t> null_count;
  std::optional<double> distinct_count;
  std::optional<std::string> minimum;
  std::optional<std::string> maximum;
};

DatasetMeasurement MeasureDataset(duckdb::ClientContext& context, const std::string& location);
int64_t MeasureReclaimableAt(duckdb::ClientContext& context, const std::string& location);
std::vector<ParsedColumnStatistics> ParseColumnStatistics(const std::string& json);
std::vector<std::string> ParseColumnsJson(const std::string& json);
std::vector<FragmentDisplay> ParseFragmentsJson(const std::string& json);
std::optional<std::vector<FragmentDisplay>> LoadFragments(duckdb::ClientContext& context,
                                                          ::hyleon::metadata::MetadataStore& store,
                                                          const ResolvedTable& table,
                                                          std::string* out_json = nullptr);
int64_t CurrentStatisticsRowCount(::hyleon::metadata::MetadataStore& store, int64_t table_id,
                                  const std::string& dataset_version);

}  // namespace duckdb::hyleon::storage::lance::catalog::detail
