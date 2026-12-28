#include <cstdint>
#include "duckdb.hpp"

#include "exception_classify.hpp"
#include "lance_partition_scan.hpp"
#include "pgwire/bool_text.hpp"

#include <algorithm>
#include <chrono>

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
#include "duckdb/main/config.hpp"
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

#include "exception_runner.hpp"
#include "integer_value.hpp"
#include "lance_arrow_compat.hpp"
#include "lance_authorization.hpp"
#include "lance_catalog_registry.hpp"
#include "lance_common.hpp"
#include "lance_dataset_cache.hpp"
#include "lance_exec_ir.hpp"
#include "lance_ffi.hpp"
#include "lance_filter_ir.hpp"
#include "lance_logical_exec.hpp"
#include "lance_probe_guard.hpp"
#include "lance_pushdown_guard.hpp"
#include "lance_scan_bind_data.hpp"
#include "lance_table_entry.hpp"
#include "named_arguments.hpp"
#include "positional_arguments.hpp"
#include "session_option.hpp"
#include "string_util.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace duckdb {

namespace {

TableFunction LanceExecFunction();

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

}

static constexpr column_t LANCE_COLUMN_IDENTIFIER_ROW_ID = UINT64_C(9223372036854775900);

static constexpr const char* LANCE_ROWID_POINT_LOOKUP_ERROR =
    "Lance point lookup requires non-negative integer rowid/_rowid values";

static constexpr uint64_t DEFERRED_AVG_BYTES_THRESHOLD = 1024;

namespace {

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
    if (scan_names[i] == LANCE_ROW_ID_COLUMN_NAME) {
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
  return physical_ai::BooleanArgument(input, "explain_verbose", false);
}

bool IsLanceVirtualRowIdColumnId(column_t col_id) {
  return col_id == LANCE_COLUMN_IDENTIFIER_ROW_ID;
}

bool ExpressionReferencesLanceRowId(const LogicalGet& get, unique_ptr<Expression>& expr) {
  const auto& col_ids = get.GetColumnIds();
  bool references_row_id = false;
  ExpressionIterator::EnumerateExpression(expr, [&](Expression& node) {
    if (node.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
      return;
    }
    const auto& binding = node.Cast<BoundColumnRefExpression>().Binding();
    if (binding.table_index != get.table_index || binding.column_index >= col_ids.size()) {
      return;
    }
    auto col_id = col_ids[binding.column_index].GetPrimaryIndex();
    if (col_id == COLUMN_IDENTIFIER_ROW_ID || IsLanceVirtualRowIdColumnId(col_id)) {
      references_row_id = true;
    }
  });
  return references_row_id;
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
  return physical_ai::ReadOptionFlag(context, LANCE_OPTIONS(),
                                     LANCE_OPTION_DEFERRED_MATERIALIZATION);
}

virtual_column_map_t LanceGetVirtualColumns([[maybe_unused]] ClientContext& context,
                                            [[maybe_unused]] optional_ptr<FunctionData> data) {
  virtual_column_map_t result;
  result.emplace(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::ROW_TYPE));
  result.emplace(COLUMN_IDENTIFIER_EMPTY, TableColumn("", LogicalType::BOOLEAN));
  result.emplace(LANCE_COLUMN_IDENTIFIER_ROW_ID,
                 TableColumn(LANCE_ROW_ID_COLUMN_NAME, LogicalType::UBIGINT));
  return result;
}

struct LanceScanExplainOutput {
  string plan;
  string error;
};

bool TryLanceExplainDatasetScan(void* dataset, const vector<string>* columns,
                                const string* filter_ir, const optional_idx& pushed_limit,
                                idx_t pushed_offset, bool verbose, LanceScanExplainOutput& out) {
  out = {};

  if (dataset == nullptr) {
    out.error = "dataset is null";
    return false;
  }

  vector<const char*> col_ptrs =
      columns != nullptr ? LanceStringPointerArray(*columns) : vector<const char*>{};

  const uint8_t* filter_ptr = nullptr;
  idx_t filter_len = 0;
  if ((filter_ir != nullptr) && !filter_ir->empty()) {
    filter_ptr = const_data_ptr_cast(filter_ir->data());
    filter_len = NumericCast<idx_t>(filter_ir->size());
  }

  auto limit_i64 = pushed_limit.IsValid() ? NumericCast<int64_t>(pushed_limit.GetIndex())
                                          : static_cast<int64_t>(-1);
  auto offset_i64 = NumericCast<int64_t>(pushed_offset);

  const auto* plan_ptr = lance_explain_dataset_scan_ir(
      dataset, col_ptrs.empty() ? nullptr : col_ptrs.data(), col_ptrs.size(), filter_ptr,
      NumericCast<size_t>(filter_len), limit_i64, offset_i64, verbose ? 1 : 0);
  if (plan_ptr == nullptr) {
    out.error = LanceErrorRawText(LanceConsumeLastError());
    return false;
  }

  out.plan = LanceTakeFfiString(plan_ptr);
  return true;
}

}

struct LanceScanGlobalState : public GlobalTableFunctionState {
  std::atomic<idx_t> next_fragment_idx{0};
  std::atomic<idx_t> lines_read{0};
  std::atomic<idx_t> record_batches{0};
  std::atomic<idx_t> record_batch_rows{0};
  std::atomic<idx_t> streams_opened{0};
  std::atomic<idx_t> filter_pushdown_fallbacks{0};
  std::atomic<idx_t> bytes_decoded{0};

  bool collect_metrics = false;
  vector<string> pushed_predicates;
  vector<string> rejected_predicates;

  bool use_dataset_scanner = false;
  bool sampling_pushed_down = false;
  double sample_percentage = 0.0;
  int64_t sample_seed = -1;
  bool sample_repeatable = false;
  bool use_dataset_take = false;
  bool limit_offset_pushed_down = false;
  optional_idx pushed_limit = optional_idx::Invalid();
  idx_t pushed_offset = 0;

  vector<uint64_t> take_row_ids;
  vector<uint64_t> fragment_ids;
  idx_t max_threads = 1;
  bool small_fragment_scanner = false;
  int64_t fragment_readahead = 2;
  std::chrono::steady_clock::time_point started_at = std::chrono::steady_clock::now();
  std::atomic<int64_t> finished_at_ns{0};
  std::atomic<idx_t> active_local_states{0};

  vector<idx_t> projection_ids;
  vector<LogicalType> scanned_types;

  vector<LogicalType> scan_converted_types;

  vector<idx_t> output_to_scan_converted_idx;
  vector<bool> output_is_duckdb_rowid;
  vector<bool> output_is_empty;

  vector<column_t> scan_column_ids;
  vector<string> scan_column_names;
  string lance_filter_ir;
  bool filter_pushed_down = false;

  bool count_only = false;
  idx_t count_only_total_rows = 0;
  std::atomic<idx_t> count_only_offset{0};

  bool deferred_materialization = false;
  vector<string> deferred_column_names;
  vector<LogicalType> deferred_column_types;
  vector<idx_t> output_to_deferred_idx;
  idx_t rowid_scan_converted_idx = DConstants::INVALID_INDEX;

  std::atomic<bool> explain_computed{false};
  string explain_plan;
  string explain_error;
  std::mutex explain_mutex;

  [[nodiscard]] idx_t MaxThreads() const override {
    return max_threads;
  }
  [[nodiscard]] bool CanRemoveFilterColumns() const {
    return !projection_ids.empty();
  }
};

struct LanceScanLocalState : public ArrowScanLocalState {
  explicit LanceScanLocalState(unique_ptr<ArrowArrayWrapper> current_chunk, ClientContext& context)
      : ArrowScanLocalState(std::move(current_chunk), context), filter_sel(STANDARD_VECTOR_SIZE) {}

  DataChunk scan_converted;
  DataChunk deferred_converted;
  shared_ptr<ArrowArrayWrapper> deferred_arrow_owner;
  void* stream = nullptr;
  LanceScanGlobalState* global_state = nullptr;
  idx_t fragment_pos = 0;
  idx_t partition_leaf_idx = 0;
  bool filter_pushed_down = false;
  bool eof_marked = false;
  SelectionVector filter_sel;

  ~LanceScanLocalState() override {
    if (stream != nullptr) {
      lance_close_stream(stream);
    }
  }
  LanceScanLocalState(const LanceScanLocalState&) = delete;
  LanceScanLocalState& operator=(const LanceScanLocalState&) = delete;
  LanceScanLocalState(LanceScanLocalState&&) = delete;
  LanceScanLocalState& operator=(LanceScanLocalState&&) = delete;
};

struct LanceExecBindData : public TableFunctionData {
  string file_path;
  string exec_ir;
  string exec_ir_without_filter;
  bool filter_pushed_down = false;
  int64_t authorization_table_id = 0;

  shared_ptr<LanceDatasetCacheEntry> dataset_entry;
  void* dataset = nullptr;
  bool dataset_cache_hit = false;
  ArrowSchemaWrapper schema_root;
  ArrowTableSchema arrow_table;
  vector<string> names;
  vector<LogicalType> types;
  vector<string> pushed_predicates;

  bool SupportStatementCache() const override {
    return false;
  }
};

namespace {

bool LanceSupportsPushdownType(const FunctionData& bind_data, idx_t col_idx) {
  const auto& scan_bind = bind_data.Cast<LanceScanBindData>();
  if (col_idx >= scan_bind.types.size()) {
    return false;
  }
  return LanceFilterIRSupportsLogicalType(scan_bind.types[col_idx]);
}

bool TryParseRowIdValue(const Value& value, uint64_t& out) {
  const auto row_id = physical_ai::TryReadUnsignedIntegerValue(value);
  if (!row_id) {
    return false;
  }
  out = *row_id;
  return true;
}

void CastRowIdToDuckDBRowType(Vector& src, Vector& dst, idx_t count) {
  if (count == 0) {
    return;
  }
  if (src.GetType() != LogicalType::UBIGINT || dst.GetType() != LogicalType::ROW_TYPE) {
    throw InternalException("Invalid rowid cast types");
  }

  UnifiedVectorFormat format;
  src.ToUnifiedFormat(format);
  const std::span<const uint64_t> src_data(UnifiedVectorFormat::GetData<uint64_t>(format),
                                           STANDARD_VECTOR_SIZE);

  dst.SetVectorType(VectorType::FLAT_VECTOR);
  const std::span<int64_t> dst_data(FlatVector::GetDataMutable<int64_t>(dst), count);
  auto& dst_validity = FlatVector::ValidityMutable(dst);
  dst_validity.SetAllValid(count);

  for (idx_t i = 0; i < count; i++) {
    auto idx = format.sel->get_index(i);
    if (!format.validity.RowIsValid(idx)) {
      dst_validity.SetInvalid(i);
      continue;
    }
    auto v = src_data[idx];
    if (v > NumericLimits<int64_t>::Maximum()) {
      throw InvalidInputException("Lance rowid values must fit in signed 64-bit integers");
    }
    dst_data[i] = NumericCast<int64_t>(v);
  }
}

bool TryExtractTakeRowIdsFromFilter(const TableFilter& filter, vector<uint64_t>& out_row_ids) {
  switch (filter.filter_type) {
    case TableFilterType::LEGACY_IN_FILTER: {
      const auto& in = filter.Cast<LegacyInFilter>();
      out_row_ids.reserve(out_row_ids.size() + in.values.size());
      for (const auto& v : in.values) {
        uint64_t row_id = 0;
        if (!TryParseRowIdValue(v, row_id)) {
          throw InvalidInputException(LANCE_ROWID_POINT_LOOKUP_ERROR);
        }
        out_row_ids.push_back(row_id);
      }
      return true;
    }
    case TableFilterType::LEGACY_CONSTANT_COMPARISON: {
      const auto& cmp = filter.Cast<LegacyConstantFilter>();
      if (cmp.comparison_type != ExpressionType::COMPARE_EQUAL) {
        return false;
      }
      uint64_t row_id = 0;
      if (!TryParseRowIdValue(cmp.constant, row_id)) {
        throw InvalidInputException(LANCE_ROWID_POINT_LOOKUP_ERROR);
      }
      out_row_ids.push_back(row_id);
      return true;
    }
    case TableFilterType::LEGACY_OPTIONAL_FILTER: {
      const auto& opt = filter.Cast<LegacyOptionalFilter>();
      if (!opt.child_filter) {
        return false;
      }
      return TryExtractTakeRowIdsFromFilter(*opt.child_filter, out_row_ids);
    }
    default:
      return false;
  }
}

bool IsTakeRowIdFilter(const TableFilter& filter) {
  switch (filter.filter_type) {
    case TableFilterType::LEGACY_IN_FILTER:
      return true;
    case TableFilterType::LEGACY_CONSTANT_COMPARISON: {
      const auto& cmp = filter.Cast<LegacyConstantFilter>();
      return cmp.comparison_type == ExpressionType::COMPARE_EQUAL;
    }
    case TableFilterType::LEGACY_OPTIONAL_FILTER: {
      const auto& opt = filter.Cast<LegacyOptionalFilter>();
      if (!opt.child_filter) {
        return false;
      }
      return IsTakeRowIdFilter(*opt.child_filter);
    }
    default:
      return false;
  }
}

bool TryExtractTakeRowIdsFromFilters(const TableFilterSet& filters, const idx_t row_id_col_idx,
                                     vector<uint64_t>& out_row_ids) {
  auto filter = filters.TryGetFilterByColumnIndex(ProjectionIndex(row_id_col_idx));
  if (!filter) {
    return false;
  }
  return TryExtractTakeRowIdsFromFilter(*filter, out_row_ids);
}

struct LanceRowIdFilterExtractor {
  TableIndex table_index;
  vector<ColumnIndex> col_ids;

  [[nodiscard]] bool IsRowIdRef(const BoundColumnRefExpression& colref) const {
    const auto& binding = colref.Binding();
    if (binding.table_index != table_index || binding.column_index >= col_ids.size()) {
      return false;
    }
    auto col_id = col_ids[binding.column_index].GetPrimaryIndex();
    return col_id == COLUMN_IDENTIFIER_ROW_ID || IsLanceVirtualRowIdColumnId(col_id);
  }

  bool TryExtractEquality(const Expression& lhs, const Expression& rhs,
                          vector<uint64_t>& out) const {
    if (lhs.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
        rhs.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
      return false;
    }
    const auto& colref = lhs.Cast<BoundColumnRefExpression>();
    if (!IsRowIdRef(colref)) {
      return false;
    }
    uint64_t row_id = 0;
    const auto& v = rhs.Cast<BoundConstantExpression>().GetValue();
    if (!TryParseRowIdValue(v, row_id)) {
      throw InvalidInputException(LANCE_ROWID_POINT_LOOKUP_ERROR);
    }
    out.clear();
    out.push_back(row_id);
    return true;
  }

