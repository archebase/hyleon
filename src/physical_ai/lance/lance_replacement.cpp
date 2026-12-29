#include <utility>
#include "duckdb.hpp"
#include "duckdb/function/replacement_scan.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include "lance_dataset_name.hpp"
#include "lance_internal_function.hpp"

namespace duckdb {

namespace {

unique_ptr<TableRef> LanceReplacementScan([[maybe_unused]] ClientContext& context,
                                          ReplacementScanInput& input,
                                          [[maybe_unused]] optional_ptr<ReplacementScanData> data) {
  const auto& table_name = input.table_name;
  if (!IsLanceDatasetDirectoryName(table_name)) {
    return nullptr;
  }

  auto table_function = make_uniq<TableFunctionRef>();
  vector<unique_ptr<ParsedExpression>> arguments;
  arguments.push_back(ConstantExpression::FromValue(Value(table_name)));
  auto function_expr = make_uniq<FunctionExpression>(
      QualifiedName(Identifier(LanceInternalCatalogName(*context.db)),
                    Identifier(kLanceInternalSchemaName), Identifier(kLanceScanFunctionName)),
      std::move(arguments));
  table_function->function = std::move(function_expr);
  return table_function;
}

}

void RegisterLanceReplacement(DBConfig& config) {
  auto replacement_scan = ReplacementScan(LanceReplacementScan);
  config.replacement_scans.push_back(std::move(replacement_scan));
}

}
