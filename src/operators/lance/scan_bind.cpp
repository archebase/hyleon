#include <cstdint>
#include "duckdb.hpp"

#include "duckdb/hyleon/storage/lance/dataset/partition_scan.hpp"

#include <algorithm>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/comment_on_column_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/in_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/table_filter.hpp"

#include "duckdb/hyleon/extension/integer_value.hpp"
#include "duckdb/hyleon/extension/named_arguments.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/operators/lance/exec_ir.hpp"
#include "duckdb/hyleon/operators/lance/filter_ir.hpp"
#include "duckdb/hyleon/operators/lance/logical_exec.hpp"
#include "duckdb/hyleon/operators/lance/pushdown_guard.hpp"
#include "duckdb/hyleon/operators/lance/scan_bind_data.hpp"
#include "duckdb/hyleon/storage/lance/catalog/authorization.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/ffi/probe_guard.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"

#include <cmath>
#include <cstring>
#include <functional>

#include "detail/scan_internal.hpp"
#include "duckdb/hyleon/operators/lance/scan_function.hpp"

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::operators::lance {

bool TryBuildLanceColumnIndexPath(const vector<string>& names, const vector<LogicalType>& types,
                                  const ColumnIndex& col_index, string& out_path) {
  out_path.clear();
  if (col_index.IsVirtualColumn()) {
    return false;
  }

  auto col_id = col_index.GetPrimaryIndex();
  if (col_id >= names.size() || col_id >= types.size()) {
    return false;
  }

  vector<string> segments;
  segments.push_back(names[col_id]);
  auto leaf_type = types[col_id];

  std::function<bool(const vector<ColumnIndex>&)> append_children;
  append_children = [&](const vector<ColumnIndex>& children) -> bool {
    if (children.empty()) {
      return true;
    }
    if (children.size() != 1) {
      return false;
    }

    const auto& child = children[0];
    if (child.IsVirtualColumn()) {
      return false;
    }
    auto child_idx = child.GetPrimaryIndex();
    if (leaf_type.id() != LogicalTypeId::STRUCT ||
        child_idx >= StructType::GetChildCount(leaf_type)) {
      return false;
    }

    segments.push_back(StructType::GetChildName(leaf_type, child_idx).GetIdentifierName());
    leaf_type = StructType::GetChildType(leaf_type, child_idx);
    return append_children(child.GetChildIndexes());
  };

  if (!append_children(col_index.GetChildIndexes())) {
    return false;
  }

  out_path = FormatLanceFieldPath(segments);
  return !out_path.empty();
}

optional_idx LanceScanRowCount(const LanceScanBindData& bind_data) {
  if (bind_data.mem_wal_enabled) {
    if (bind_data.row_count.IsValid()) {
      return bind_data.row_count;
    }
    if (bind_data.dataset == nullptr) {
      return optional_idx::Invalid();
    }
    auto rows = lance_dataset_mem_wal_count_rows(bind_data.dataset);
    if (rows < 0) {
      return optional_idx::Invalid();
    }
    bind_data.row_count = NumericCast<idx_t>(rows);
    return bind_data.row_count;
  }
  if (!bind_data.row_count.IsValid() && bind_data.dataset != nullptr) {
    auto rows = lance_dataset_count_rows(bind_data.dataset);
    if (rows >= 0) {
      bind_data.row_count = NumericCast<idx_t>(rows);
    }
  }
  return bind_data.row_count;
}

optional_idx LanceEffectiveRowCount(const LanceScanBindData& bind_data) {
  idx_t count = 0;
  if (!bind_data.mem_wal_enabled && !bind_data.take_row_ids.empty()) {
    count = NumericCast<idx_t>(bind_data.take_row_ids.size());
  } else {
    auto rows = LanceScanRowCount(bind_data);
    if (!rows.IsValid()) {
      return optional_idx::Invalid();
    }
    count = rows.GetIndex();
  }

  if (bind_data.sampling_pushed_down) {
    auto pct = bind_data.sample_percentage / 100.0;
    pct = MaxValue<double>(0.0, MinValue<double>(1.0, pct));
    auto sampled_rows = static_cast<int64_t>(std::floor(static_cast<double>(count) * pct));
    count = NumericCast<idx_t>(sampled_rows);
  }

  if (bind_data.limit_offset_pushed_down) {
    if (bind_data.pushed_offset >= count) {
      count = 0;
    } else {
      count -= bind_data.pushed_offset;
      if (bind_data.pushed_limit.IsValid()) {
        count = MinValue<idx_t>(count, bind_data.pushed_limit.GetIndex());
      }
    }
  }
  return {count};
}

unique_ptr<NodeStatistics> LanceScanCardinality(ClientContext& context,
                                                const FunctionData* bind_data_p) {
  (void)context;
  if (bind_data_p == nullptr) {
    return nullptr;
  }
  const auto& bind_data = bind_data_p->Cast<LanceScanBindData>();

  if (bind_data.mem_wal_enabled) {
    return make_uniq<NodeStatistics>(1000, 1000);
  }
  auto count = LanceEffectiveRowCount(bind_data);
  if (!count.IsValid()) {
    return nullptr;
  }
  return make_uniq<NodeStatistics>(count.GetIndex(), count.GetIndex());
}

bool LancePushdownExpression([[maybe_unused]] ClientContext& context,
                             [[maybe_unused]] const LogicalGet& get, Expression& expr) {
  if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
    return true;
  }
  auto& func = expr.Cast<BoundFunctionExpression>();
  LanceLikeOperatorFlags like_flags;
  return !LanceLikeOperatorOf(func.Function().GetName().GetIdentifierName(), like_flags);
}