  bool TryExtract(const Expression& expr, vector<uint64_t>& out) const {
    if (expr.GetExpressionType() == ExpressionType::COMPARE_IN &&
        expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR) {
      const auto& op = expr.Cast<BoundOperatorExpression>();
      const auto& children = op.GetChildren();
      if (children.size() <= 1 || !children[0] ||
          children[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
        return false;
      }
      auto& colref = children[0]->Cast<BoundColumnRefExpression>();
      if (!IsRowIdRef(colref)) {
        return false;
      }
      out.clear();
      out.reserve(children.size() - 1);
      for (idx_t i = 1; i < children.size(); i++) {
        const auto& child = children[i];
        if (!child || child->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
          return false;
        }
        uint64_t row_id = 0;
        const auto& v = child->Cast<BoundConstantExpression>().GetValue();
        if (!TryParseRowIdValue(v, row_id)) {
          throw InvalidInputException(LANCE_ROWID_POINT_LOOKUP_ERROR);
        }
        out.push_back(row_id);
      }
      return true;
    }

    if (expr.GetExpressionType() == ExpressionType::COMPARE_EQUAL &&
        BoundComparisonExpression::IsComparison(expr)) {
      const auto& cmp = expr.Cast<BoundFunctionExpression>();
      const auto& left = BoundComparisonExpression::Left(cmp);
      const auto& right = BoundComparisonExpression::Right(cmp);
      if (TryExtractEquality(left, right, out)) {
        return true;
      }
      return TryExtractEquality(right, left, out);
    }

    if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR &&
        expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
      const auto& conj = expr.Cast<BoundConjunctionExpression>();
      const auto& children = conj.GetChildren();
      vector<uint64_t> child_out;
      out.clear();
      out.reserve(children.size());
      for (const auto& child : children) {
        if (!child) {
          return false;
        }
        child_out.clear();
        if (!TryExtract(*child, child_out) || child_out.empty()) {
          return false;
        }
        out.insert(out.end(), child_out.begin(), child_out.end());
      }
      return !out.empty();
    }

    return false;
  }
};

void LanceApplyPartitionBounds(LogicalGet& get, LanceScanBindData& scan_bind) {
  for (idx_t index = 0; index < scan_bind.names.size(); index++) {
    if (scan_bind.names[index] != scan_bind.partition_column) {
      continue;
    }
    auto filter = get.table_filters.TryGetFilterByColumnIndex(ProjectionIndex(index));
    auto bounds = PartitionBoundsFromFilter(filter.get());
    if (!bounds.first.has_value() && !bounds.second.has_value()) {
      break;
    }
    std::vector<LancePartitionLeaf> leaves;
    leaves.reserve(scan_bind.partition_leaves.size());
    for (const auto& leaf : scan_bind.partition_leaves) {
      leaves.push_back({leaf.range, leaf.path});
    }
    auto selection = SelectLancePartitionLeaves(leaves, bounds.first, bounds.second);
    std::vector<LanceScanBindData::PartitionLeaf> selected;
    for (const auto& chosen : selection.selected) {
      for (auto& leaf : scan_bind.partition_leaves) {
        if (leaf.path == chosen.location) {
          selected.push_back(std::move(leaf));
        }
      }
    }
    scan_bind.partition_leaves = std::move(selected);
    scan_bind.partition_leaf_paths.clear();
    for (const auto& leaf : scan_bind.partition_leaves) {
      scan_bind.partition_leaf_paths.push_back(leaf.path);
    }
    scan_bind.partition_full_scan = false;
    scan_bind.partition_selected_count = scan_bind.partition_leaves.size();
    scan_bind.partition_pruned_count = leaves.size() - scan_bind.partition_leaves.size();
    break;
  }
}

void LancePushdownComplexFilter([[maybe_unused]] ClientContext& context, LogicalGet& get,
                                FunctionData* bind_data, vector<unique_ptr<Expression>>& filters) {
  if ((bind_data == nullptr) || filters.empty()) {
    return;
  }
  auto& scan_bind = bind_data->Cast<LanceScanBindData>();
  if (!scan_bind.partition_column.empty() && !scan_bind.partition_leaves.empty()) {
    LanceApplyPartitionBounds(get, scan_bind);
  }

  vector<string> get_column_names;
  const auto& col_ids = get.GetColumnIds();
  get_column_names.reserve(col_ids.size());
  for (const auto& i : col_ids) {
    auto col_id = i.GetPrimaryIndex();
    if (col_id == COLUMN_IDENTIFIER_ROW_ID || col_id == COLUMN_IDENTIFIER_EMPTY) {
      get_column_names.push_back("");
      continue;
    }
    if (col_id >= scan_bind.names.size()) {
      get_column_names.push_back("");
      continue;
    }
    get_column_names.push_back(scan_bind.names[col_id]);
  }

  const LanceRowIdFilterExtractor row_id_extractor{get.table_index, col_ids};

  for (auto& expr : filters) {
    if (!expr || expr->IsVolatile()) {
      continue;
    }
    if (expr->HasParameter()) {
      if (!(scan_bind.mem_wal_enabled && ExpressionReferencesLanceRowId(get, expr))) {
        if (scan_bind.parameter_filters.empty()) {
          scan_bind.parameter_filter_column_ids = get.GetColumnIds();
          scan_bind.parameter_filter_table_index = optional_idx(get.table_index.index);
        }
        scan_bind.parameter_filters.push_back(expr->Copy());
      }
      continue;
    }
    if (scan_bind.mem_wal_enabled && ExpressionReferencesLanceRowId(get, expr)) {
      continue;
    }
    if (!scan_bind.mem_wal_enabled && scan_bind.take_row_ids.empty()) {
      vector<uint64_t> take_row_ids;
      if (row_id_extractor.TryExtract(*expr, take_row_ids) && !take_row_ids.empty()) {
        scan_bind.take_row_ids = std::move(take_row_ids);
      }
    }
    if (LanceDistinctFromIsColumnConstant(*expr)) {
      continue;
    }
    string filter_ir;
    LancePushdownVerdict verdict;
    auto pushed =
        TryBuildLanceExprFilterIR(get, scan_bind.names, scan_bind.types, false, *expr, filter_ir,
                                  {LancePushdownTarget::SCAN_FILTER, &verdict});
    scan_bind.pushdown_verdicts.push_back(verdict.ToString());
    if (!pushed) {
      continue;
    }
    scan_bind.lance_pushed_filter_ir_parts.push_back(std::move(filter_ir));
    scan_bind.pushed_predicates.push_back(expr->ToString());

    auto expr_copy = expr->Copy();
    ExpressionIterator::EnumerateExpression(expr_copy, [&](Expression& node) {
      if (node.GetExpressionType() != ExpressionType::BOUND_COLUMN_REF) {
        return;
      }
      const auto& binding = node.Cast<BoundColumnRefExpression>().Binding();
      if (binding.table_index != get.table_index ||
          binding.column_index >= get_column_names.size()) {
        throw NotImplementedException("Lance scan filter pushdown does not support joins");
      }
      if (get_column_names[binding.column_index].empty()) {
        throw NotImplementedException("Lance scan filter pushdown could not resolve column name");
      }
    });
  }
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
  if (input.inputs.empty() || physical_ai::Argument(input, 0, "LanceScanBind").IsNull()) {
    throw InvalidInputException("Lance scan requires a dataset root path");
  }

  auto result =
      LanceOpenScanBindData(context, physical_ai::ArgumentString(input, 0, "LanceScanBind"),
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

unique_ptr<FunctionData> LanceNamespaceScanBind(ClientContext& context,
                                                TableFunctionBindInput& input,
                                                vector<LogicalType>& return_types,
                                                vector<Identifier>& names) {
  if (input.inputs.size() < 2 ||
      physical_ai::Argument(input, 0, "LanceNamespaceScanBind").IsNull() ||
      physical_ai::Argument(input, 1, "LanceNamespaceScanBind").IsNull()) {
    throw InvalidInputException("Lance namespace scan requires (endpoint, table_id[, delimiter])");
  }

  auto endpoint = physical_ai::ArgumentCastString(input, 0, "LanceNamespaceScanBind");
  auto table_id = physical_ai::ArgumentCastString(input, 1, "LanceNamespaceScanBind");
  string delimiter;
  if (input.inputs.size() >= 3 &&
      !physical_ai::Argument(input, 2, "LanceNamespaceScanBind").IsNull()) {
    delimiter = physical_ai::ArgumentCastString(input, 2, "LanceNamespaceScanBind");
  }

  auto result = make_uniq<LanceScanBindData>();
  result->file_path = physical_ai::JoinUrlPath(endpoint, table_id);

  result->explain_verbose = LanceReadExplainVerbose(input);

  LanceNamespaceTarget target;
  target.endpoint = endpoint;
  target.delimiter = delimiter;
  ResolveLanceNamespaceAuth(context, endpoint, input.named_parameters, target.bearer_token,
                            target.api_key);

  string table_uri;
  result->dataset_entry = LanceGetOrOpenDatasetEntryInNamespace(
      context, target, table_id, table_uri, &result->dataset_cache_hit);
  result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
  if (!table_uri.empty()) {
    result->file_path = table_uri;
  }
  if (result->dataset == nullptr) {
    throw IOException("Failed to open Lance dataset via namespace: " + result->file_path +
                      LanceFormatErrorSuffix());
  }
  result->mem_wal_enabled = LanceDatasetMemWalEnabled(result->dataset);

  LanceLoadScanSchema(context, *result);
  LanceAssignNames(names, result->names);
  return_types = result->types;
  return result;
}

void LanceBuildScanColumns(LanceScanGlobalState& scan_state, const LanceScanBindData& bind_data,
                           TableFunctionInitInput& input) {
  scan_state.projection_ids = input.projection_ids;
  auto rowid_internal_index = NumericCast<column_t>(bind_data.types.size());

  scan_state.scanned_types.reserve(input.column_ids.size());
  scan_state.output_to_scan_converted_idx.reserve(input.column_ids.size());
  scan_state.output_is_duckdb_rowid.reserve(input.column_ids.size());
  scan_state.output_is_empty.reserve(input.column_ids.size());

  unordered_map<column_t, idx_t> scan_idx_by_col_id;
  scan_idx_by_col_id.reserve(input.column_ids.size());
  auto add_scan_column = [&](column_t col_id, const string& name,
                             const LogicalType& type) -> idx_t {
    auto it = scan_idx_by_col_id.find(col_id);
    if (it != scan_idx_by_col_id.end()) {
      return it->second;
    }
    auto idx = scan_state.scan_column_ids.size();
    scan_state.scan_column_ids.push_back(col_id);
    scan_state.scan_column_names.push_back(name);
    scan_state.scan_converted_types.push_back(type);
    scan_idx_by_col_id.emplace(col_id, idx);
    return idx;
  };

  for (auto col_id : input.column_ids) {
    if (col_id == COLUMN_IDENTIFIER_EMPTY) {
      scan_state.scanned_types.push_back(LogicalType::BOOLEAN);
      scan_state.output_to_scan_converted_idx.push_back(DConstants::INVALID_INDEX);
      scan_state.output_is_duckdb_rowid.push_back(false);
      scan_state.output_is_empty.push_back(true);
      continue;
    }

    if (col_id == COLUMN_IDENTIFIER_ROW_ID) {
      auto scan_idx =
          add_scan_column(rowid_internal_index, LANCE_ROW_ID_COLUMN_NAME, LogicalType::UBIGINT);
      scan_state.scanned_types.push_back(LogicalType::ROW_TYPE);
      scan_state.output_to_scan_converted_idx.push_back(scan_idx);
      scan_state.output_is_duckdb_rowid.push_back(true);
      scan_state.output_is_empty.push_back(false);
      continue;
    }

    if (IsLanceVirtualRowIdColumnId(col_id)) {
      auto scan_idx =
          add_scan_column(rowid_internal_index, LANCE_ROW_ID_COLUMN_NAME, LogicalType::UBIGINT);
      scan_state.scanned_types.push_back(LogicalType::UBIGINT);
      scan_state.output_to_scan_converted_idx.push_back(scan_idx);
      scan_state.output_is_duckdb_rowid.push_back(false);
      scan_state.output_is_empty.push_back(false);
      continue;
    }

    if (col_id >= bind_data.types.size() || col_id >= bind_data.names.size()) {
      throw IOException("Invalid column id in projection");
    }
    auto scan_idx = add_scan_column(col_id, bind_data.names[col_id], bind_data.types[col_id]);
    scan_state.scanned_types.push_back(bind_data.types[col_id]);
    scan_state.output_to_scan_converted_idx.push_back(scan_idx);
    scan_state.output_is_duckdb_rowid.push_back(false);
    scan_state.output_is_empty.push_back(false);
  }
  if (bind_data.mem_wal_enabled && scan_state.scan_column_names.empty() &&
      !bind_data.names.empty()) {
    add_scan_column(static_cast<column_t>(0), bind_data.names[0], bind_data.types[0]);
  }
}

void LanceApplySamplingAndFilterPushdown(LanceScanGlobalState& scan_state,
                                         const LanceScanBindData& bind_data,
                                         TableFunctionInitInput& input,
                                         const vector<string>& runtime_filter_parts) {
  if (!bind_data.mem_wal_enabled && input.sample_options &&
      input.sample_options->method == SampleMethod::SYSTEM_SAMPLE &&
      input.sample_options->is_percentage) {
    scan_state.sampling_pushed_down = true;
    scan_state.sample_percentage =
        input.sample_options->sample_size.DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
    scan_state.sample_seed = input.sample_options->GetSeed();
    scan_state.sample_repeatable = input.sample_options->repeatable;

    scan_state.limit_offset_pushed_down = false;
    scan_state.pushed_limit = optional_idx::Invalid();
    scan_state.pushed_offset = 0;

    scan_state.filter_pushed_down = false;
    scan_state.lance_filter_ir.clear();

    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
  } else {
    auto table_filters =
        BuildLanceTableFilterIRParts(bind_data.names, bind_data.types, input, false);
    vector<string> extra_parts = bind_data.lance_pushed_filter_ir_parts;
    extra_parts.insert(extra_parts.end(), runtime_filter_parts.begin(), runtime_filter_parts.end());
    LanceStreamApplyFilterIR(table_filters, extra_parts, false, scan_state.lance_filter_ir,
                             scan_state.filter_pushed_down);
    scan_state.pushed_predicates = std::move(table_filters.pushed_predicates);
    scan_state.pushed_predicates.insert(scan_state.pushed_predicates.end(),
                                        bind_data.pushed_predicates.begin(),
                                        bind_data.pushed_predicates.end());
    scan_state.rejected_predicates = std::move(table_filters.rejected_predicates);
  }
}

bool ReplaceParameterExpressions(unique_ptr<Expression>& expr) {
  if (!expr) {
    return false;
  }
  if (expr->GetExpressionType() == ExpressionType::VALUE_PARAMETER) {
    const auto& parameter = expr->Cast<BoundParameterExpression>();
    if (!parameter.ParameterData() || parameter.ParameterData()->GetValue().IsNull()) {
      return false;
    }
    expr = make_uniq<BoundConstantExpression>(parameter.ParameterData()->GetValue());
    return true;
  }
  bool ok = true;
  ExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<Expression>& child) {
    if (ok && !ReplaceParameterExpressions(child)) {
      ok = false;
    }
  });
  return ok;
}

vector<string> BuildRuntimeParameterFilterParts(const LanceScanBindData& bind_data) {
  vector<string> parts;
  if (bind_data.parameter_filters.empty()) {
    return parts;
  }
  for (const auto& filter : bind_data.parameter_filters) {
    if (!filter) {
      continue;
    }
    auto folded = filter->Copy();
    if (!ReplaceParameterExpressions(folded)) {
      continue;
    }
    string filter_ir;
    if (TryBuildLanceExprFilterIRForColumns(bind_data.parameter_filter_column_ids,
                                            bind_data.parameter_filter_table_index, bind_data.names,
                                            bind_data.types, false, *folded, filter_ir)) {
      parts.push_back(std::move(filter_ir));
    }
  }
  return parts;
}

bool LanceApplyTakeRowIdsScan(LanceScanGlobalState& scan_state,
                              const LanceScanBindData& bind_data) {
  if (bind_data.take_row_ids.empty()) {
    return false;
  }
  if (scan_state.sampling_pushed_down) {
    return true;
  }
  if (bind_data.limit_offset_pushed_down) {
    throw IOException("Lance point lookup does not support limit/offset pushdown");
  }
  scan_state.lance_filter_ir.clear();
  scan_state.filter_pushed_down = false;
  scan_state.pushed_predicates.clear();
  scan_state.rejected_predicates.clear();
  scan_state.use_dataset_scanner = true;
  scan_state.use_dataset_take = true;
  scan_state.max_threads = 1;
  scan_state.take_row_ids = bind_data.take_row_ids;
  return true;
}

bool LanceApplyRowIdPointLookupScan(LanceScanGlobalState& scan_state,
                                    const LanceScanBindData& bind_data,
                                    TableFunctionInitInput& input) {
  idx_t row_id_col_idx = DConstants::INVALID_INDEX;
  for (idx_t i = 0; i < bind_data.names.size(); i++) {
    if (bind_data.names[i] == LANCE_ROW_ID_COLUMN_NAME) {
      row_id_col_idx = i;
      break;
    }
  }
  if (row_id_col_idx == DConstants::INVALID_INDEX || !input.filters ||
      !TryExtractTakeRowIdsFromFilters(*input.filters, row_id_col_idx, scan_state.take_row_ids)) {
    return false;
  }
  if (scan_state.sampling_pushed_down) {
    scan_state.take_row_ids.clear();
    return false;
  }
  if (bind_data.limit_offset_pushed_down) {
    throw IOException("Lance point lookup does not support limit/offset pushdown");
  }
  scan_state.lance_filter_ir.clear();
  scan_state.filter_pushed_down = false;
  scan_state.pushed_predicates.clear();
  scan_state.rejected_predicates.clear();
  scan_state.use_dataset_scanner = true;
  scan_state.use_dataset_take = true;
  scan_state.max_threads = 1;
  return true;
}

bool LanceApplyCountOnlyScan(LanceScanGlobalState& scan_state, const LanceScanBindData& bind_data,
                             TableFunctionInitInput& input) {
  if (!scan_state.scan_column_names.empty() || (input.filters && input.filters->HasFilters()) ||
      !scan_state.lance_filter_ir.empty()) {
    return false;
  }
  auto counted = LanceScanRowCount(bind_data);
  if (!counted.IsValid()) {
    throw IOException("Failed to count Lance rows" + LanceFormatErrorSuffix());
  }
  auto rows = NumericCast<int64_t>(counted.GetIndex());
  if (scan_state.sampling_pushed_down) {
    auto pct = scan_state.sample_percentage / 100.0;
    pct = MaxValue<double>(0.0, MinValue<double>(1.0, pct));
    rows = static_cast<int64_t>(std::floor(static_cast<double>(rows) * pct));
  }
  scan_state.count_only = true;
  auto total_rows = NumericCast<idx_t>(rows);
  if (scan_state.limit_offset_pushed_down) {
    if (scan_state.pushed_offset >= total_rows) {
      scan_state.count_only_total_rows = 0;
    } else {
      auto remaining = total_rows - scan_state.pushed_offset;
      if (scan_state.pushed_limit.IsValid()) {
        scan_state.count_only_total_rows =
            MinValue<idx_t>(remaining, scan_state.pushed_limit.GetIndex());
      } else {
        scan_state.count_only_total_rows = remaining;
      }
    }
  } else {
    scan_state.count_only_total_rows = total_rows;
  }
  scan_state.max_threads = 1;
  return true;
}

namespace {

unordered_set<string> LanceDeferredFilterColumns(const LanceScanBindData& bind_data,
                                                 TableFunctionInitInput& input) {
  unordered_set<string> filter_referenced_columns;
  for (auto& it : *input.filters) {
    auto scan_col_idx = it.GetIndex();
    if (scan_col_idx < input.column_ids.size()) {
      auto col_id = input.column_ids[scan_col_idx];
      if (col_id < bind_data.names.size()) {
        filter_referenced_columns.insert(bind_data.names[col_id]);
      }
    }
  }
  return filter_referenced_columns;
}

unordered_set<string> LanceDeferredHeavyColumns(const LanceScanBindData& bind_data,
                                                const LanceScanGlobalState& scan_state) {
  unordered_set<string> heavy_columns;
  auto counted_rows = LanceScanRowCount(bind_data);
  const int64_t total_rows = counted_rows.IsValid() ? NumericCast<int64_t>(counted_rows.GetIndex())
                                                    : static_cast<int64_t>(-1);
  if (total_rows <= 0) {
    return heavy_columns;
  }
  size_t stats_len = 0;
  auto* stats = LanceListNamedFieldStats(bind_data.dataset, stats_len);
  const std::span<const LanceNamedFieldStats> field_stats(stats, stats_len);
  unordered_set<string> stats_covered;
  for (size_t i = 0; i < stats_len; i++) {
    if (field_stats[i].name == nullptr) {
      continue;
    }
    string const col_name = field_stats[i].name;
    stats_covered.insert(col_name);
    auto avg_bytes = field_stats[i].bytes_on_disk / static_cast<uint64_t>(total_rows);
    if (avg_bytes > DEFERRED_AVG_BYTES_THRESHOLD) {
      heavy_columns.insert(col_name);
    }
  }
  lance_free_named_field_stats_list(stats, stats_len);
  for (idx_t ci = 0; ci < scan_state.scan_column_names.size(); ci++) {
    const auto& name = scan_state.scan_column_names[ci];
    if (!stats_covered.contains(name) &&
        IsLikelyHeavyColumnType(scan_state.scan_converted_types[ci])) {
      heavy_columns.insert(name);
    }
  }
  return heavy_columns;
}

void LanceDeferredSplitScanColumns(LanceScanGlobalState& scan_state,
                                   const LanceScanBindData& bind_data,
                                   const unordered_set<idx_t>& heavy_scan_indices) {
  scan_state.deferred_materialization = true;

  vector<column_t> new_scan_column_ids;
  vector<string> new_scan_column_names;
  vector<LogicalType> new_scan_converted_types;
  unordered_map<idx_t, idx_t> old_to_new_scan_idx;
  unordered_map<idx_t, idx_t> old_to_deferred_idx;

  for (idx_t i = 0; i < scan_state.scan_column_names.size(); i++) {
    if (heavy_scan_indices.contains(i)) {
      auto deferred_idx = scan_state.deferred_column_names.size();
      old_to_deferred_idx[i] = deferred_idx;
      scan_state.deferred_column_names.push_back(scan_state.scan_column_names[i]);
      scan_state.deferred_column_types.push_back(scan_state.scan_converted_types[i]);
      continue;
    }
    auto new_idx = new_scan_column_names.size();
    old_to_new_scan_idx[i] = new_idx;
    new_scan_column_ids.push_back(scan_state.scan_column_ids[i]);
    new_scan_column_names.push_back(scan_state.scan_column_names[i]);
    new_scan_converted_types.push_back(scan_state.scan_converted_types[i]);
  }

  bool has_rowid = false;
  for (idx_t i = 0; i < new_scan_column_names.size(); i++) {
    if (new_scan_column_names[i] == LANCE_ROW_ID_COLUMN_NAME) {
      has_rowid = true;
      scan_state.rowid_scan_converted_idx = i;
      break;
    }
  }
  if (!has_rowid) {
    scan_state.rowid_scan_converted_idx = new_scan_column_names.size();
    auto rowid_col_id = NumericCast<column_t>(bind_data.types.size());
    new_scan_column_ids.push_back(rowid_col_id);
    new_scan_column_names.push_back(LANCE_ROW_ID_COLUMN_NAME);
    new_scan_converted_types.push_back(LogicalType::UBIGINT);
  }

  scan_state.scan_column_ids = std::move(new_scan_column_ids);
  scan_state.scan_column_names = std::move(new_scan_column_names);
  scan_state.scan_converted_types = std::move(new_scan_converted_types);

  scan_state.output_to_deferred_idx.resize(scan_state.output_to_scan_converted_idx.size(),
                                           DConstants::INVALID_INDEX);
  for (idx_t i = 0; i < scan_state.output_to_scan_converted_idx.size(); i++) {
    auto old_idx = scan_state.output_to_scan_converted_idx[i];
    if (old_idx == DConstants::INVALID_INDEX) {
      continue;
    }
    auto it_new = old_to_new_scan_idx.find(old_idx);
    if (it_new != old_to_new_scan_idx.end()) {
      scan_state.output_to_scan_converted_idx[i] = it_new->second;
    } else {
      scan_state.output_to_scan_converted_idx[i] = DConstants::INVALID_INDEX;
      auto it_def = old_to_deferred_idx.find(old_idx);
      if (it_def != old_to_deferred_idx.end()) {
        scan_state.output_to_deferred_idx[i] = it_def->second;
      }
    }
  }
}

}

void LanceApplyDeferredMaterialization(ClientContext& context, LanceScanGlobalState& scan_state,
                                       const LanceScanBindData& bind_data,
                                       TableFunctionInitInput& input) {
  if (bind_data.mem_wal_enabled || scan_state.sampling_pushed_down ||
      scan_state.filter_pushed_down || scan_state.scan_column_names.empty() || !input.filters ||
      !input.filters->HasFilters() || !LanceDeferredMaterializationEnabled(context)) {
    return;
  }

  const auto filter_referenced_columns = LanceDeferredFilterColumns(bind_data, input);
  auto heavy_columns = LanceDeferredHeavyColumns(bind_data, scan_state);

  for (const auto& name : filter_referenced_columns) {
    heavy_columns.erase(name);
  }
  heavy_columns.erase(LANCE_ROW_ID_COLUMN_NAME);

  unordered_set<idx_t> heavy_scan_indices;
  for (idx_t i = 0; i < scan_state.scan_column_names.size(); i++) {
    if (heavy_columns.contains(scan_state.scan_column_names[i])) {
      heavy_scan_indices.insert(i);
    }
  }

  if (heavy_scan_indices.empty()) {
    return;
  }
  LanceDeferredSplitScanColumns(scan_state, bind_data, heavy_scan_indices);
}

bool LanceApplyDatasetScannerEarlyExit(LanceScanGlobalState& scan_state,
                                       const LanceScanBindData& bind_data,
                                       TableFunctionInitInput& input) {
  if (!scan_state.sampling_pushed_down && bind_data.limit_offset_pushed_down) {
    if (input.filters && input.filters->HasFilters() && !scan_state.filter_pushed_down) {
      throw IOException("Lance limit/offset pushdown requires filter pushdown");
    }
    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
    return true;
  }
  if (scan_state.sampling_pushed_down) {
    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
    return true;
  }
  return false;
}

namespace {

void LanceInsertFilteredColumn(const LanceScanBindData& bind_data, TableFunctionInitInput& input,
                               column_t scan_col_idx, unordered_set<string>& filtered_columns) {
  string filtered_path;
  if (scan_col_idx < input.column_indexes.size() &&
      TryBuildLanceColumnIndexPath(bind_data.names, bind_data.types,
                                   input.column_indexes[scan_col_idx], filtered_path)) {
    filtered_columns.insert(std::move(filtered_path));
    return;
  }
  auto col_id = input.column_ids[scan_col_idx];
  if (col_id < bind_data.names.size()) {
    filtered_columns.insert(bind_data.names[col_id]);
  }
}

}

bool LanceHasScalarIndexedFilterColumn(const LanceScanBindData& bind_data,
                                       TableFunctionInitInput& input) {
  unordered_set<string> filtered_columns;
  if (input.filters) {
    for (auto& it : *input.filters) {
      auto scan_col_idx = it.GetIndex();
      if (scan_col_idx < input.column_ids.size()) {
        LanceInsertFilteredColumn(bind_data, input, scan_col_idx, filtered_columns);
      }
    }
  }

  if (filtered_columns.empty()) {
    return false;
  }
  size_t indexed_cols_len = 0;
  auto* indexed_cols_ptr =
      lance_dataset_list_scalar_indexed_columns(bind_data.dataset, &indexed_cols_len);
  if (indexed_cols_ptr == nullptr) {
    throw IOException("Failed to list the scalar indexed columns of the Lance dataset" +
                      LanceFormatErrorSuffix());
  }
  const std::span<char*> indexed_cols(indexed_cols_ptr, indexed_cols_len);
  bool has_indexed_filter = false;
  for (size_t i = 0; i < indexed_cols_len; i++) {
    if ((indexed_cols[i] != nullptr) && filtered_columns.contains(indexed_cols[i])) {
      has_indexed_filter = true;
      break;
    }
  }
  lance_free_scalar_indexed_columns(indexed_cols_ptr, indexed_cols_len);
  return has_indexed_filter;
}

void LanceInitFragmentParallelism(ClientContext& context, LanceScanGlobalState& scan_state,
                                  const LanceScanBindData& bind_data) {
  size_t ffi_fragment_count = 0;
  auto* fragments_ptr = lance_dataset_list_fragments(bind_data.dataset, &ffi_fragment_count);
  if (fragments_ptr == nullptr) {
    throw IOException("Failed to list Lance fragments" + LanceFormatErrorSuffix());
  }
  const std::span<const uint64_t> fragments(fragments_ptr, ffi_fragment_count);
  scan_state.fragment_ids.assign(fragments.begin(), fragments.end());
  lance_free_fragment_list(fragments_ptr, ffi_fragment_count);

  auto threads = context.db->NumberOfThreads();
  scan_state.max_threads =
      MaxValue<idx_t>(1, MinValue<idx_t>(threads, scan_state.fragment_ids.size()));
}

int64_t LanceReadaheadSetting(ClientContext& context, const char* name) {
  return physical_ai::ReadOptionInteger(context, LANCE_OPTIONS(), name);
}

namespace {

constexpr idx_t kSmallFragmentScannerMinimumFragments = 256;
constexpr idx_t kSmallFragmentScannerMaxRowsPerFragment = 16;

}

void LanceApplySmallFragmentScanner(ClientContext& context, LanceScanGlobalState& scan_state,
                                    const LanceScanBindData& bind_data) {
  if (scan_state.fragment_ids.size() < kSmallFragmentScannerMinimumFragments ||
      scan_state.deferred_materialization) {
    return;
  }

  size_t stats_len = 0;
  auto* stats = LanceListFragmentStats(bind_data.dataset, stats_len);
  bool small_fragments = stats_len > 0;
  for (const auto& fragment : std::span<const LanceFragmentStats>(stats, stats_len)) {
    const int64_t num_rows = fragment.num_rows;
    if (num_rows < 0 || NumericCast<idx_t>(num_rows) > kSmallFragmentScannerMaxRowsPerFragment) {
      small_fragments = false;
      break;
    }
  }
  lance_free_fragment_stats_list(stats, stats_len);
  if (!small_fragments) {
    return;
  }

  scan_state.small_fragment_scanner = true;
  scan_state.use_dataset_scanner = true;
  scan_state.max_threads = 1;
  scan_state.fragment_readahead =
      LanceReadaheadSetting(context, LANCE_OPTION_SMALL_FRAGMENT_READAHEAD);
}

void LanceMarkScanFinished(LanceScanGlobalState& scan_state) {
  if (!scan_state.collect_metrics) {
    return;
  }
  const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  scan_state.finished_at_ns.store(now_ns, std::memory_order_relaxed);
}

void LanceMarkLocalFinished(LanceScanGlobalState& scan_state, LanceScanLocalState& local_state) {
  if (local_state.eof_marked) {
    return;
  }
  local_state.eof_marked = true;
  if (scan_state.active_local_states.fetch_sub(1) == 1) {
    LanceMarkScanFinished(scan_state);
  }
}

unique_ptr<GlobalTableFunctionState> LanceScanInitGlobal(ClientContext& context,
                                                         TableFunctionInitInput& input) {
  const auto& bind_data = input.bind_data->Cast<LanceScanBindData>();
  LanceAuthorizeScanRead(context, bind_data);
  auto state = make_uniq_base<GlobalTableFunctionState, LanceScanGlobalState>();
  auto& scan_state = state->Cast<LanceScanGlobalState>();
  const auto runtime_filter_parts = BuildRuntimeParameterFilterParts(bind_data);
  scan_state.started_at = std::chrono::steady_clock::now();
  scan_state.collect_metrics = QueryProfiler::Get(context).IsEnabled();
  scan_state.fragment_readahead = LanceReadaheadSetting(context, LANCE_OPTION_FRAGMENT_READAHEAD);

  scan_state.limit_offset_pushed_down = bind_data.limit_offset_pushed_down;
  scan_state.pushed_limit = bind_data.pushed_limit;
  scan_state.pushed_offset = bind_data.pushed_offset;

  if (bind_data.mem_wal_enabled) {
    LanceBuildScanColumns(scan_state, bind_data, input);
    if (input.sample_options) {
      throw NotImplementedException("Lance MemWAL tables do not support sampling pushdown");
    }
    LanceApplySamplingAndFilterPushdown(scan_state, bind_data, input, runtime_filter_parts);
    if (scan_state.limit_offset_pushed_down && input.filters && input.filters->HasFilters() &&
        !scan_state.filter_pushed_down) {
      throw IOException("Lance limit/offset pushdown requires filter pushdown");
    }
    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
    return state;
  }

  LanceBuildScanColumns(scan_state, bind_data, input);
  LanceApplySamplingAndFilterPushdown(scan_state, bind_data, input, runtime_filter_parts);

  if (LanceApplyTakeRowIdsScan(scan_state, bind_data)) {
    return state;
  }
  if (LanceApplyRowIdPointLookupScan(scan_state, bind_data, input)) {
    return state;
  }
  if (LanceApplyCountOnlyScan(scan_state, bind_data, input)) {
    return state;
  }

  LanceApplyDeferredMaterialization(context, scan_state, bind_data, input);

  if (LanceApplyDatasetScannerEarlyExit(scan_state, bind_data, input)) {
    return state;
  }

  if (!scan_state.lance_filter_ir.empty() && LanceHasScalarIndexedFilterColumn(bind_data, input)) {
    scan_state.use_dataset_scanner = true;
    scan_state.max_threads = 1;
    return state;
  }

  LanceInitFragmentParallelism(context, scan_state, bind_data);
  LanceApplySmallFragmentScanner(context, scan_state, bind_data);
  return state;
}

unique_ptr<LocalTableFunctionState> LanceScanLocalInit(ExecutionContext& context,
                                                       TableFunctionInitInput& input,
                                                       GlobalTableFunctionState* global_state) {
  auto& scan_global = global_state->Cast<LanceScanGlobalState>();
  auto chunk = make_uniq<ArrowArrayWrapper>();
  auto result = make_uniq<LanceScanLocalState>(std::move(chunk), context.client);
  result->column_ids = scan_global.scan_column_ids;
  result->filters = input.filters.get();
  result->global_state = &scan_global;
  result->filter_pushed_down = scan_global.filter_pushed_down;
  if (scan_global.CanRemoveFilterColumns()) {
    result->all_columns.Initialize(context.client, scan_global.scanned_types);
  }
  result->scan_converted.Initialize(context.client, scan_global.scan_converted_types);
  if (scan_global.deferred_materialization) {
    result->deferred_converted.Initialize(context.client, scan_global.deferred_column_types);
  }
  if (scan_global.count_only) {
    scan_global.active_local_states.fetch_add(1);
    return result;
  }
  if (scan_global.use_dataset_scanner) {
    scan_global.active_local_states.fetch_add(1);
    return result;
  }
  auto fragment_pos = scan_global.next_fragment_idx.fetch_add(1);
  if (fragment_pos >= scan_global.fragment_ids.size()) {
    return nullptr;
  }
  scan_global.active_local_states.fetch_add(1);
  result->fragment_pos = fragment_pos;
  return result;
}

void* LanceOpenDatasetStreamRaw(void* dataset, vector<const char*>& columns,
                                const uint8_t* filter_ir, idx_t filter_ir_len,
                                const LanceDatasetScanOptions& options, bool with_filter) {
  return lance_create_dataset_stream_ir(dataset, columns.data(), columns.size(),
                                        with_filter ? filter_ir : nullptr,
                                        with_filter ? filter_ir_len : 0, &options);
}

void* LanceOpenFragmentStreamRaw(void* dataset, uint64_t fragment_id, vector<const char*>& columns,
                                 const uint8_t* filter_ir, idx_t filter_ir_len,
                                 const LanceScanReadahead& readahead, bool with_filter) {
  return lance_create_fragment_stream_ir(dataset, fragment_id, columns.data(), columns.size(),
                                         with_filter ? filter_ir : nullptr,
                                         with_filter ? filter_ir_len : 0, &readahead);
}

template <class OPEN>
LanceStreamCreateResult LanceRetryWithoutFilter(const OPEN& open_with_filter,
                                                bool limit_offset_pushed_down,
                                                std::atomic<idx_t>& filter_pushdown_fallbacks,
                                                bool& filter_pushed_down) {
  auto first = open_with_filter(true);
  if (first.IsSuccess()) {
    return first;
  }
  const auto decision =
      LanceDecideFilterFallback(first.failure, limit_offset_pushed_down, filter_pushed_down);
  if (!decision.retry) {
    return first;
  }
  if (decision.count_fallback) {
    filter_pushdown_fallbacks.fetch_add(1);
  }
  filter_pushed_down = false;
  auto retry = open_with_filter(false);
  if (retry.IsSuccess()) {
    return retry;
  }
  return LanceStreamCreateOutcomeOfRawHandle(
      nullptr, LanceCombineStreamCreateFailures(first.failure, retry.failure));
}

LanceStreamCreateResult LanceCreateDatasetStream(void* dataset, vector<const char*>& columns,
                                                 const uint8_t* filter_ir, idx_t filter_ir_len,
                                                 const LanceDatasetScanOptions& options,
                                                 LanceScanGlobalState& global_state,
                                                 bool& filter_pushed_down) {
  auto open_stream = [&](bool with_filter) {
    return LanceCreateStreamChecked(LanceOpenDatasetStreamRaw(dataset, columns, filter_ir,
                                                              filter_ir_len, options, with_filter));
  };
  if (filter_ir == nullptr) {
    return open_stream(false);
  }
  return LanceRetryWithoutFilter(open_stream, global_state.limit_offset_pushed_down,
                                 global_state.filter_pushdown_fallbacks, filter_pushed_down);
}

struct LanceFragmentStreamRequest {
  void* dataset = nullptr;
  uint64_t fragment_id = 0;
  vector<const char*>* columns = nullptr;
  const uint8_t* filter_ir = nullptr;
  idx_t filter_ir_len = 0;
};

LanceScanReadahead LanceResolveReadahead(ClientContext& context) {
  return {LanceReadaheadSetting(context, LANCE_OPTION_FRAGMENT_READAHEAD),
          LanceReadaheadSetting(context, LANCE_OPTION_BATCH_READAHEAD)};
}

LanceStreamCreateResult LanceCreateFragmentStream(ClientContext& context,
                                                  const LanceFragmentStreamRequest& request,
                                                  LanceScanGlobalState& global_state,
                                                  bool& filter_pushed_down) {
  const auto readahead = LanceResolveReadahead(context);
  auto open_stream = [&](bool with_filter) {
    return LanceCreateStreamChecked(LanceOpenFragmentStreamRaw(
        request.dataset, request.fragment_id, *request.columns, request.filter_ir,
        request.filter_ir_len, readahead, with_filter));
  };
  if (request.filter_ir == nullptr) {
    return open_stream(false);
  }
  return LanceRetryWithoutFilter(open_stream, global_state.limit_offset_pushed_down,
                                 global_state.filter_pushdown_fallbacks, filter_pushed_down);
}

bool LanceScanOpenStream(ClientContext& context, const LanceScanBindData& bind_data,
                         LanceScanGlobalState& global_state, LanceScanLocalState& local_state) {
  if (local_state.stream != nullptr) {
    lance_close_stream(local_state.stream);
    local_state.stream = nullptr;
  }

  auto readahead = LanceResolveReadahead(context);
  if (global_state.small_fragment_scanner) {
    readahead.fragment = global_state.fragment_readahead;
  }

  void* active_dataset = bind_data.dataset;
  if (!bind_data.partition_leaves.empty()) {
    if (local_state.partition_leaf_idx >= bind_data.partition_leaves.size()) {
      return false;
    }
    active_dataset = bind_data.partition_leaves[local_state.partition_leaf_idx].dataset;
  }

  vector<const char*> columns = LanceStringPointerArray(global_state.scan_column_names);

  const uint8_t* const filter_ir = global_state.lance_filter_ir.empty()
                                       ? nullptr
                                       : const_data_ptr_cast(global_state.lance_filter_ir.data());
  auto filter_ir_len = global_state.lance_filter_ir.size();
  local_state.filter_pushed_down =
      global_state.filter_pushed_down && (filter_ir != nullptr) && filter_ir_len > 0;

  void* stream = nullptr;
  LanceStreamCreateFailure create_failure;
  const bool use_dataset_scan = bind_data.mem_wal_enabled || global_state.use_dataset_scanner;
  if (!bind_data.mem_wal_enabled && global_state.sampling_pushed_down) {
    local_state.filter_pushed_down = false;
    stream = lance_create_dataset_sample_stream_ir(
        active_dataset, columns.data(), columns.size(), global_state.sample_percentage,
        global_state.sample_seed, global_state.sample_repeatable ? 1 : 0);
  } else if (!bind_data.mem_wal_enabled && global_state.use_dataset_take) {
    auto* row_ids_ptr =
        global_state.take_row_ids.empty() ? nullptr : global_state.take_row_ids.data();
    stream = lance_create_dataset_take_stream(active_dataset, row_ids_ptr,
                                              global_state.take_row_ids.size(), columns.data(),
                                              columns.size(), true);
  } else if (use_dataset_scan) {
    auto limit_i64 = global_state.pushed_limit.IsValid()
                         ? NumericCast<int64_t>(global_state.pushed_limit.GetIndex())
                         : static_cast<int64_t>(-1);
    auto offset_i64 = NumericCast<int64_t>(global_state.pushed_offset);
    const LanceDatasetScanOptions options{limit_i64, offset_i64, readahead};
    const auto created =
        LanceCreateDatasetStream(active_dataset, columns, filter_ir, filter_ir_len, options,
                                 global_state, local_state.filter_pushed_down);
    stream = created.stream;
    create_failure = created.failure;
  } else {
    if (local_state.fragment_pos >= global_state.fragment_ids.size()) {
      return false;
    }
    auto fragment_id = global_state.fragment_ids[local_state.fragment_pos];

    const LanceFragmentStreamRequest request{active_dataset, fragment_id, &columns, filter_ir,
                                             filter_ir_len};
    const auto created =
        LanceCreateFragmentStream(context, request, global_state, local_state.filter_pushed_down);
    stream = created.stream;
    create_failure = created.failure;
  }
  if (stream == nullptr) {
    throw IOException("Failed to create Lance scan stream: " +
                      LanceDescribeStreamCreateFailure(create_failure));
  }
  global_state.streams_opened.fetch_add(1);
  local_state.stream = stream;
  return true;
}

[[noreturn]] void ThrowLancePushedPredicateFailure(const vector<string>& predicates,
                                                   const IOException& error) {
  throw IOException(
      "Lance failed to apply the SQL predicate(s) \"%s\" pushed down from the WHERE clause. "
      "Rewrite the SQL predicate if the error below is about it. Underlying error: %s",
      StringUtil::Join(predicates, "; "), error.what());
}

bool LanceScanLoadNextBatch(LanceScanLocalState& local_state) {
  if (local_state.stream == nullptr) {
    return false;
  }

  OwnedArrowBatch batch;
  try {
    if (!LanceNextStreamBatchToArrowChunk(local_state.stream, batch)) {
      return false;
    }
  } catch (const IOException& error) {
    if (!local_state.filter_pushed_down || local_state.global_state == nullptr ||
        local_state.global_state->pushed_predicates.empty()) {
      throw;
    }
    ThrowLancePushedPredicateFailure(local_state.global_state->pushed_predicates, error);
  }

  batch.CoerceLanceColumns();
  auto& new_chunk = batch.chunk;
  auto& tmp_schema = batch.schema.arrow_schema;

  if ((local_state.global_state != nullptr) && tmp_schema.n_children > 0 &&
      new_chunk->arrow_array.n_children == tmp_schema.n_children &&
      !local_state.global_state->scan_column_names.empty()) {
    unordered_map<string, idx_t> idx_by_name;
    auto const child_count = NumericCast<idx_t>(tmp_schema.n_children);
    const std::span<ArrowSchema*> schema_children(tmp_schema.children,
                                                  static_cast<size_t>(child_count));
    const std::span<ArrowArray*> array_children(new_chunk->arrow_array.children,
                                                static_cast<size_t>(child_count));
    idx_by_name.reserve(child_count);
    for (idx_t i = 0; i < child_count; i++) {
      auto* child_schema = schema_children[i];
      if ((child_schema == nullptr) || (child_schema->name == nullptr)) {
        continue;
      }
      idx_by_name.emplace(child_schema->name, i);
    }

    auto expected_count = NumericCast<idx_t>(local_state.global_state->scan_column_names.size());
    vector<ArrowArray*> old_children;
    old_children.reserve(child_count);
    for (idx_t i = 0; i < child_count; i++) {
      old_children.push_back(array_children[i]);
    }

    for (idx_t i = 0; i < expected_count; i++) {
      auto& expected = local_state.global_state->scan_column_names[i];
      auto it = idx_by_name.find(expected);
      if (it == idx_by_name.end()) {
        throw IOException("Missing expected column in Arrow batch: " + expected);
      }
      array_children[i] = old_children[it->second];
    }
  }

  if (local_state.global_state != nullptr) {
    local_state.global_state->record_batches.fetch_add(1);
    auto rows = NumericCast<idx_t>(new_chunk->arrow_array.length);
    local_state.global_state->record_batch_rows.fetch_add(rows);
  }

  local_state.chunk = std::move(batch.chunk);
  local_state.Reset();
  return true;
}

void DropStaleVectorTypes(DataChunk& chunk) {
  for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
    auto& vector = chunk.data[column];
    if (vector.GetVectorType() != VectorType::FLAT_VECTOR) {
      vector.Flatten();
    }
  }
}

