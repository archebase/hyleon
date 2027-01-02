#pragma once

#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/dataset/partition_scan.hpp"

#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/expression.hpp"

#include <cstdint>

namespace duckdb {
class TableCatalogEntry;

}

namespace hyleon::sql {

using duckdb::ArrowSchemaWrapper;
using duckdb::ArrowTableSchema;
using duckdb::ColumnIndex;
using duckdb::Expression;
using duckdb::LogicalType;
using duckdb::optional_ptr;
using duckdb::shared_ptr;
using duckdb::TableCatalogEntry;
using duckdb::TableFunctionData;
using duckdb::unique_ptr;
using duckdb::vector;
using hyleon::storage::LanceDatasetCacheEntry;
using std::string;

struct LanceScanBindData : public TableFunctionData {
  string file_path;
  bool explain_verbose = false;
  shared_ptr<LanceDatasetCacheEntry> dataset_entry;
  void* dataset = nullptr;
  bool dataset_cache_hit = false;
  bool mem_wal_enabled = false;
  ArrowSchemaWrapper scan_schema_root;
  ArrowTableSchema scan_arrow_table;
  vector<string> names;
  vector<LogicalType> types;
  vector<string> lance_pushed_filter_ir_parts;
  vector<string> pushdown_verdicts;
  vector<string> pushed_predicates;
  vector<unique_ptr<Expression>> parameter_filters;
  vector<ColumnIndex> parameter_filter_column_ids;
  optional_idx parameter_filter_table_index;
  optional_ptr<TableCatalogEntry> table_entry = nullptr;
  string partition_column;
  struct PartitionLeaf {
    ::hyleon::metadata::PartitionRange range;
    string path;
    shared_ptr<LanceDatasetCacheEntry> entry;
    void* dataset = nullptr;
  };
  vector<PartitionLeaf> partition_leaves;
  vector<string> partition_leaf_paths;
  bool partition_full_scan = false;
  idx_t partition_selected_count = 0;
  idx_t partition_pruned_count = 0;

  bool sampling_pushed_down = false;
  double sample_percentage = 0.0;
  int64_t sample_seed = -1;
  bool sample_repeatable = false;
  vector<uint64_t> take_row_ids;

  bool limit_offset_pushed_down = false;
  optional_idx pushed_limit = optional_idx::Invalid();
  idx_t pushed_offset = 0;

  mutable optional_idx row_count;

  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }
};

optional_idx LanceScanRowCount(const LanceScanBindData& bind_data);

}  // namespace hyleon::sql