vector<PartitionStatistics> LanceScanGetPartitionStats(ClientContext& context,
                                                       GetPartitionStatsInput& input) {
  (void)context;
  if (!input.bind_data) {
    return {};
  }
  const auto& bind_data = input.bind_data->Cast<LanceScanBindData>();
  auto count = LanceEffectiveRowCount(bind_data);
  if (!count.IsValid()) {
    return {};
  }
  PartitionStatistics stats;
  stats.row_start = 0;
  stats.count = count.GetIndex();
  stats.count_type =
      bind_data.sampling_pushed_down ? CountType::COUNT_APPROXIMATE : CountType::COUNT_EXACT;
  vector<PartitionStatistics> out;
  out.push_back(stats);
  return out;
}

void PopulatePublicColumnsFromScanSchema(LanceScanBindData& bind_data) {
  const auto& scan_names = bind_data.scan_arrow_table.GetNames();
  const auto& scan_types = bind_data.scan_arrow_table.GetTypes();
  if (scan_names.size() != scan_types.size()) {
    throw InternalException("Lance scan schema returned mismatched names/types sizes");
  }

  bind_data.names.clear();
  bind_data.types.clear();
  bind_data.names.reserve(scan_names.size());
  bind_data.types.reserve(scan_types.size());
  for (idx_t i = 0; i < scan_names.size(); i++) {
    if (scan_names[i] == kLanceRowIdColumnName) {
      continue;
    }
    bind_data.names.push_back(scan_names[i]);
    bind_data.types.push_back(scan_types[i]);
  }
}

void LanceLoadScanSchema(ClientContext& context, LanceScanBindData& bind) {
  vector<Identifier> scan_names;
  LanceLoadArrowSchema(
      context, lance_get_schema_for_scan(bind.dataset), "Lance scan", bind.file_path,
      {&bind.scan_schema_root.arrow_schema, &bind.scan_arrow_table, &bind.names, &bind.types},
      bind.types, scan_names);
  PopulatePublicColumnsFromScanSchema(bind);
}

bool LanceReadExplainVerbose(const TableFunctionBindInput& input) {
  return duckdb::hyleon::extension::BooleanArgument(input, "explain_verbose", false);
}

bool IsLanceVirtualRowIdColumnId(column_t col_id) {
  return col_id == kLanceColumnIdentifierRowId;
}

bool IsLikelyHeavyColumnType(const LogicalType& type) {
  switch (type.id()) {
    case LogicalTypeId::BLOB:
      return true;
    case LogicalTypeId::LIST: {
      const auto& child = ListType::GetChildType(type);
      if (child.IsNumeric() || child.id() == LogicalTypeId::BLOB) {
        return true;
      }
      return IsLikelyHeavyColumnType(child);
    }
    case LogicalTypeId::ARRAY: {
      const auto& child = ArrayType::GetChildType(type);
      auto size = ArrayType::GetSize(type);
      if (child.id() == LogicalTypeId::BLOB) {
        return true;
      }
      if (child.IsNumeric() && size >= 256) {
        return true;
      }
      return IsLikelyHeavyColumnType(child);
    }
    case LogicalTypeId::MAP:
      return true;
    case LogicalTypeId::STRUCT: {
      const auto& children = StructType::GetChildTypes(type);
      return std::ranges::any_of(
          children, [](const auto& entry) { return IsLikelyHeavyColumnType(entry.second); });
    }
    default:
      return false;
  }
}

bool LanceDeferredMaterializationEnabled(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionFlag(context, LANCE_OPTIONS(),
                                                   kLanceOptionDeferredMaterialization);
}

virtual_column_map_t LanceGetVirtualColumns([[maybe_unused]] ClientContext& context,
                                            [[maybe_unused]] optional_ptr<FunctionData> data) {
  virtual_column_map_t result;
  result.emplace(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::ROW_TYPE));
  result.emplace(COLUMN_IDENTIFIER_EMPTY, TableColumn("", LogicalType::BOOLEAN));
  result.emplace(kLanceColumnIdentifierRowId,
                 TableColumn(kLanceRowIdColumnName, LogicalType::UBIGINT));
  return result;
}