namespace {

[[noreturn]] void ThrowDeferredTakeFailure(const LanceScanGlobalState& global_state,
                                           const IOException& error) {
  if (global_state.pushed_predicates.empty()) {
    throw error;
  }
  ThrowLancePushedPredicateFailure(global_state.pushed_predicates, error);
}

shared_ptr<ArrowArrayWrapper> TakeDeferredArrowBatch(ClientContext& context,
                                                     const LanceScanBindData& bind_data,
                                                     const LanceScanGlobalState& global_state,
                                                     const vector<uint64_t>& row_ids,
                                                     ArrowTableSchema& take_table) {
  vector<const char*> col_ptrs = LanceStringPointerArray(global_state.deferred_column_names);
  auto* take_stream = lance_create_dataset_take_stream(
      bind_data.dataset, row_ids.data(), row_ids.size(), col_ptrs.data(), col_ptrs.size(), false);
  if (take_stream == nullptr) {
    throw IOException("Failed to create deferred take stream" + LanceFormatErrorSuffix());
  }

  auto first = LanceReadStreamNext(take_stream);
  const auto extra = first.IsError() ? LanceStreamNextOutcome() : LanceReadStreamNext(take_stream);
  lance_close_stream(take_stream);
  if (first.IsEnd()) {
    throw InternalException("Deferred take returned no batch (expected one)");
  }
  if (first.IsError()) {
    ThrowDeferredTakeFailure(global_state,
                             IOException("Failed to read the deferred Lance take batch: " +
                                         LanceDescribeStreamNextFailure(first)));
  }
  if (extra.IsBatch()) {
    lance_free_batch(first.batch);
    lance_free_batch(extra.batch);
    throw InternalException("Deferred take returned multiple batches (expected one)");
  }

  OwnedArrowBatch batch;
  auto chunk = make_shared_ptr<ArrowArrayWrapper>();
  std::memset(&chunk->arrow_array, 0, sizeof(chunk->arrow_array));
  std::memset(&batch.schema.arrow_schema, 0, sizeof(batch.schema.arrow_schema));
  try {
    if (lance_batch_to_arrow(first.batch, &chunk->arrow_array, &batch.schema.arrow_schema) != 0) {
      throw IOException("Failed to export the deferred Lance take batch" +
                        LanceFormatErrorSuffix());
    }
  } catch (...) {
    lance_free_batch(first.batch);
    throw;
  }
  lance_free_batch(first.batch);
  batch.chunk = std::move(chunk);
  if (extra.IsError()) {
    ThrowDeferredTakeFailure(global_state,
                             IOException("Failed to read the deferred Lance take batch: " +
                                         LanceDescribeStreamNextFailure(extra)));
  }

  batch.CoerceLanceColumns();

  ArrowTableFunction::PopulateArrowTableSchema(context, take_table, batch.Schema());
  return batch.chunk;
}

}

