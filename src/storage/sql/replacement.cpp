#include <utility>
#include "duckdb.hpp"
#include "duckdb/function/replacement_scan.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include "hyleon/storage/sql/dataset_name.hpp"
#include "hyleon/common/detail/internal_catalog.hpp"
#include "hyleon/common/detail/internal_names.hpp"

using namespace hyleon::storage;
using namespace ::duckdb;
namespace hyleon::sql {}
using namespace hyleon::sql;
using namespace hyleon::storage;

namespace hyleon::storage {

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
      QualifiedName(Identifier(::hyleon::common::CatalogName(*context.db)),
                    Identifier(::hyleon::common::kScanSchemaName),
                    Identifier(::hyleon::common::kScanFunctionName)),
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
