#include "blob_loader.hpp"
#include <cstdint>

#include "duckdb/common/types/string_type.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"

using namespace ::duckdb;

namespace hyleon::extension {
namespace {

void BlobLengthScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  UnaryExecutor::Execute<string_t, int64_t>(args.data[0], result, args.size(), [](string_t value) {
    return static_cast<int64_t>(value.GetSize());
  });
}

unique_ptr<BaseStatistics> BlobLengthPropagateStats([[maybe_unused]] ClientContext& context,
                                                    FunctionStatisticsInput& input) {
  auto& child_stats = input.child_stats;
  if (!StringStats::HasMaxStringLength(child_stats[0])) {
    return nullptr;
  }
  int64_t min_length = 0;
  const auto min_string_length = StringStats::MinStringLength(child_stats[0]);
  if (min_string_length.IsValid()) {
    min_length = static_cast<int64_t>(min_string_length.GetIndex());
  }
  const auto max_length = static_cast<int64_t>(StringStats::MaxStringLength(child_stats[0]));
  auto result = NumericStats::CreateEmpty(input.expr.GetReturnType());
  NumericStats::SetMin(result, Value::BIGINT(min_length));
  NumericStats::SetMax(result, Value::BIGINT(max_length));
  result.CopyValidity(child_stats[0]);
  return result.ToUnique();
}

ScalarFunction BlobLengthFunction(const Identifier& name) {
  ScalarFunction function(name, {}, LogicalType::BIGINT, BlobLengthScalar, nullptr,
                          BlobLengthPropagateStats);
  function.GetSignature().AddParameter("blob", LogicalType::BLOB);
  function.SetStability(FunctionStability::CONSISTENT);
  return function;
}

}

void RegisterBlob(ExtensionLoader& loader) {
  loader.RegisterFunction(BlobLengthFunction(Identifier("length")));
  loader.RegisterFunction(BlobLengthFunction(Identifier("size")));
}

}