void LanceFillDeferredColumns(ClientContext& context, const LanceScanBindData& bind_data,
                              LanceScanGlobalState& global_state, LanceScanLocalState& local_state,
                              DataChunk& target, idx_t pre_filter_size) {
  auto surviving_count = target.size();
  if (surviving_count == 0) {
    return;
  }

  auto rowid_idx = global_state.rowid_scan_converted_idx;
  auto& rowid_vec = local_state.scan_converted.data[rowid_idx];
  const std::span<const uint64_t> rowid_data(FlatVector::GetData<uint64_t>(rowid_vec),
                                             STANDARD_VECTOR_SIZE);
  if (rowid_data.data() == nullptr) {
    throw InternalException("Deferred Lance materialization requires a materialized rowid column");
  }

  vector<uint64_t> row_ids(surviving_count);
  bool const filter_sliced = !local_state.filter_pushed_down && surviving_count < pre_filter_size;
  for (idx_t i = 0; i < surviving_count; i++) {
    row_ids[i] = filter_sliced ? rowid_data[local_state.filter_sel.get_index(i)] : rowid_data[i];
  }

  ArrowTableSchema take_table;
  auto take_arrow = TakeDeferredArrowBatch(context, bind_data, global_state, row_ids, take_table);

  auto saved_chunk = local_state.chunk;
  auto saved_offset = local_state.chunk_offset;
  auto saved_column_ids = local_state.column_ids;

  auto restore_state = [&]() {
    local_state.chunk = saved_chunk;
    local_state.chunk_offset = saved_offset;
    local_state.column_ids = saved_column_ids;
  };

  local_state.chunk = std::move(take_arrow);
  local_state.chunk_offset = 0;
  local_state.column_ids.clear();
  for (idx_t i = 0; i < global_state.deferred_column_names.size(); i++) {
    local_state.column_ids.push_back(NumericCast<column_t>(i));
  }

  HyleonRunAndRethrowFatalAsFatal([&] {
    try {
      local_state.deferred_converted.Reset();
      DropStaleVectorTypes(local_state.deferred_converted);
      local_state.deferred_converted.SetChildCardinality(surviving_count);
      ArrowTableFunction::ArrowToDuckDB(local_state, take_table.GetColumns(),
                                        local_state.deferred_converted);
      if (global_state.collect_metrics) {
        global_state.bytes_decoded.fetch_add(local_state.deferred_converted.GetDataSize());
      }
    } catch (...) {
      restore_state();
      throw;
    }
  });

  local_state.deferred_arrow_owner = local_state.chunk;
  restore_state();

  for (idx_t i = 0; i < target.ColumnCount(); i++) {
    auto deferred_idx = global_state.output_to_deferred_idx[i];
    if (deferred_idx == DConstants::INVALID_INDEX) {
      continue;
    }
    if (deferred_idx >= local_state.deferred_converted.ColumnCount()) {
      throw InternalException("Deferred column index out of range");
    }
    target.data[i].Reference(local_state.deferred_converted.data[deferred_idx]);
  }
}

void FillLanceScanOutputFromConverted(LanceScanGlobalState& global_state,
                                      LanceScanLocalState& local_state, idx_t output_size,
                                      DataChunk& target) {
  if (target.ColumnCount() != global_state.output_to_scan_converted_idx.size()) {
    throw InternalException("Lance scan output column count does not match mapping");
  }
  DropStaleVectorTypes(target);
  target.SetChildCardinality(output_size);
  for (idx_t i = 0; i < target.ColumnCount(); i++) {
    if (global_state.output_is_empty[i]) {
      target.data[i].Reference(Value::BOOLEAN(true), count_t(output_size));
      continue;
    }
    auto scan_idx = global_state.output_to_scan_converted_idx[i];
    if (scan_idx == DConstants::INVALID_INDEX) {
      if (global_state.deferred_materialization && i < global_state.output_to_deferred_idx.size() &&
          global_state.output_to_deferred_idx[i] != DConstants::INVALID_INDEX) {
        target.data[i].SetVectorType(VectorType::CONSTANT_VECTOR);
        ConstantVector::SetNull(target.data[i], true);
        continue;
      }
      throw InternalException("Lance scan output references invalid column");
    }
    if (scan_idx >= local_state.scan_converted.ColumnCount()) {
      throw InternalException("Lance scan output references invalid column");
    }
    if (global_state.output_is_duckdb_rowid[i]) {
      CastRowIdToDuckDBRowType(local_state.scan_converted.data[scan_idx], target.data[i],
                               output_size);
      continue;
    }
    target.data[i].Reference(local_state.scan_converted.data[scan_idx]);
  }
}

void LanceScanEmitBatch(ClientContext& context, const LanceScanBindData& bind_data,
                        LanceScanGlobalState& global_state, LanceScanLocalState& local_state,
                        idx_t output_size, DataChunk& output) {
  const auto& arrow_columns = bind_data.scan_arrow_table.GetColumns();
  local_state.scan_converted.Reset();
  DropStaleVectorTypes(local_state.scan_converted);
  local_state.scan_converted.SetChildCardinality(output_size);
  ArrowTableFunction::ArrowToDuckDB(local_state, arrow_columns, local_state.scan_converted);
  if (global_state.collect_metrics) {
    global_state.bytes_decoded.fetch_add(local_state.scan_converted.GetDataSize());
  }

  if (global_state.CanRemoveFilterColumns()) {
    local_state.all_columns.Reset();
    DropStaleVectorTypes(local_state.all_columns);
    local_state.all_columns.SetChildCardinality(output_size);
    FillLanceScanOutputFromConverted(global_state, local_state, output_size,
                                     local_state.all_columns);
    local_state.chunk_offset += output_size;
    if ((local_state.filters != nullptr) && !local_state.filter_pushed_down) {
      ApplyDuckDBFilters(context, *local_state.filters, local_state.all_columns,
                         local_state.filter_sel);
    }
    if (global_state.deferred_materialization && local_state.all_columns.size() > 0) {
      LanceFillDeferredColumns(context, bind_data, global_state, local_state,
                               local_state.all_columns, output_size);
    }
    output.ReferenceColumns(local_state.all_columns, global_state.projection_ids);
    return;
  }

  FillLanceScanOutputFromConverted(global_state, local_state, output_size, output);
  local_state.chunk_offset += output_size;
  if ((local_state.filters != nullptr) && !local_state.filter_pushed_down) {
    ApplyDuckDBFilters(context, *local_state.filters, output, local_state.filter_sel);
  }
  if (global_state.deferred_materialization && output.size() > 0) {
    LanceFillDeferredColumns(context, bind_data, global_state, local_state, output, output_size);
  }
}

bool LanceAdvancePartitionLeaf(const LanceScanBindData& bind_data,
                               LanceScanLocalState& local_state) {
  if (bind_data.partition_leaves.empty() ||
      local_state.partition_leaf_idx + 1 >= bind_data.partition_leaves.size()) {
    return false;
  }
  local_state.partition_leaf_idx++;
  local_state.chunk_offset = 0;
  local_state.chunk.reset();
  return true;
}

bool LanceAdvanceExhaustedBatch(const LanceScanBindData& bind_data,
                                LanceScanGlobalState& global_state,
                                LanceScanLocalState& local_state) {
  if (global_state.use_dataset_scanner) {
    return LanceAdvancePartitionLeaf(bind_data, local_state);
  }
  local_state.fragment_pos = global_state.next_fragment_idx.fetch_add(1);
  return true;
}

void LanceScanFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  if (!data.local_state) {
    return;
  }

  const auto& bind_data = data.bind_data->Cast<LanceScanBindData>();
  auto& global_state = data.global_state->Cast<LanceScanGlobalState>();
  auto& local_state = data.local_state->Cast<LanceScanLocalState>();

  if (global_state.count_only) {
    auto start = global_state.count_only_offset.fetch_add(STANDARD_VECTOR_SIZE);
    if (start >= global_state.count_only_total_rows) {
      LanceMarkLocalFinished(global_state, local_state);
      return;
    }
    auto output_size =
        MinValue<idx_t>(STANDARD_VECTOR_SIZE, global_state.count_only_total_rows - start);
    output.SetChildCardinality(output_size);
    output.Verify();
    return;
  }

  while (true) {
    if (local_state.stream == nullptr) {
      if (!LanceScanOpenStream(context, bind_data, global_state, local_state)) {
        LanceMarkLocalFinished(global_state, local_state);
        return;
      }
    }

    if (local_state.chunk_offset >= NumericCast<idx_t>(local_state.chunk->arrow_array.length)) {
      if (!LanceScanLoadNextBatch(local_state)) {
        if (!LanceAdvanceExhaustedBatch(bind_data, global_state, local_state)) {
          LanceMarkLocalFinished(global_state, local_state);
          return;
        }
        continue;
      }
    }

    auto remaining =
        NumericCast<idx_t>(local_state.chunk->arrow_array.length) - local_state.chunk_offset;
    auto output_size = MinValue<idx_t>(STANDARD_VECTOR_SIZE, remaining);
    global_state.lines_read.fetch_add(output_size);

    LanceScanEmitBatch(context, bind_data, global_state, local_state, output_size, output);

    if (output.size() == 0) {
      continue;
    }
    output.Verify();
    return;
  }
}

InsertionOrderPreservingMap<string> LanceScanToString(TableFunctionToStringInput& input) {
  InsertionOrderPreservingMap<string> result;
  const auto& bind_data = input.bind_data->Cast<LanceScanBindData>();

  result["Lance Path"] = bind_data.file_path;
  if (!bind_data.partition_column.empty()) {
    result["Lance Partition Column"] = bind_data.partition_column;
    result["Lance Partition Pruning"] = bind_data.partition_full_scan ? "full-scan" : "predicate";
    result["Lance Partition Selected"] = to_string(bind_data.partition_selected_count);
    result["Lance Partition Pruned"] = to_string(bind_data.partition_pruned_count);
  }
  result["Lance Explain Verbose"] = hyleon::pgwire::BoolText(bind_data.explain_verbose);
  result["Lance Pushed Filter Parts"] = to_string(bind_data.lance_pushed_filter_ir_parts.size());
  if (!bind_data.pushdown_verdicts.empty()) {
    result["Lance Pushdown Verdicts"] = StringUtil::Join(bind_data.pushdown_verdicts, ",");
  }
  result["Lance Dataset Cache Hit"] = hyleon::pgwire::BoolText(bind_data.dataset_cache_hit);
  result["Lance Sampling Pushdown"] = hyleon::pgwire::BoolText(bind_data.sampling_pushed_down);
  if (bind_data.sampling_pushed_down) {
    result["Lance Sample Percentage"] = to_string(bind_data.sample_percentage);
    result["Lance Sample Seed"] = to_string(bind_data.sample_seed);
    result["Lance Sample Repeatable"] = hyleon::pgwire::BoolText(bind_data.sample_repeatable);
  }
  result["Lance Limit Offset Pushdown"] =
      hyleon::pgwire::BoolText(bind_data.limit_offset_pushed_down);
  result["Lance Limit"] =
      bind_data.pushed_limit.IsValid() ? to_string(bind_data.pushed_limit.GetIndex()) : "none";
  result["Lance Offset"] = to_string(bind_data.pushed_offset);

  string filter_ir_msg;
  if (!bind_data.lance_pushed_filter_ir_parts.empty()) {
    TryEncodeLanceFilterIRMessage(bind_data.lance_pushed_filter_ir_parts, filter_ir_msg);
  }

  result["Lance Filter IR Bytes (Bind)"] = to_string(filter_ir_msg.size());

  LanceScanExplainOutput explain;
  if (bind_data.mem_wal_enabled) {
    result["Lance MemWAL"] = "true";
  } else if (TryLanceExplainDatasetScan(bind_data.dataset, nullptr,
                                        filter_ir_msg.empty() ? nullptr : &filter_ir_msg,
                                        bind_data.pushed_limit, bind_data.pushed_offset,
                                        bind_data.explain_verbose, explain)) {
    result["Lance Plan (Bind)"] = explain.plan;
  } else if (!explain.error.empty()) {
    result["Lance Plan Error (Bind)"] = explain.error;
  }

  return result;
}