unique_ptr<LanceScanBindData> LanceOpenScanBindData(ClientContext& context, const string& file_path,
                                                    bool explain_verbose) {
  auto result = make_uniq<LanceScanBindData>();
  result->file_path = file_path;
  result->explain_verbose = explain_verbose;

  result->dataset_entry =
      LanceGetOrOpenDatasetEntry(context, result->file_path, &result->dataset_cache_hit);
  result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
  LanceRequireDataset(result->dataset, result->file_path);
  result->mem_wal_enabled = LanceDatasetMemWalEnabled(result->dataset);

  LanceLoadScanSchema(context, *result);
  return result;
}

unique_ptr<FunctionData> LanceScanBind(ClientContext& context, TableFunctionBindInput& input,
                                       vector<LogicalType>& return_types,
                                       vector<Identifier>& names) {
  if (input.inputs.empty() ||
      duckdb::hyleon::extension::Argument(input, 0, "LanceScanBind").IsNull()) {
    throw InvalidInputException("Lance scan requires a dataset root path");
  }

  auto result = LanceOpenScanBindData(
      context, duckdb::hyleon::extension::ArgumentString(input, 0, "LanceScanBind"),
      LanceReadExplainVerbose(input));
  LanceAssignNames(names, result->names);
  return_types = result->types;
  return result;
}

void LanceScanSerialize(Serializer& serializer, const optional_ptr<FunctionData> bind_data,
                        const BoundTableFunction& function) {
  (void)function;
  const auto& bind = bind_data->Cast<LanceScanBindData>();
  serializer.WriteProperty(100, "file_path", bind.file_path);
  serializer.WriteProperty(101, "explain_verbose", bind.explain_verbose);
  serializer.WriteProperty(102, "names", bind.names);
  serializer.WriteProperty(103, "types", bind.types);
  serializer.WritePropertyWithDefault(104, "lance_filter_parts", bind.lance_pushed_filter_ir_parts,
                                      vector<string>());
  serializer.WritePropertyWithDefault(106, "sampling_pushed_down", bind.sampling_pushed_down,
                                      false);
  serializer.WritePropertyWithDefault(107, "sample_percentage", bind.sample_percentage, 0.0);
  serializer.WritePropertyWithDefault(108, "sample_seed", bind.sample_seed,
                                      static_cast<int64_t>(-1));
  serializer.WritePropertyWithDefault(109, "sample_repeatable", bind.sample_repeatable, false);
  serializer.WritePropertyWithDefault(110, "take_row_ids", bind.take_row_ids, vector<uint64_t>());
  serializer.WritePropertyWithDefault(111, "limit_offset_pushed_down",
                                      bind.limit_offset_pushed_down, false);
  serializer.WritePropertyWithDefault(
      112, "pushed_limit",
      bind.pushed_limit.IsValid() ? bind.pushed_limit.GetIndex() : DConstants::INVALID_INDEX,
      DConstants::INVALID_INDEX);
  serializer.WritePropertyWithDefault(113, "pushed_offset", bind.pushed_offset,
                                      static_cast<idx_t>(0));
  serializer.WritePropertyWithDefault(114, "pushed_predicates", bind.pushed_predicates,
                                      vector<string>());
}

unique_ptr<FunctionData> LanceScanDeserialize(Deserializer& deserializer,
                                              BoundTableFunction& function) {
  (void)function;
  auto& context = deserializer.Get<ClientContext&>();
  const auto file_path = deserializer.ReadProperty<string>(100, "file_path");
  const auto explain_verbose = deserializer.ReadProperty<bool>(101, "explain_verbose");
  auto result = LanceOpenScanBindData(context, file_path, explain_verbose);
  result->names = deserializer.ReadProperty<vector<string>>(102, "names");
  result->types = deserializer.ReadProperty<vector<LogicalType>>(103, "types");
  deserializer.ReadPropertyWithDefault<vector<string>>(104, "lance_filter_parts",
                                                       result->lance_pushed_filter_ir_parts);
  deserializer.ReadPropertyWithDefault<bool>(106, "sampling_pushed_down",
                                             result->sampling_pushed_down);
  deserializer.ReadPropertyWithDefault<double>(107, "sample_percentage", result->sample_percentage);
  deserializer.ReadPropertyWithDefault<int64_t>(108, "sample_seed", result->sample_seed);
  deserializer.ReadPropertyWithDefault<bool>(109, "sample_repeatable", result->sample_repeatable);
  deserializer.ReadPropertyWithDefault<vector<uint64_t>>(110, "take_row_ids", result->take_row_ids);
  deserializer.ReadPropertyWithDefault<bool>(111, "limit_offset_pushed_down",
                                             result->limit_offset_pushed_down);
  idx_t pushed_limit = DConstants::INVALID_INDEX;
  deserializer.ReadPropertyWithDefault<idx_t>(112, "pushed_limit", pushed_limit);
  result->pushed_limit = pushed_limit == DConstants::INVALID_INDEX ? optional_idx::Invalid()
                                                                   : optional_idx(pushed_limit);
  deserializer.ReadPropertyWithDefault<idx_t>(113, "pushed_offset", result->pushed_offset);
  deserializer.ReadPropertyWithDefault<vector<string>>(114, "pushed_predicates",
                                                       result->pushed_predicates);
  return result;
}

}  // namespace duckdb::hyleon::operators::lance
