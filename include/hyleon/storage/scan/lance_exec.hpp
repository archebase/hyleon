#pragma once

#include <string>
#include <vector>

#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"

namespace hyleon::sql {

using duckdb::ArrowSchemaWrapper;
using duckdb::ArrowTableSchema;
using duckdb::LogicalType;
using duckdb::shared_ptr;
using duckdb::TableFunction;
using duckdb::TableFunctionData;
using duckdb::vector;
using std::string;

struct LanceExecBindData : public TableFunctionData {
  string file_path;
  string exec_ir;
  string exec_ir_without_filter;
  bool filter_pushed_down = false;
  int64_t authorization_table_id = 0;

  shared_ptr<hyleon::storage::LanceDatasetCacheEntry> dataset_entry;
  void* dataset = nullptr;
  bool dataset_cache_hit = false;
  ArrowSchemaWrapper schema_root;
  ArrowTableSchema arrow_table;
  vector<string> names;
  vector<LogicalType> types;
  vector<string> pushed_predicates;

  [[nodiscard]] bool SupportStatementCache() const override {
    return false;
  }
};

TableFunction LanceExecFunction();

}  // namespace hyleon::sql