void AddLanceScanExplainInfo(TableFunctionGetMetricsInput& input,
                             const LanceScanBindData& bind_data,
                             LanceScanGlobalState& global_state) {
  auto& metrics = input.operator_metrics;
  if (!bind_data.mem_wal_enabled && !global_state.explain_computed.load()) {
    std::lock_guard<std::mutex> const guard(global_state.explain_mutex);
    if (!global_state.explain_computed.load()) {
      LanceScanExplainOutput explain;
      auto ok = TryLanceExplainDatasetScan(
          bind_data.dataset, &global_state.scan_column_names,
          global_state.lance_filter_ir.empty() ? nullptr : &global_state.lance_filter_ir,
          global_state.pushed_limit, global_state.pushed_offset, bind_data.explain_verbose,
          explain);
      if (ok) {
        global_state.explain_plan = std::move(explain.plan);
      } else {
        global_state.explain_error = std::move(explain.error);
      }
      global_state.explain_computed.store(true);
    }
  }
  if (!global_state.explain_plan.empty()) {
    metrics.AddExtraInfo("Lance Plan", global_state.explain_plan);
  } else if (!global_state.explain_error.empty()) {
    metrics.AddExtraInfo("Lance Plan Error", global_state.explain_error);
  }
}

void LanceScanGetMetrics(TableFunctionGetMetricsInput& input) {
  if (!input.global_state) {
    return;
  }
  const auto& bind_data = input.bind_data->Cast<LanceScanBindData>();
  auto& global_state = input.global_state->Cast<LanceScanGlobalState>();
  auto& metrics = input.operator_metrics;

  metrics.rows_scanned = global_state.lines_read.load();
  metrics.AddExtraInfo("Lance Path", bind_data.file_path);
  metrics.AddExtraInfo("Lance Explain Verbose",
                       std::string(hyleon::pgwire::BoolText(bind_data.explain_verbose)));
  metrics.AddExtraInfo("Lance Dataset Cache Hit",
                       std::string(hyleon::pgwire::BoolText(bind_data.dataset_cache_hit)));
  metrics.AddExtraInfo("Lance Scan Mode",
                       global_state.use_dataset_scanner ? "dataset" : "fragment");
  if (bind_data.mem_wal_enabled) {
    metrics.AddExtraInfo("Lance MemWAL", "true");
  }
  const auto finished_at_ns = global_state.finished_at_ns.load(std::memory_order_relaxed);
  const auto scan_end =
      finished_at_ns > 0
          ? std::chrono::steady_clock::time_point(std::chrono::nanoseconds(finished_at_ns))
          : std::chrono::steady_clock::now();
  const auto scan_wall_seconds =
      std::chrono::duration<double>(scan_end - global_state.started_at).count();
  metrics.AddExtraInfo("Lance Scan Wall", StringUtil::Format("%.2fms", scan_wall_seconds * 1000.0));
  metrics.AddExtraInfo("Lance Scan Parallelism", to_string(global_state.max_threads));
  metrics.AddExtraInfo("Lance Fragment Readahead", to_string(global_state.fragment_readahead));
  metrics.AddExtraInfo(
      "Lance Deferred Materialization",
      std::string(hyleon::pgwire::BoolText(global_state.deferred_materialization)));
  if (global_state.deferred_materialization) {
    metrics.AddExtraInfo("Lance Deferred Columns",
                         StringUtil::Join(global_state.deferred_column_names, ", "));
  }
  metrics.AddExtraInfo("Lance Sampling Pushdown",
                       std::string(hyleon::pgwire::BoolText(global_state.sampling_pushed_down)));
  if (global_state.sampling_pushed_down) {
    metrics.AddExtraInfo("Lance Sample Percentage", to_string(global_state.sample_percentage));
    metrics.AddExtraInfo("Lance Sample Seed", to_string(global_state.sample_seed));
    metrics.AddExtraInfo("Lance Sample Repeatable",
                         std::string(hyleon::pgwire::BoolText(global_state.sample_repeatable)));
  }
  metrics.AddExtraInfo(
      "Lance Limit Offset Pushdown",
      std::string(hyleon::pgwire::BoolText(global_state.limit_offset_pushed_down)));
  metrics.AddExtraInfo("Lance Limit", global_state.pushed_limit.IsValid()
                                          ? to_string(global_state.pushed_limit.GetIndex())
                                          : "none");
  metrics.AddExtraInfo("Lance Offset", to_string(global_state.pushed_offset));
  metrics.AddExtraInfo("Lance Fragments", to_string(global_state.fragment_ids.size()));
  metrics.AddExtraInfo("Lance Max Threads", to_string(global_state.max_threads));
  metrics.AddExtraInfo("Lance Streams Opened", to_string(global_state.streams_opened.load()));
  metrics.AddExtraInfo("Lance Filter Pushdown Fallbacks",
                       to_string(global_state.filter_pushdown_fallbacks.load()));
  metrics.AddExtraInfo("Lance Record Batches", to_string(global_state.record_batches.load()));
  metrics.AddExtraInfo("Lance Record Batch Rows", to_string(global_state.record_batch_rows.load()));
  metrics.AddExtraInfo("Lance Rows Scanned", to_string(global_state.lines_read.load()));
  if (global_state.collect_metrics) {
    metrics.AddExtraInfo("Lance Bytes Decoded", to_string(global_state.bytes_decoded.load()));
  }
  if (!global_state.pushed_predicates.empty()) {
    metrics.AddExtraInfo("Lance Filter Pushed",
                         StringUtil::Join(global_state.pushed_predicates, "\n"));
  }
  if (!global_state.rejected_predicates.empty()) {
    metrics.AddExtraInfo("Lance Filter Not Pushed",
                         StringUtil::Join(global_state.rejected_predicates, "\n"));
  }

  if (global_state.count_only) {
    metrics.AddExtraInfo("Lance Count Only", "true");
    metrics.AddExtraInfo("Lance Count Total Rows", to_string(global_state.count_only_total_rows));
    return;
  }

  metrics.AddExtraInfo("Lance Filter IR Bytes", to_string(global_state.lance_filter_ir.size()));
  if (!global_state.scan_column_names.empty()) {
    metrics.AddExtraInfo("Lance Projection",
                         StringUtil::Join(global_state.scan_column_names, "\n"));
  }

  AddLanceScanExplainInfo(input, bind_data, global_state);
}

bool TryParseConstantLimitOffset(const LogicalLimit& limit_op, optional_idx& out_limit,
                                 idx_t& out_offset) {
  auto limit_type = limit_op.limit_val.Type();
  switch (limit_type) {
    case LimitNodeType::UNSET:
      out_limit.SetInvalid();
      break;
    case LimitNodeType::CONSTANT_VALUE:
      out_limit = optional_idx(limit_op.limit_val.GetConstantValue());
      break;
    default:
      return false;
  }

  auto offset_type = limit_op.offset_val.Type();
  switch (offset_type) {
    case LimitNodeType::UNSET:
      out_offset = 0;
      break;
    case LimitNodeType::CONSTANT_VALUE:
      out_offset = limit_op.offset_val.GetConstantValue();
      break;
    default:
      return false;
  }
  return true;
}

bool IsLanceScanTableFunction(const BoundTableFunction& fn) {
  return fn.GetName() == "__lance_scan" || fn.GetName() == "__lance_table_scan" ||
         fn.GetName() == "__lance_namespace_scan";
}

bool IsLanceRowIdScanColumn(const LogicalGet& get, idx_t column_index) {
  const auto& col_ids = get.GetColumnIds();
  if (column_index >= col_ids.size()) {
    return false;
  }
  auto col_id = col_ids[column_index].GetPrimaryIndex();
  return col_id == COLUMN_IDENTIFIER_ROW_ID || IsLanceVirtualRowIdColumnId(col_id);
}

bool IsLanceRowIdExpression(const LogicalGet& get, const Expression& candidate) {
  switch (candidate.GetExpressionClass()) {
    case ExpressionClass::BOUND_COLUMN_REF: {
      const auto& binding = candidate.Cast<BoundColumnRefExpression>().Binding();
      return binding.table_index == get.table_index &&
             IsLanceRowIdScanColumn(get, binding.column_index);
    }
    case ExpressionClass::BOUND_REF:
      return IsLanceRowIdScanColumn(get, candidate.Cast<BoundReferenceExpression>().Index());
    default:
      return false;
  }
}

uint64_t ParseLanceRowId(const Value& value) {
  uint64_t row_id = 0;
  if (!TryParseRowIdValue(value, row_id)) {
    throw InvalidInputException(LANCE_ROWID_POINT_LOOKUP_ERROR);
  }
  return row_id;
}

bool ExtractRowIdList(const LogicalGet& get, const BoundOperatorExpression& op,
                      vector<uint64_t>& out_row_ids) {
  const auto& children = op.GetChildren();
  if (children.size() <= 1 || !children[0] || !IsLanceRowIdExpression(get, *children[0])) {
    return false;
  }
  out_row_ids.clear();
  out_row_ids.reserve(children.size() - 1);
  for (idx_t i = 1; i < children.size(); i++) {
    const auto& child = children[i];
    if (!child || child->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
      return false;
    }
    out_row_ids.push_back(ParseLanceRowId(child->Cast<BoundConstantExpression>().GetValue()));
  }
  return true;
}

std::optional<uint64_t> ExtractEqualityRowId(const LogicalGet& get, const Expression& candidate) {
  if (candidate.GetExpressionType() != ExpressionType::COMPARE_EQUAL ||
      !BoundComparisonExpression::IsComparison(candidate)) {
    return std::nullopt;
  }
  const auto& cmp = candidate.Cast<BoundFunctionExpression>();
  const auto& left = BoundComparisonExpression::Left(cmp);
  const auto& right = BoundComparisonExpression::Right(cmp);
  const auto* constant = static_cast<const Expression*>(nullptr);
  if (IsLanceRowIdExpression(get, left) &&
      right.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
    constant = &right;
  } else if (IsLanceRowIdExpression(get, right) &&
             left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
    constant = &left;
  }
  if (constant == nullptr) {
    return std::nullopt;
  }
  return ParseLanceRowId(constant->Cast<BoundConstantExpression>().GetValue());
}

bool ExtractDisjunctionRowIds(const LogicalGet& get, const Expression& expr,
                              vector<uint64_t>& out_row_ids) {
  out_row_ids.clear();
  vector<const Expression*> stack;
  stack.push_back(&expr);
  while (!stack.empty()) {
    const auto* current = stack.back();
    stack.pop_back();
    if (current == nullptr) {
      continue;
    }
    if (current->GetExpressionType() == ExpressionType::CONJUNCTION_OR &&
        current->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
      const auto& children = current->Cast<BoundConjunctionExpression>().GetChildren();
      for (const auto& child : std::ranges::reverse_view(children)) {
        stack.push_back(child.get());
      }
      continue;
    }
    const auto row_id = ExtractEqualityRowId(get, *current);
    if (!row_id) {
      return false;
    }
    out_row_ids.push_back(*row_id);
  }
  return !out_row_ids.empty();
}

bool TryExtractTakeRowIdsFromExpression(const LogicalGet& get, const Expression& expr,
                                        vector<uint64_t>& out_row_ids) {
  if (expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
      expr.GetExpressionType() == ExpressionType::COMPARE_IN) {
    return ExtractRowIdList(get, expr.Cast<BoundOperatorExpression>(), out_row_ids);
  }
  if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
      expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
    return ExtractDisjunctionRowIds(get, expr, out_row_ids);
  }
  return false;
}

struct LanceScanUnder {
  LogicalGet* get = nullptr;
  LanceScanBindData* bind = nullptr;
  vector<LogicalFilter*> filters;
  vector<const vector<unique_ptr<Expression>>*> projections;
};

LanceScanBindData* LanceScanBindOf(LogicalGet& get) {
  if (!IsLanceScanTableFunction(get.function) || !get.bind_data) {
    return nullptr;
  }
  return &get.bind_data->Cast<LanceScanBindData>();
}

LanceScanUnder FindLanceScanUnder(LogicalOperator& top, bool through_filters) {
  LanceScanUnder result;
  auto* node = &top;
  while (node->type == LogicalOperatorType::LOGICAL_PROJECTION ||
         (through_filters && node->type == LogicalOperatorType::LOGICAL_FILTER)) {
    if (node->children.size() != 1 || !node->children[0]) {
      return result;
    }
    if (node->type == LogicalOperatorType::LOGICAL_FILTER) {
      result.filters.push_back(&node->Cast<LogicalFilter>());
    } else {
      result.projections.push_back(&node->Cast<LogicalProjection>().expressions);
    }
    node = node->children[0].get();
  }
  if (node->type != LogicalOperatorType::LOGICAL_GET) {
    return result;
  }
  auto& get = node->Cast<LogicalGet>();
  result.bind = LanceScanBindOf(get);
  if (result.bind == nullptr) {
    return result;
  }
  result.get = &get;
  return result;
}

namespace {

unique_ptr<LogicalOperator> RewriteLanceRowIdInGet(unique_ptr<LogicalOperator> op) {
  auto& get = op->Cast<LogicalGet>();
  auto* scan_bind = LanceScanBindOf(get);
  if (scan_bind == nullptr || scan_bind->mem_wal_enabled) {
    return op;
  }

  column_t filter_col_id = LANCE_COLUMN_IDENTIFIER_ROW_ID;
  auto filter_index = ProjectionIndex(filter_col_id);
  auto filter_ptr = get.table_filters.TryGetFilterByColumnIndex(filter_index);
  if (!filter_ptr) {
    for (auto& entry : get.table_filters) {
      if (entry.GetIndex().GetIndexUnsafe() == COLUMN_IDENTIFIER_ROW_ID) {
        filter_col_id = COLUMN_IDENTIFIER_ROW_ID;
        filter_index = entry.GetIndex();
        filter_ptr = &entry.Filter();
        break;
      }
    }
  }
  if (!filter_ptr) {
    return op;
  }

  vector<uint64_t> row_ids;
  bool const can_take = scan_bind->take_row_ids.empty() &&
                        TryExtractTakeRowIdsFromFilter(*filter_ptr, row_ids) && !row_ids.empty();
  if (can_take) {
    scan_bind->take_row_ids = std::move(row_ids);
    get.table_filters.RemoveFilterByColumnIndex(filter_index);
    return op;
  }

  const auto& col_ids = get.GetColumnIds();
  optional_idx col_pos = optional_idx::Invalid();
  for (idx_t i = 0; i < col_ids.size(); i++) {
    if (col_ids[i].GetPrimaryIndex() == filter_col_id) {
      col_pos = optional_idx(i);
      break;
    }
  }
  if (!col_pos.IsValid()) {
    throw InternalException("Lance scan found a rowid table filter without a rowid column");
  }

  auto col_type =
      filter_col_id == COLUMN_IDENTIFIER_ROW_ID ? LogicalType::ROW_TYPE : LogicalType::UBIGINT;
  auto colref = make_uniq<BoundColumnRefExpression>(
      col_type, ColumnBinding(get.table_index, ProjectionIndex(col_pos.GetIndex())));
  auto filter_expr = filter_ptr->ToExpression(*colref);
  get.table_filters.RemoveFilterByColumnIndex(filter_index);

  auto estimated = op->estimated_cardinality;
  auto filter = make_uniq<LogicalFilter>();
  filter->expressions.push_back(std::move(filter_expr));
  filter->children.push_back(std::move(op));
  filter->estimated_cardinality = estimated;
  return filter;
}

unique_ptr<LogicalOperator> RewriteLanceRowIdInFilter(unique_ptr<LogicalOperator> op) {
  auto& filter_op = op->Cast<LogicalFilter>();
  auto scan = FindLanceScanUnder(*op->children[0], false);
  if (scan.get == nullptr) {
    return op;
  }

  auto& get = *scan.get;
  auto& scan_bind = *scan.bind;
  if (scan_bind.mem_wal_enabled) {
    return op;
  }

  vector<uint64_t> row_ids;
  idx_t idx = 0;
  bool found = false;
  for (idx_t i = 0; i < filter_op.expressions.size(); i++) {
    auto* expr = filter_op.expressions[i].get();
    if (expr == nullptr) {
      continue;
    }
    if (TryExtractTakeRowIdsFromExpression(get, *expr, row_ids)) {
      found = true;
      idx = i;
      break;
    }
  }
  if (!found) {
    return op;
  }

  scan_bind.take_row_ids = row_ids;
  filter_op.expressions.erase(filter_op.expressions.begin() + NumericCast<std::ptrdiff_t>(idx));
  if (filter_op.expressions.empty()) {
    auto child = std::move(op->children[0]);
    child->estimated_cardinality = op->estimated_cardinality;
    return child;
  }
  return op;
}

}

unique_ptr<LogicalOperator> LanceRowIdInRewrite(unique_ptr<LogicalOperator> op) {
  for (auto& child : op->children) {
    child = LanceRowIdInRewrite(std::move(child));
  }

  if (op->type == LogicalOperatorType::LOGICAL_GET) {
    return RewriteLanceRowIdInGet(std::move(op));
  }

  if (op->type != LogicalOperatorType::LOGICAL_FILTER || op->children.size() != 1 ||
      !op->children[0]) {
    return op;
  }

  return RewriteLanceRowIdInFilter(std::move(op));
}

