#include <utility>
#include "duckdb.hpp"
#include "duckdb/function/replacement_scan.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "hyleon/common/detail/internal_catalog.hpp"
#include "hyleon/common/detail/internal_names.hpp"

using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::operators::lance {}
using namespace duckdb::hyleon::operators::lance;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::storage::lance::sql {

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
      QualifiedName(Identifier(::hyleon::common::detail::CatalogName(*context.db)),
                    Identifier(::hyleon::common::detail::kScanSchemaName),
                    Identifier(::hyleon::common::detail::kScanFunctionName)),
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