namespace {

void PushDownLanceSampleOptions(LogicalGet& get, LanceScanBindData& scan_bind) {
  scan_bind.sampling_pushed_down = false;
  scan_bind.sample_percentage = 0.0;
  scan_bind.sample_seed = -1;
  scan_bind.sample_repeatable = false;

  if (scan_bind.mem_wal_enabled) {
    return;
  }
  if (get.extra_info.sample_options &&
      get.extra_info.sample_options->method == SampleMethod::SYSTEM_SAMPLE &&
      get.extra_info.sample_options->is_percentage) {
    scan_bind.sampling_pushed_down = true;
    scan_bind.sample_percentage =
        get.extra_info.sample_options->sample_size.DefaultCastAs(LogicalType::DOUBLE)
            .GetValue<double>();
    scan_bind.sample_seed = get.extra_info.sample_options->GetSeed();
    scan_bind.sample_repeatable = get.extra_info.sample_options->repeatable;
  }
}

bool LanceIntermediateFiltersPushable(const LanceScanUnder& scan) {
  if (scan.filters.empty()) {
    return true;
  }
  auto& get = *scan.get;
  auto& scan_bind = *scan.bind;
  for (auto* filter_node : scan.filters) {
    for (auto& expr : filter_node->expressions) {
      auto* expr_ptr = expr.get();
      if (expr_ptr == nullptr) {
        continue;
      }
      string discard_ir;
      if (!TryBuildLanceExprFilterIR(get, scan_bind.names, scan_bind.types, false, *expr_ptr,
                                     discard_ir)) {
        return false;
      }
    }
  }
  return true;
}

bool LanceTakeRowIdFiltersPushable(LogicalGet& get) {
  const auto& col_ids = get.GetColumnIds();
  for (auto& entry : get.table_filters) {
    auto& filter = entry.Filter();
    auto filter_index = entry.GetIndex();
    if (filter_index >= col_ids.size()) {
      continue;
    }
    auto col_id = col_ids[filter_index].GetPrimaryIndex();
    if (col_id != COLUMN_IDENTIFIER_ROW_ID && !IsLanceVirtualRowIdColumnId(col_id)) {
      continue;
    }
    if (IsTakeRowIdFilter(filter)) {
      return false;
    }
  }
  return true;
}

}

unique_ptr<LogicalOperator> LanceLimitOffsetPushdown(unique_ptr<LogicalOperator> op) {
  for (auto& child : op->children) {
    child = LanceLimitOffsetPushdown(std::move(child));
  }

  if (op->type == LogicalOperatorType::LOGICAL_GET) {
    auto& get = op->Cast<LogicalGet>();
    auto* scan_bind = LanceScanBindOf(get);
    if (scan_bind == nullptr) {
      return op;
    }

    PushDownLanceSampleOptions(get, *scan_bind);
    return op;
  }

  if (op->type != LogicalOperatorType::LOGICAL_LIMIT) {
    return op;
  }

  auto& limit_op = op->Cast<LogicalLimit>();
  optional_idx pushed_limit = optional_idx::Invalid();
  idx_t pushed_offset = 0;
  if (!TryParseConstantLimitOffset(limit_op, pushed_limit, pushed_offset)) {
    return op;
  }
  if (op->children.empty() || !op->children[0]) {
    return op;
  }

  auto scan = FindLanceScanUnder(*op->children[0], true);
  if (scan.get == nullptr) {
    return op;
  }

  auto& get = *scan.get;
  if (get.extra_info.sample_options) {
    return op;
  }

  if (!LanceIntermediateFiltersPushable(scan)) {
    return op;
  }

  auto& scan_bind = *scan.bind;
  if (!scan_bind.take_row_ids.empty()) {
    return op;
  }
  if (!LanceTakeRowIdFiltersPushable(get)) {
    return op;
  }

  auto probe = ProbeLanceTableFilterIR(get, scan_bind.names, scan_bind.types);
  if (!probe.all_filters_pushed) {
    return op;
  }

  scan_bind.limit_offset_pushed_down = true;
  scan_bind.pushed_limit = pushed_limit;
  scan_bind.pushed_offset = pushed_offset;

  auto child = std::move(op->children[0]);
  child->estimated_cardinality = op->estimated_cardinality;
  return child;
}

void LanceLimitOffsetPushdownOptimizer([[maybe_unused]] OptimizerExtensionInput& input,
                                       unique_ptr<LogicalOperator>& plan) {
  plan = LanceLimitOffsetPushdown(std::move(plan));
}

struct LanceExecFilterParts {
  vector<string> parts;
  vector<string> pushed_predicates;
  vector<idx_t> extra_scan_col_ids;
  string ir_message;
  string abandon_reason;
  bool ok = false;
  bool abandoned = false;
};

LanceExecFilterParts CollectLanceExecFilterParts(LogicalGet& scan_get, LanceScanBindData& scan_bind,
                                                 vector<unique_ptr<Expression>>* filter_exprs) {
  LanceExecFilterParts result;
  if (scan_get.table_filters.HasFilters()) {
    auto table_filters = ProbeLanceTableFilterIR(scan_get, scan_bind.names, scan_bind.types);
    if (!table_filters.all_filters_pushed) {
      return result;
    }
    result.parts = std::move(table_filters.parts);
    result.pushed_predicates = std::move(table_filters.pushed_predicates);
    result.extra_scan_col_ids = std::move(table_filters.column_ids);
  }

  if ((filter_exprs != nullptr) && !filter_exprs->empty()) {
    result.parts.reserve(result.parts.size() + filter_exprs->size());
    for (auto& expr : *filter_exprs) {
      if (!expr) {
        return {};
      }
      string part;
      LancePushdownVerdict verdict;
      if (!TryBuildLanceExprFilterIR(scan_get, scan_bind.names, scan_bind.types, false, *expr, part,
                                     {LancePushdownTarget::EXEC_MESSAGE, &verdict})) {
        if (verdict.pushable) {
          result.abandoned = true;
          result.abandon_reason = "the filter IR encoder refused a predicate the gate accepted (" +
                                  verdict.ToString() + ")";
        }
        return result;
      }
      result.parts.push_back(std::move(part));
      result.pushed_predicates.push_back(expr->ToString());
    }
  }

  if (!scan_bind.lance_pushed_filter_ir_parts.empty()) {
    result.parts.reserve(result.parts.size() + scan_bind.lance_pushed_filter_ir_parts.size());
    for (auto& part : scan_bind.lance_pushed_filter_ir_parts) {
      result.parts.push_back(part);
    }
    result.pushed_predicates.insert(result.pushed_predicates.end(),
                                    scan_bind.pushed_predicates.begin(),
                                    scan_bind.pushed_predicates.end());
  }

  if (!result.parts.empty() && !TryEncodeLanceFilterIRMessage(result.parts, result.ir_message)) {
    result.abandoned = true;
    result.abandon_reason = "the filter IR message could not be encoded";
    return result;
  }
  result.ok = true;
  return result;
}

namespace hyleon_testing {

void LanceScanNonStandardExecAbandon(std::string& abandon_reason) {
  abandon_reason = "the exec plan failed with a non-standard exception";
  HyleonRethrowFatalAsFatal(ExceptionType::INTERNAL, abandon_reason);
}

}

unique_ptr<LanceExecBindData> BuildLanceExecBind(ClientContext& context,
                                                 const LanceScanBindData& scan_bind,
                                                 const string& exec_ir, string& abandon_reason) {
  try {
    auto exec_bind = make_uniq<LanceExecBindData>();
    exec_bind->file_path = scan_bind.file_path;
    exec_bind->exec_ir = exec_ir;
    exec_bind->authorization_table_id =
        LanceAuthorizationTableId(context, scan_bind.table_entry.get());
    const auto* lance_table = dynamic_cast<const LanceTableEntry*>(scan_bind.table_entry.get());
    if (lance_table != nullptr) {
      string display_uri;
      exec_bind->dataset_entry = LanceGetOrOpenDatasetEntryForTable(
          context, *lance_table, display_uri, &exec_bind->dataset_cache_hit);
      exec_bind->file_path = display_uri;
    } else {
      exec_bind->dataset_entry =
          LanceGetOrOpenDatasetEntry(context, exec_bind->file_path, &exec_bind->dataset_cache_hit);
    }
    exec_bind->dataset = exec_bind->dataset_entry ? exec_bind->dataset_entry->Handle() : nullptr;
    if (exec_bind->dataset == nullptr) {
      throw IOException("Failed to open Lance dataset for exec pushdown: " + exec_bind->file_path +
                        LanceFormatErrorSuffix());
    }

    auto* schema_handle = lance_get_exec_schema(
        exec_bind->dataset,
        exec_bind->exec_ir.empty() ? nullptr : const_data_ptr_cast(exec_bind->exec_ir.data()),
        exec_bind->exec_ir.size());
    vector<Identifier> exec_names;
    LanceLoadArrowSchema(context, schema_handle, "Lance exec IR", exec_bind->file_path,
                         {&exec_bind->schema_root.arrow_schema, &exec_bind->arrow_table,
                          &exec_bind->names, &exec_bind->types},
                         exec_bind->types, exec_names);
    return exec_bind;
  } catch (std::exception& ex) {
    const bool exec_ir_rejected = dynamic_cast<const IOException*>(&ex) != nullptr;
    if (!exec_ir_rejected && LanceProbeRethrows(ex)) {
      throw;
    }
    abandon_reason = ex.what();
  } catch (...) {
    hyleon_testing::LanceScanNonStandardExecAbandon(abandon_reason);
  }
  return nullptr;
}

bool LanceExecTypesMatch(const vector<LogicalType>& exec_types,
                         const vector<LogicalType>& expected_types, string& abandon_reason) {
  if (exec_types.size() != expected_types.size()) {
    abandon_reason = "the exec plan returns " + to_string(exec_types.size()) +
                     " columns where the plan it replaces returns " +
                     to_string(expected_types.size());
    return false;
  }
  for (idx_t i = 0; i < exec_types.size(); i++) {
    if (exec_types[i] != expected_types[i]) {
      abandon_reason = "the exec plan returns " + exec_types[i].ToString() + " for column " +
                       to_string(i) + " where the plan it replaces returns " +
                       expected_types[i].ToString();
      return false;
    }
  }
  return true;
}

unique_ptr<LogicalOperator> TryLanceExecRewrite(ClientContext& context, Optimizer& optimizer,
                                                LogicalAggregate& agg_op,
                                                const LogicalOrder* order_op,
                                                const LogicalProjection* post_projection,
                                                const vector<LogicalType>& expected_types,
                                                idx_t estimated_cardinality) {
  auto abandon = [&](const string& reason) -> unique_ptr<LogicalOperator> {
    DUCKDB_LOG_WARNING(context, "Lance exec pushdown: %s", reason);
    return nullptr;
  };

  if (agg_op.children.size() != 1 || !agg_op.children[0]) {
    return nullptr;
  }

  auto scan = FindLanceScanUnder(*agg_op.children[0], true);
  if (scan.get == nullptr || scan.filters.size() > 1) {
    return nullptr;
  }
  auto& scan_get = *scan.get;
  auto& scan_bind = *scan.bind;
  auto* const filter_exprs = scan.filters.empty() ? nullptr : &scan.filters[0]->expressions;

  if (scan_get.extra_info.sample_options) {
    return nullptr;
  }

  auto filter_parts = CollectLanceExecFilterParts(scan_get, scan_bind, filter_exprs);
  if (!filter_parts.ok) {
    if (filter_parts.abandoned) {
      return abandon(filter_parts.abandon_reason);
    }
    return nullptr;
  }

  string exec_ir;
  if (!TryEncodeLanceExecIRv1(scan_get, scan_bind,
                              {filter_parts.ir_message, filter_parts.extra_scan_col_ids},
                              scan.projections, agg_op, {order_op, post_projection}, exec_ir)) {
    return abandon("the exec IR encoder could not render the aggregate plan");
  }

  string exec_ir_without_filter;
  if (!filter_parts.ir_message.empty()) {
    TryEncodeLanceExecIRv1(scan_get, scan_bind, {}, scan.projections, agg_op,
                           {order_op, post_projection}, exec_ir_without_filter);
  }

  string bind_failure;
  auto exec_bind = BuildLanceExecBind(context, scan_bind, exec_ir, bind_failure);
  if (!exec_bind) {
    return abandon(bind_failure);
  }
  exec_bind->pushed_predicates = std::move(filter_parts.pushed_predicates);
  auto exec_names = exec_bind->arrow_table.GetNames();
  auto exec_types = exec_bind->arrow_table.GetTypes();

  string type_mismatch;
  if (!LanceExecTypesMatch(exec_types, expected_types, type_mismatch)) {
    return abandon(type_mismatch);
  }

  vector<Identifier> exec_identifiers;
  exec_identifiers.reserve(exec_names.size());
  for (auto& name : exec_names) {
    exec_identifiers.emplace_back(name);
  }
  exec_bind->filter_pushed_down = !exec_ir_without_filter.empty();
  exec_bind->exec_ir_without_filter = std::move(exec_ir_without_filter);

  auto exec_get = make_uniq<LogicalGet>(
      optimizer.binder.GenerateTableIndex(), BoundTableFunction(LanceExecFunction()),
      std::move(exec_bind), exec_types, std::move(exec_identifiers));
  exec_get->parameters.push_back(Value(exec_get->bind_data->Cast<LanceExecBindData>().file_path));
  exec_get->parameters.push_back(Value::BLOB_RAW(exec_ir));

  vector<ColumnIndex> column_ids;
  column_ids.reserve(exec_types.size());
  for (idx_t i = 0; i < exec_types.size(); i++) {
    column_ids.emplace_back(NumericCast<column_t>(i));
  }
  exec_get->SetColumnIds(std::move(column_ids));
  exec_get->SetEstimatedCardinality(estimated_cardinality);

  LogicalLanceExecBindings const exec_bindings{agg_op.group_index, agg_op.aggregate_index,
                                               agg_op.groups.size()};
  auto exec = make_uniq<LogicalLanceExec>(exec_bindings, expected_types, std::move(exec_get));
  exec->SetEstimatedCardinality(estimated_cardinality);
  return exec;
}

unique_ptr<LogicalOperator> LanceExecPushdown(ClientContext& context, Optimizer& optimizer,
                                              unique_ptr<LogicalOperator> op) {
  if (op->type == LogicalOperatorType::LOGICAL_ORDER_BY) {
    auto& order = op->Cast<LogicalOrder>();
    if (op->children.size() == 1 && op->children[0]) {
      auto* child = op->children[0].get();
      const LogicalProjection* post_projection = nullptr;
      if (child->type == LogicalOperatorType::LOGICAL_PROJECTION) {
        post_projection = &child->Cast<LogicalProjection>();
        if (child->children.size() != 1 || !child->children[0]) {
          return op;
        }
        child = child->children[0].get();
      }
      if ((child != nullptr) &&
          child->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
        auto& agg = child->Cast<LogicalAggregate>();
        if (auto rewritten = TryLanceExecRewrite(context, optimizer, agg, &order, post_projection,
                                                 op->types, child->estimated_cardinality)) {
          return rewritten;
        }
      }
    }
  }

  for (auto& child : op->children) {
    child = LanceExecPushdown(context, optimizer, std::move(child));
  }

  if (op->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
    return op;
  }
  auto& agg = op->Cast<LogicalAggregate>();
  if (auto rewritten = TryLanceExecRewrite(context, optimizer, agg, nullptr, nullptr, op->types,
                                           op->estimated_cardinality)) {
    return rewritten;
  }
  return op;
}

void LanceExecPushdownOptimizer(OptimizerExtensionInput& input, unique_ptr<LogicalOperator>& plan) {
  plan = LanceExecPushdown(input.context, input.optimizer, std::move(plan));
}

void LanceRowIdInRewriteOptimizer([[maybe_unused]] OptimizerExtensionInput& input,
                                  unique_ptr<LogicalOperator>& plan) {
  plan = LanceRowIdInRewrite(std::move(plan));
}

unique_ptr<LogicalOperator> LanceLikePushdown(unique_ptr<LogicalOperator> op) {
  for (auto& child : op->children) {
    child = LanceLikePushdown(std::move(child));
  }

  if (op->type != LogicalOperatorType::LOGICAL_FILTER || op->children.size() != 1 ||
      !op->children[0]) {
    return op;
  }

  auto& filter_op = op->Cast<LogicalFilter>();
  auto scan = FindLanceScanUnder(*op->children[0], false);
  if (scan.get == nullptr) {
    return op;
  }

  auto& get = *scan.get;
  auto& scan_bind = *scan.bind;

  for (auto& expr : filter_op.expressions) {
    if (!expr) {
      continue;
    }
    if (expr->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
      continue;
    }
    auto& func = expr->Cast<BoundFunctionExpression>();
    LanceLikeOperatorFlags like_flags;
    if (!LanceLikeOperatorOf(func.Function().GetName().GetIdentifierName(), like_flags)) {
      continue;
    }

    string filter_ir;
    if (!TryBuildLanceExprFilterIR(get, scan_bind.names, scan_bind.types, false, *expr,
                                   filter_ir)) {
      continue;
    }
    scan_bind.lance_pushed_filter_ir_parts.push_back(std::move(filter_ir));
  }

  return op;
}

void LanceLikePushdownOptimizer([[maybe_unused]] OptimizerExtensionInput& input,
                                unique_ptr<LogicalOperator>& plan) {
  plan = LanceLikePushdown(std::move(plan));
}

unique_ptr<LogicalOperator> LanceCardinalityFixup(ClientContext& context,
                                                  unique_ptr<LogicalOperator> op) {
  for (auto& child : op->children) {
    child = LanceCardinalityFixup(context, std::move(child));
  }

  if (op->type != LogicalOperatorType::LOGICAL_GET) {
    return op;
  }

  auto& get = op->Cast<LogicalGet>();
  auto* scan_bind = LanceScanBindOf(get);
  if (scan_bind == nullptr) {
    if (get.function.GetName() != "__lance_scan" || get.parameters.size() != 1 ||
        get.parameters[0].IsNull() || get.parameters[0].type() != LogicalType::VARCHAR) {
      return op;
    }

    auto path = get.parameters[0].GetValue<string>();
    auto dataset = LanceOpenPathDataset(context, path);
    if (!dataset) {
      return op;
    }
    auto rows = lance_dataset_count_rows(dataset.Handle());
    if (rows < 0) {
      return op;
    }
    get.SetEstimatedCardinality(NumericCast<idx_t>(rows));
    return op;
  }

  if (!scan_bind->take_row_ids.empty()) {
    get.SetEstimatedCardinality(scan_bind->take_row_ids.size());
    return op;
  }

  if (scan_bind->dataset == nullptr) {
    return op;
  }

  if (get.table_filters.HasFilters()) {
    return op;
  }

  auto rows = LanceScanRowCount(*scan_bind);
  if (!rows.IsValid()) {
    return op;
  }
  get.SetEstimatedCardinality(rows.GetIndex());
  return op;
}

void LanceCardinalityFixupOptimizer(OptimizerExtensionInput& input,
                                    unique_ptr<LogicalOperator>& plan) {
  plan = LanceCardinalityFixup(input.context, std::move(plan));
}

}

void RegisterLanceScanOptimizer(DBConfig& config) {
  OptimizerExtension exec_ext;
  exec_ext.optimize_function = LanceExecPushdownOptimizer;
  OptimizerExtension::Register(config, std::move(exec_ext));

  OptimizerExtension rowid_take_ext;
  rowid_take_ext.optimize_function = LanceRowIdInRewriteOptimizer;
  OptimizerExtension::Register(config, std::move(rowid_take_ext));

  OptimizerExtension like_ext;
  like_ext.optimize_function = LanceLikePushdownOptimizer;
  OptimizerExtension::Register(config, std::move(like_ext));

  OptimizerExtension limit_ext;
  limit_ext.optimize_function = LanceLimitOffsetPushdownOptimizer;
  OptimizerExtension::Register(config, std::move(limit_ext));

  OptimizerExtension cardinality_ext;
  cardinality_ext.optimize_function = LanceCardinalityFixupOptimizer;
  OptimizerExtension::Register(config, std::move(cardinality_ext));
}

struct LanceExecGlobalState : public ArrowScanGlobalState {
  std::atomic<idx_t> lines_read{0};
  std::atomic<idx_t> record_batches{0};
  std::atomic<idx_t> record_batch_rows{0};
  std::atomic<idx_t> bytes_decoded{0};
  std::atomic<idx_t> filter_pushdown_fallbacks{0};

  bool collect_metrics = false;
  vector<string> pushed_predicates;
  std::mutex stream_open_mutex;
  bool filter_pushed_down = false;
  string first_stream_failure;
};

struct LanceExecLocalState : public LanceStreamLocalState {
  explicit LanceExecLocalState(unique_ptr<ArrowArrayWrapper> current_chunk, ClientContext& context)
      : LanceStreamLocalState(std::move(current_chunk), context) {}

  LanceExecGlobalState* global_state = nullptr;
};

struct LanceExecStreamMetrics {
  LanceExecGlobalState* global;

  void RowsScanned(idx_t rows) const {
    global->lines_read.fetch_add(rows);
  }
  void OutputConverted(DataChunk& output) const {
    if (global->collect_metrics) {
      global->bytes_decoded.fetch_add(output.GetDataSize());
    }
  }
};

namespace {

void* LanceOpenExecStreamRaw(const LanceExecBindData& bind_data, bool with_filter,
                             int64_t threads) {
  const auto& exec_ir = with_filter ? bind_data.exec_ir : bind_data.exec_ir_without_filter;
  return lance_create_dataset_exec_stream_ir(bind_data.dataset, const_data_ptr_cast(exec_ir.data()),
                                             exec_ir.size(), threads);
}

unique_ptr<FunctionData> LanceExecBind(ClientContext& context, TableFunctionBindInput& input,
                                       vector<LogicalType>& return_types,
                                       vector<Identifier>& names) {
  if (input.inputs.size() != 2 || physical_ai::Argument(input, 0, "LanceExecBind").IsNull() ||
      physical_ai::Argument(input, 1, "LanceExecBind").IsNull()) {
    throw InvalidInputException("__lance_exec requires (path, exec_ir)");
  }

  auto result = make_uniq<LanceExecBindData>();
  result->file_path = physical_ai::ArgumentString(input, 0, "LanceExecBind");
  result->exec_ir = physical_ai::Argument(input, 1, "LanceExecBind")
                        .DefaultCastAs(LogicalType::BLOB)
                        .GetValue<string>();

  result->dataset_entry =
      LanceGetOrOpenDatasetEntry(context, result->file_path, &result->dataset_cache_hit);
  result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
  LanceRequireDataset(result->dataset, result->file_path);

  auto* schema_handle = lance_get_exec_schema(
      result->dataset,
      result->exec_ir.empty() ? nullptr : const_data_ptr_cast(result->exec_ir.data()),
      result->exec_ir.size());
  LanceLoadArrowSchema(
      context, schema_handle, "Lance exec IR", result->file_path,
      {&result->schema_root.arrow_schema, &result->arrow_table, &result->names, &result->types},
      return_types, names);
  return result;
}

unique_ptr<GlobalTableFunctionState> LanceExecInitGlobal(ClientContext& context,
                                                         TableFunctionInitInput& input) {
  auto state = make_uniq_base<GlobalTableFunctionState, LanceExecGlobalState>();
  auto& global = state->Cast<LanceExecGlobalState>();
  global.collect_metrics = QueryProfiler::Get(context).IsEnabled();
  if (input.bind_data) {
    const auto& bind_data = input.bind_data->Cast<LanceExecBindData>();
    LanceAuthorizeTableId(context, bind_data.authorization_table_id, "SELECT", "SELECT");
    global.pushed_predicates = bind_data.pushed_predicates;
    global.filter_pushed_down = bind_data.filter_pushed_down;
  }
  return state;
}

unique_ptr<LocalTableFunctionState> LanceExecLocalInit(ExecutionContext& context,
                                                       TableFunctionInitInput& input,
                                                       GlobalTableFunctionState* global_state) {
  const auto& bind_data = input.bind_data->Cast<LanceExecBindData>();
  auto& global = global_state->Cast<LanceExecGlobalState>();

  auto chunk = make_uniq<ArrowArrayWrapper>();
  auto result = make_uniq<LanceExecLocalState>(std::move(chunk), context.client);
  result->global_state = &global;
  result->filter_pushed_down = global.filter_pushed_down;
  std::lock_guard<std::mutex> const lock(global.stream_open_mutex);
  if (!global.first_stream_failure.empty()) {
    ThrowLanceExecStreamCreateFailure(global.first_stream_failure);
  }
  auto threads = NumericCast<int64_t>(context.client.db->NumberOfThreads());
  if (global.filter_pushed_down && !bind_data.exec_ir_without_filter.empty()) {
    auto attempt = LanceCreateStreamChecked(LanceOpenExecStreamRaw(bind_data, true, threads));
    if (attempt.IsSuccess()) {
      result->stream = attempt.stream;
      return result;
    }
    const auto decision = LanceDecideFilterFallback(attempt.failure, false, false);
    if (decision.retry) {
      global.filter_pushdown_fallbacks.fetch_add(1);
      global.filter_pushed_down = false;
      result->filter_pushed_down = false;
      auto retry = LanceCreateStreamChecked(LanceOpenExecStreamRaw(bind_data, false, threads));
      if (retry.IsSuccess()) {
        result->stream = retry.stream;
        return result;
      }
      global.first_stream_failure = LanceDescribeStreamCreateFailure(
          LanceCombineStreamCreateFailures(attempt.failure, retry.failure));
      ThrowLanceExecStreamCreateFailure(global.first_stream_failure);
    }
    global.first_stream_failure = LanceDescribeStreamCreateFailure(attempt.failure);
    ThrowLanceExecStreamCreateFailure(global.first_stream_failure);
  }
  const auto uses_fallback_ir = !bind_data.exec_ir_without_filter.empty();
  auto opened =
      LanceCreateStreamChecked(LanceOpenExecStreamRaw(bind_data, !uses_fallback_ir, threads));
  if (opened.IsFailure()) {
    global.first_stream_failure = LanceDescribeStreamCreateFailure(opened.failure);
    ThrowLanceExecStreamCreateFailure(global.first_stream_failure);
  }
  result->stream = opened.stream;
  return result;
}

bool LanceExecLoadNextBatch(LanceExecLocalState& local_state) {
  if (local_state.stream == nullptr) {
    return false;
  }
  OwnedArrowBatch batch;
  try {
    if (!LanceNextStreamBatchToArrowChunk(local_state.stream, batch)) {
      return false;
    }
  } catch (const IOException& error) {
    if (local_state.global_state == nullptr ||
        local_state.global_state->pushed_predicates.empty()) {
      throw;
    }
    ThrowLancePushedPredicateFailure(local_state.global_state->pushed_predicates, error);
  }

  batch.CoerceLanceColumns();
  auto& new_chunk = batch.chunk;

  if (local_state.global_state != nullptr) {
    local_state.global_state->record_batches.fetch_add(1);
    auto rows = NumericCast<idx_t>(new_chunk->arrow_array.length);
    local_state.global_state->record_batch_rows.fetch_add(rows);
  }

  local_state.chunk = std::move(batch.chunk);
  local_state.Reset();
  return true;
}

void LanceExecFunc(ClientContext& context, TableFunctionInput& data, DataChunk& output) {
  if (!data.local_state) {
    return;
  }

  const auto& bind_data = data.bind_data->Cast<LanceExecBindData>();
  auto& global_state = data.global_state->Cast<LanceExecGlobalState>();
  auto& local_state = data.local_state->Cast<LanceExecLocalState>();

  LanceStreamScanOutput(
      context, output, local_state, global_state, bind_data.arrow_table,
      [&]() { return LanceExecLoadNextBatch(local_state); }, LanceExecStreamMetrics{&global_state});
}

InsertionOrderPreservingMap<string> LanceExecToString(TableFunctionToStringInput& input) {
  InsertionOrderPreservingMap<string> result;
  const auto& bind_data = input.bind_data->Cast<LanceExecBindData>();
  result["Lance Path"] = bind_data.file_path;
  result["Lance Exec IR Bytes"] = to_string(bind_data.exec_ir.size());
  result["Lance Dataset Cache Hit"] = hyleon::pgwire::BoolText(bind_data.dataset_cache_hit);
  return result;
}

void LanceExecGetMetrics(TableFunctionGetMetricsInput& input) {
  if (!input.global_state) {
    return;
  }
  const auto& bind_data = input.bind_data->Cast<LanceExecBindData>();
  auto& global_state = input.global_state->Cast<LanceExecGlobalState>();
  auto& metrics = input.operator_metrics;

  metrics.rows_scanned = global_state.lines_read.load();
  metrics.AddExtraInfo("Lance Path", bind_data.file_path);
  metrics.AddExtraInfo("Lance Exec IR Bytes", to_string(bind_data.exec_ir.size()));
  metrics.AddExtraInfo("Lance Filter Pushdown Fallbacks",
                       to_string(global_state.filter_pushdown_fallbacks.load()));
  metrics.AddExtraInfo("Lance Dataset Cache Hit",
                       std::string(hyleon::pgwire::BoolText(bind_data.dataset_cache_hit)));
  metrics.AddExtraInfo("Lance Record Batches", to_string(global_state.record_batches.load()));
  metrics.AddExtraInfo("Lance Record Batch Rows", to_string(global_state.record_batch_rows.load()));
  metrics.AddExtraInfo("Lance Rows Scanned", to_string(global_state.lines_read.load()));
  if (global_state.collect_metrics) {
    metrics.AddExtraInfo("Lance Bytes Decoded", to_string(global_state.bytes_decoded.load()));
  }
}

TableFunction LanceExecFunction() {
  TableFunction function("__lance_exec", {LogicalType::VARCHAR, LogicalType::BLOB}, LanceExecFunc,
                         LanceExecBind, LanceExecInitGlobal, LanceExecLocalInit);
  function.to_string = LanceExecToString;
  function.get_metrics = LanceExecGetMetrics;
  return function;
}

void ConfigureLanceScanFunction(TableFunction& function) {
  function.serialize = LanceScanSerialize;
  function.deserialize = LanceScanDeserialize;
  function.projection_pushdown = true;
  function.filter_pushdown = true;
  function.filter_prune = true;
  function.sampling_pushdown = true;
  function.cardinality = LanceScanCardinality;
  function.get_partition_stats = LanceScanGetPartitionStats;
  function.supports_pushdown_type = LanceSupportsPushdownType;
  function.pushdown_expression = LancePushdownExpression;
  function.pushdown_complex_filter = LancePushdownComplexFilter;
  function.get_virtual_columns = LanceGetVirtualColumns;
  function.to_string = LanceScanToString;
  function.get_metrics = LanceScanGetMetrics;
}

TableFunction LanceTableScanFunction() {
  TableFunction function("__lance_table_scan", {}, LanceScanFunc);
  ConfigureLanceScanFunction(function);
  function.get_table_entry =
      [](optional_ptr<const FunctionData> bind_data) -> optional_ptr<TableCatalogEntry> {
    const auto* scan_bind = dynamic_cast<const LanceScanBindData*>(bind_data.get());
    if ((scan_bind != nullptr) && scan_bind->table_entry) {
      return scan_bind->table_entry.get_mutable();
    }
    return nullptr;
  };
  function.init_global = LanceScanInitGlobal;
  function.init_local = LanceScanLocalInit;
  return function;
}

string PartitionColumnFromKeys(const CreateTableInfo& info) {
  if (info.partition_keys.size() != 1 ||
      info.partition_keys[0]->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
    return {};
  }
  const auto& ref = info.partition_keys[0]->Cast<ColumnRefExpression>();
  if (ref.ColumnNames().empty()) {
    return {};
  }
  return ref.ColumnNames().back().GetIdentifierName();
}

}

LanceTableEntry::LanceTableEntry(Catalog& catalog, SchemaCatalogEntry& schema,
                                 CreateTableInfo& info, string dataset_uri)
    : TableCatalogEntry(catalog, schema, info),
      dataset_uri(std::move(dataset_uri)),
      columns(std::move(info.columns)) {
  partition_column = PartitionColumnFromKeys(info);
}

namespace {

string LanceNamespaceDisplayUri(const LanceNamespaceTableConfig& config) {
  if (!config.display_uri.empty()) {
    return config.display_uri;
  }
  if (config.IsDirectory()) {
    return physical_ai::JoinUrlPath(config.root, config.table_id);
  }
  return physical_ai::JoinUrlPath(config.endpoint_options.endpoint, config.table_id);
}

unique_ptr<LanceTableEntry> MakeLanceTableEntryLike(const LanceTableEntry& like,
                                                    CreateTableInfo& info) {
  if (like.IsNamespaceBacked()) {
    return make_uniq<LanceTableEntry>(like.catalog, like.schema, info, like.NamespaceConfig());
  }
  return make_uniq<LanceTableEntry>(like.catalog, like.schema, info, like.DatasetUri());
}

}

LanceTableEntry::LanceTableEntry(Catalog& catalog, SchemaCatalogEntry& schema,
                                 CreateTableInfo& info, LanceNamespaceTableConfig config)
    : TableCatalogEntry(catalog, schema, info),
      dataset_uri(LanceNamespaceDisplayUri(config)),
      namespace_config(make_uniq<LanceNamespaceTableConfig>(std::move(config))),
      columns(std::move(info.columns)) {
  partition_column = PartitionColumnFromKeys(info);
}

void LanceTableEntry::CopyEntryStateTo(LanceTableEntry& target) const {
  target.SetCoercedColumnNames(coerced_column_names);
  target.partition_column = partition_column;
  target.SetPartitionMetadata(partition_store, partition_table_id);
  target.SetRegistryMetadata(registry_store, registry_table_id);
  target.SetDisplayUri(DisplayUri());
  if (IsUnreadableDataset()) {
    target.SetUnreadableDataset(UnreadableDatasetError());
  }
}

unique_ptr<LanceTableEntry> LanceTableEntry::Renamed(const Identifier& new_name) const {
  auto create_info = make_uniq<CreateTableInfo>(schema, new_name);
  create_info->temporary = temporary;
  create_info->internal = internal;
  create_info->comment = comment;
  create_info->tags = tags;
  create_info->columns = columns.Copy();
  for (const auto& constraint : constraints) {
    create_info->constraints.push_back(constraint->Copy());
  }
  auto renamed = MakeLanceTableEntryLike(*this, *create_info);
  CopyEntryStateTo(*renamed);
  return renamed;
}

namespace {

unique_ptr<CatalogEntry> BuildUpdatedLanceTableEntry(ClientContext& context,
                                                     const LanceTableEntry& base, bool internal) {
  string display_uri;
  const LanceDatasetHandle dataset = LanceOpenTableDataset(context, base, display_uri, false);

  CreateTableInfo create_info(base.schema, base.name);
  create_info.internal = internal;
  create_info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;

  vector<string> coerced;
  LancePopulateColumnsFromDataset(context, dataset.Handle(), create_info.columns,
                                  &create_info.constraints, &coerced);

  auto entry = MakeLanceTableEntryLike(base, create_info);
  entry->SetCoercedColumnNames(std::move(coerced));
  entry->SetRegistryMetadata(base.RegistryStore(), base.RegistryTableId());
  entry->SetDisplayUri(base.DisplayUri());
  LanceApplyTableCommentMetadata(dataset.Handle(), *entry);

  return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(entry));
}

unique_ptr<CatalogEntry> ReloadLanceTableEntryAfterAlter(ClientContext& context,
                                                         const LanceTableEntry& table) {
  LanceInvalidateDatasetCacheForTable(context, table);
  return BuildUpdatedLanceTableEntry(context, table, table.internal);
}

[[noreturn]] void ThrowLanceAlterFailure(const string& action, const string& display_uri) {
  throw IOException("Failed to " + action + " in Lance dataset: " + display_uri +
                    LanceFormatErrorSuffix());
}

void ValidateAlterColumnTypeTarget(const LogicalType& type) {
  switch (type.id()) {
    case LogicalTypeId::BOOLEAN:
    case LogicalTypeId::TINYINT:
    case LogicalTypeId::UTINYINT:
    case LogicalTypeId::SMALLINT:
    case LogicalTypeId::USMALLINT:
    case LogicalTypeId::INTEGER:
    case LogicalTypeId::UINTEGER:
    case LogicalTypeId::BIGINT:
    case LogicalTypeId::UBIGINT:
    case LogicalTypeId::FLOAT:
    case LogicalTypeId::DOUBLE:
    case LogicalTypeId::DATE:
    case LogicalTypeId::TIME:
    case LogicalTypeId::TIMESTAMP:
    case LogicalTypeId::TIMESTAMP_TZ:
    case LogicalTypeId::VARCHAR:
    case LogicalTypeId::BLOB:
    case LogicalTypeId::LIST:
    case LogicalTypeId::ARRAY:
      return;
    default:
      break;
  }
  throw NotImplementedException(
      "Lance ALTER COLUMN TYPE only supports a limited set of DuckDB types "
      "(BOOLEAN, integer/floating, DATE/TIME/TIMESTAMP, VARCHAR, BLOB, "
      "LIST, ARRAY).");
}

bool IsImplicitCastUsingExpression(const ParsedExpression& expr, const Identifier& column_name,
                                   const LogicalType& target_type) {
  if (expr.GetExpressionClass() != ExpressionClass::CAST) {
    return false;
  }
  const auto& cast_expr = expr.Cast<CastExpression>();
  if (cast_expr.IsTryCast()) {
    return false;
  }

  LogicalType expression_cast_type;
  if (!LanceProbeAllows(
          [&] { expression_cast_type = UnboundType::TryDefaultBind(cast_expr.TargetType()); })) {
    return false;
  }
  if (expression_cast_type != target_type) {
    return false;
  }
  if (cast_expr.Child().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
    return false;
  }
  const auto& col_ref = cast_expr.Child().Cast<ColumnRefExpression>();
  if (col_ref.ColumnNames().empty()) {
    return false;
  }
  return col_ref.ColumnNames().back() == column_name;
}

unique_ptr<CatalogEntry> LanceAlterTableAddColumn(ClientContext& context, LanceTableEntry& table,
                                                  LanceDatasetHandle& dataset,
                                                  const string& display_uri,
                                                  const AddColumnInfo& add) {
  if (add.if_column_not_exists && table.ColumnExists(add.new_column.Name())) {
    return nullptr;
  }
  vector<string> const names{add.new_column.Name().GetIdentifierName()};
  vector<LogicalType> const types{add.new_column.Type()};

  OwnedArrowSchema new_schema_root;
  auto props = LanceStorageClientProperties(context.GetClientProperties());
  ArrowConverter::ToArrowSchema(&new_schema_root.arrow_schema, types, names, props);

  vector<string> expressions;
  if (add.new_column.HasDefaultValue()) {
    expressions.push_back(add.new_column.DefaultValue().ToString());
  }
  vector<const char*> expr_ptrs = LanceStringPointerArray(expressions);

  auto rc = lance_dataset_add_columns(dataset.Handle(), &new_schema_root.arrow_schema,
                                      expr_ptrs.empty() ? nullptr : expr_ptrs.data(),
                                      expr_ptrs.size(), 0);
  if (rc != 0) {
    ThrowLanceAlterFailure("add column", display_uri);
  }

  if (add.new_column.HasDefaultValue()) {
    string reopen_uri;
    dataset = LanceOpenTableDataset(context, table, reopen_uri, false);
    if (!dataset) {
      throw IOException(
          "Failed to reopen the Lance dataset to store the default "
          "expression for column " +
          add.new_column.Name() + ": " + display_uri + LanceFormatErrorSuffix());
    }
    auto default_expr = add.new_column.DefaultValue().ToString();
    auto metadata_rc = lance_dataset_update_field_metadata(
        dataset.Handle(), add.new_column.Name().c_str(), LANCE_FIELD_DEFAULT_EXPR_METADATA_KEY,
        default_expr.c_str());
    if (metadata_rc != 0) {
      throw IOException("Failed to store the default expression for column " +
                        add.new_column.Name() + " in the Lance dataset: " + display_uri +
                        LanceFormatErrorSuffix());
    }
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableRemoveColumn(ClientContext& context, LanceTableEntry& table,
                                                     const LanceDatasetHandle& dataset,
                                                     const string& display_uri,
                                                     const RemoveColumnInfo& drop) {
  if (drop.if_column_exists && !table.ColumnExists(drop.removed_column)) {
    return nullptr;
  }
  std::array<const char*, 1> cols = {drop.removed_column.c_str()};
  auto rc = lance_dataset_drop_columns(dataset.Handle(), cols.data(), cols.size());
  if (rc != 0) {
    ThrowLanceAlterFailure("drop column", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableRenameColumn(ClientContext& context, LanceTableEntry& table,
                                                     const LanceDatasetHandle& dataset,
                                                     const string& display_uri,
                                                     const RenameColumnInfo& rename) {
  auto rc = lance_dataset_alter_columns_rename(dataset.Handle(), rename.old_name.c_str(),
                                               rename.new_name.c_str());
  if (rc != 0) {
    ThrowLanceAlterFailure("rename column", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableChangeColumnType(ClientContext& context,
                                                         LanceTableEntry& table,
                                                         const LanceDatasetHandle& dataset,
                                                         const string& display_uri,
                                                         const ChangeColumnTypeInfo& cast) {
  ValidateAlterColumnTypeTarget(cast.target_type);
  if (!cast.expression ||
      !IsImplicitCastUsingExpression(*cast.expression, cast.GetColumnName(), cast.target_type)) {
    throw NotImplementedException(
        "Lance ALTER COLUMN TYPE only supports implicit USING (i.e., a "
        "simple CAST of the original column)");
  }

  OwnedArrowSchema new_type_schema;
  auto props = LanceStorageClientProperties(context.GetClientProperties());
  ArrowConverter::ToArrowSchema(&new_type_schema.arrow_schema, {cast.target_type},
                                {cast.GetColumnName().GetIdentifierName()}, props);

  auto rc = lance_dataset_alter_columns_cast(dataset.Handle(),
                                             cast.GetColumnName().GetIdentifierName().c_str(),
                                             &new_type_schema.arrow_schema);
  if (rc != 0) {
    ThrowLanceAlterFailure("change column type", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableSetNotNull(ClientContext& context, LanceTableEntry& table,
                                                   const LanceDatasetHandle& dataset,
                                                   const string& display_uri,
                                                   const SetNotNullInfo& nn) {
  auto rc = lance_dataset_alter_columns_set_nullable(
      dataset.Handle(), nn.column_path[0].GetIdentifierName().c_str(), 0);
  if (rc != 0) {
    ThrowLanceAlterFailure("set NOT NULL", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

unique_ptr<CatalogEntry> LanceAlterTableDropNotNull(ClientContext& context, LanceTableEntry& table,
                                                    const LanceDatasetHandle& dataset,
                                                    const string& display_uri,
                                                    const DropNotNullInfo& nn) {
  auto rc = lance_dataset_alter_columns_set_nullable(
      dataset.Handle(), nn.column_path[0].GetIdentifierName().c_str(), 1);
  if (rc != 0) {
    ThrowLanceAlterFailure("drop NOT NULL", display_uri);
  }
  return ReloadLanceTableEntryAfterAlter(context, table);
}

}

unique_ptr<CatalogEntry> LanceTableEntry::AlterEntry(CatalogTransaction transaction,
                                                     AlterInfo& info) {
  if (!transaction.context) {
    throw InternalException("LanceTableEntry::AlterEntry missing client context");
  }
  return AlterEntry(*transaction.context, info);
}

namespace {

bool LanceAlterTableNeedsMemWalDetach(const AlterTableInfo& alter) {
  switch (alter.alter_table_type) {
    case AlterTableType::ADD_COLUMN:
    case AlterTableType::REMOVE_COLUMN:
    case AlterTableType::RENAME_COLUMN:
    case AlterTableType::ALTER_COLUMN_TYPE:
    case AlterTableType::SET_NOT_NULL:
    case AlterTableType::DROP_NOT_NULL:
      return true;
    default:
      return false;
  }
}

bool LanceAlterTableSkipsMemWalDetach(LanceTableEntry& table, const AlterTableInfo& alter,
                                      bool mem_wal_enabled, const string& display_uri) {
  if (alter.alter_table_type != AlterTableType::ADD_COLUMN) {
    return false;
  }
  const auto& add = alter.Cast<AddColumnInfo>();
  if (!table.ColumnExists(add.new_column.Name())) {
    return false;
  }
  if (mem_wal_enabled && add.new_column.HasDefaultValue()) {
    throw IOException("Failed to add column to Lance dataset: " + display_uri +
                      " (Lance error: Column " + add.new_column.Name().GetIdentifierName() +
                      " already exists in the dataset)");
  }
  return true;
}

unique_ptr<CatalogEntry> ApplyLanceTableAlter(ClientContext& context, LanceTableEntry& table,
                                              LanceDatasetHandle& dataset,
                                              const AlterTableInfo& alter,
                                              const string& display_uri) {
  switch (alter.alter_table_type) {
    case AlterTableType::ADD_COLUMN:
      return LanceAlterTableAddColumn(context, table, dataset, display_uri,
                                      alter.Cast<AddColumnInfo>());
    case AlterTableType::REMOVE_COLUMN:
      return LanceAlterTableRemoveColumn(context, table, dataset, display_uri,
                                         alter.Cast<RemoveColumnInfo>());
    case AlterTableType::RENAME_COLUMN:
      return LanceAlterTableRenameColumn(context, table, dataset, display_uri,
                                         alter.Cast<RenameColumnInfo>());
    case AlterTableType::ALTER_COLUMN_TYPE:
      return LanceAlterTableChangeColumnType(context, table, dataset, display_uri,
                                             alter.Cast<ChangeColumnTypeInfo>());
    case AlterTableType::SET_NOT_NULL:
      return LanceAlterTableSetNotNull(context, table, dataset, display_uri,
                                       alter.Cast<SetNotNullInfo>());
    case AlterTableType::DROP_NOT_NULL:
      return LanceAlterTableDropNotNull(context, table, dataset, display_uri,
                                        alter.Cast<DropNotNullInfo>());
    default:
      throw NotImplementedException("ALTER TABLE operation not supported for Lance tables");
  }
}

void InitializeMemWalAfterAlter(ClientContext& context, LanceTableEntry& table,
                                LanceDatasetHandle& dataset, const CatalogEntry* result) {
  const auto& constraints =
      result != nullptr ? result->Cast<LanceTableEntry>().GetConstraints() : table.GetConstraints();
  LanceInitializeMemWalForNewTable(dataset.Handle(), LancePrimaryKeyColumns(constraints));
  LanceInvalidateDatasetCacheForTable(context, table);
}

void RestoreMemWalAfterFailedAlter(ClientContext& context, LanceTableEntry& table,
                                   LanceDatasetHandle& dataset, const string& display_uri) {
  try {
    LanceInitializeMemWalForNewTable(dataset.Handle(),
                                     LancePrimaryKeyColumns(table.GetConstraints()));
    LanceInvalidateDatasetCacheForTable(context, table);
  } catch (const std::exception& error) {
    DUCKDB_LOG_WARNING(context, "hyleon: failed to restore MemWAL after ALTER TABLE at %s: %s",
                       display_uri, error.what());
  } catch (...) {
    DUCKDB_LOG_WARNING(context, "hyleon: failed to restore MemWAL after ALTER TABLE at %s",
                       display_uri);
  }
}

}

unique_ptr<CatalogEntry> LanceTableEntry::AlterEntry(ClientContext& context, AlterInfo& info) {
  string display_uri;
  LanceDatasetHandle dataset = LanceOpenTableDataset(context, *this, display_uri);

  if (info.type == AlterType::ALTER_TABLE) {
    auto& alter = info.Cast<AlterTableInfo>();
    if (alter.alter_table_type == AlterTableType::ADD_COLUMN) {
      auto& add = info.Cast<AddColumnInfo>();
      if (add.if_column_not_exists && ColumnExists(add.new_column.Name())) {
        return nullptr;
      }
    }
    if (alter.alter_table_type == AlterTableType::REMOVE_COLUMN) {
      auto& drop = info.Cast<RemoveColumnInfo>();
      if (drop.if_column_exists && !ColumnExists(drop.removed_column)) {
        return nullptr;
      }
    }
    const bool mem_wal_enabled = LanceDatasetMemWalEnabled(dataset.Handle());
    const bool skip_mem_wal_detach =
        LanceAlterTableSkipsMemWalDetach(*this, alter, mem_wal_enabled, display_uri);
    const bool needs_mem_wal_detach = LanceAlterTableNeedsMemWalDetach(alter);
    bool mem_wal_detached = false;
    if (needs_mem_wal_detach && !skip_mem_wal_detach && mem_wal_enabled) {
      LanceInvalidateDatasetCacheForTable(context, *this);
      if (lance_dataset_mem_wal_detach(dataset.Handle()) != 0) {
        throw IOException("Failed to detach MemWAL from Lance table: " + display_uri +
                          LanceFormatErrorSuffix());
      }
      mem_wal_detached = true;
    }
    try {
      auto result = ApplyLanceTableAlter(context, *this, dataset, alter, display_uri);
      if (mem_wal_detached) {
        InitializeMemWalAfterAlter(context, *this, dataset, result.get());
      }
      return result;
    } catch (...) {
      if (mem_wal_detached) {
        RestoreMemWalAfterFailedAlter(context, *this, dataset, display_uri);
      }
      throw;
    }
  }

  switch (info.type) {
    case AlterType::SET_COMMENT: {
      auto& comment = info.Cast<SetCommentInfo>();
      LanceUpdateTableComment(dataset.Handle(), display_uri, comment.comment_value);
      return ReloadLanceTableEntryAfterAlter(context, *this);
    }
    case AlterType::SET_COLUMN_COMMENT: {
      auto& comment = info.Cast<SetColumnCommentInfo>();
      LanceUpdateColumnComment(dataset.Handle(), display_uri,
                               comment.column_name.GetIdentifierName(), comment.comment_value);
      return ReloadLanceTableEntryAfterAlter(context, *this);
    }
    default:
      throw NotImplementedException("ALTER is not supported for Lance tables");
  }
}

unique_ptr<CatalogEntry> LanceTableEntry::Copy(ClientContext& context) const {
  (void)context;
  auto create_info = make_uniq<CreateTableInfo>(schema, name);
  create_info->temporary = temporary;
  create_info->internal = internal;
  create_info->comment = comment;
  create_info->tags = tags;
  create_info->columns = columns.Copy();
  for (const auto& c : constraints) {
    create_info->constraints.push_back(c->Copy());
  }
  auto copy = MakeLanceTableEntryLike(*this, *create_info);
  CopyEntryStateTo(*copy);
  return unique_ptr_cast<LanceTableEntry, CatalogEntry>(std::move(copy));
}

TableFunction LanceTableEntry::GetScanFunction(ClientContext& context,
                                               unique_ptr<FunctionData>& bind_data) {
  auto result = make_uniq<LanceScanBindData>();
  result->table_entry = this;
  result->partition_column = partition_column;
  if (!partition_column.empty() && partition_store != nullptr && partition_table_id > 0) {
    auto partitions = partition_store->ListPartitions(partition_table_id);
    auto leaves = PartitionLeavesFromMetadata(partitions);
    auto plan = SelectLancePartitionLeaves(leaves, std::nullopt, std::nullopt);
    string registry_location;
    LanceRegistryCatalog registry;
    if (TryReadLanceRegistryCatalog(context, catalog.GetName().GetIdentifierName(), registry)) {
      registry_location = registry.location;
    }
    result->partition_leaf_paths.reserve(plan.selected.size());
    result->partition_leaves.reserve(plan.selected.size());
    for (const auto& leaf : plan.selected) {
      const auto path = LanceResolveRegistryLocation(registry_location, leaf.location);
      result->partition_leaf_paths.push_back(path);
      LanceScanBindData::PartitionLeaf runtime_leaf;
      runtime_leaf.range = leaf.range;
      runtime_leaf.path = path;
      runtime_leaf.entry = LanceGetOrOpenDatasetEntry(context, path);
      runtime_leaf.dataset = runtime_leaf.entry ? runtime_leaf.entry->Handle() : nullptr;
      if (runtime_leaf.dataset == nullptr) {
        throw IOException("partition leaf dataset is not readable: " + path);
      }
      result->partition_leaves.push_back(std::move(runtime_leaf));
    }
    result->partition_full_scan = plan.full_scan;
    result->partition_selected_count = plan.selected.size();
    result->partition_pruned_count = plan.pruned_count(leaves.size());
  }
  result->file_path = dataset_uri;
  if (!result->partition_leaves.empty()) {
    result->dataset_entry = result->partition_leaves.front().entry;
    result->dataset = result->partition_leaves.front().dataset;
    result->file_path = result->partition_leaves.front().path;
  } else {
    string display_uri;
    if (const auto& cached = CachedDatasetEntry();
        cached && LanceCanUseCachedDatasetHandle(context, *this)) {
      result->dataset_entry = cached;
      display_uri = cached->DisplayUri();
      result->dataset_cache_hit = true;
    } else {
      result->dataset_entry = LanceGetOrOpenDatasetEntryForTable(context, *this, display_uri,
                                                                 &result->dataset_cache_hit);
    }
    result->dataset = result->dataset_entry ? result->dataset_entry->Handle() : nullptr;
    result->file_path = display_uri;
    LanceRequireDataset(result->dataset, result->file_path);
  }

  result->mem_wal_enabled = LanceDatasetMemWalEnabled(result->dataset);
  LanceLoadScanSchema(context, *result);

  auto function = LanceTableScanFunction();
  if (result->mem_wal_enabled) {
    function.sampling_pushdown = false;
  }
  bind_data = std::move(result);
  return function;
}

void RegisterLanceScan(ExtensionLoader& loader) {
  TableFunction internal_scan("__lance_scan", {LogicalType::VARCHAR}, LanceScanFunc, LanceScanBind,
                              LanceScanInitGlobal, LanceScanLocalInit);
  AddLanceKeywordParameter(internal_scan.GetSignature(), "explain_verbose", LogicalType::BOOLEAN);
  ConfigureLanceScanFunction(internal_scan);

  CreateTableFunctionInfo scan_info(std::move(internal_scan));
  scan_info.internal = true;
  loader.RegisterFunction(std::move(scan_info));

  CreateTableFunctionInfo table_scan_info(LanceTableScanFunction());
  table_scan_info.internal = true;
  loader.RegisterFunction(std::move(table_scan_info));

  TableFunction internal_namespace_scan(
      "__lance_namespace_scan", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
      LanceScanFunc, LanceNamespaceScanBind, LanceScanInitGlobal, LanceScanLocalInit);
  AddLanceKeywordParameter(internal_namespace_scan.GetSignature(), "explain_verbose",
                           LogicalType::BOOLEAN);
  AddLanceKeywordParameter(internal_namespace_scan.GetSignature(), "token", LogicalType::VARCHAR);
  AddLanceKeywordParameter(internal_namespace_scan.GetSignature(), "bearer_token",
                           LogicalType::VARCHAR);
  AddLanceKeywordParameter(internal_namespace_scan.GetSignature(), "api_key", LogicalType::VARCHAR);
  ConfigureLanceScanFunction(internal_namespace_scan);

  CreateTableFunctionInfo internal_info(std::move(internal_namespace_scan));
  internal_info.internal = true;
  internal_info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
  loader.RegisterFunction(std::move(internal_info));

  TableFunction exec_fun = LanceExecFunction();
  CreateTableFunctionInfo exec_info(std::move(exec_fun));
  exec_info.internal = true;
  loader.RegisterFunction(std::move(exec_info));
}

}
