#include "duckdb.hpp"

#include "detail/internal_function.hpp"
#include "duckdb/hyleon/storage/lance/dataset/partition_scan.hpp"
#include "hyleon/common/detail/internal_catalog.hpp"
#include "hyleon/common/detail/internal_names.hpp"
#include "hyleon/common/failure/exception_classify.hpp"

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
#include <string>
#include <utility>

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
using namespace ::hyleon::common::failure;

namespace hyleon::testing {
void LanceScanNonStandardExecAbandon(std::string& abandon_reason);
}

namespace duckdb::hyleon::operators::lance {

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

void RegisterLanceScan(ExtensionLoader& loader) {
  TableFunction internal_scan(kLanceScanFunctionName, {LogicalType::VARCHAR}, LanceScanFunc,
                              LanceScanBind, LanceScanInitGlobal, LanceScanLocalInit);
  AddLanceKeywordParameter(internal_scan.GetSignature(), "explain_verbose", LogicalType::BOOLEAN);
  ConfigureLanceScanFunction(internal_scan);

  auto& db = loader.GetDatabaseInstance();
  auto& manager = DatabaseManager::Get(db);
  const auto internal_catalog = LanceInternalCatalogName(db);
  const bool scan_catalog_exists = manager.GetDatabase(Identifier(internal_catalog)) != nullptr;
  ::hyleon::common::detail::EnsureHiddenCatalog(db, internal_catalog);
  ::hyleon::common::detail::EnsureHiddenCatalog(db, ::hyleon::common::detail::kHelperCatalogName);
  if (scan_catalog_exists) {
    return;
  }
  auto database = manager.GetDatabase(Identifier(internal_catalog));
  if (!database) {
    throw InternalException("could not attach internal Lance catalog");
  }
  auto& catalog = database->GetCatalog();
  auto transaction = CatalogTransaction::GetSystemTransaction(db);
  CreateTableFunctionInfo scan_info(std::move(internal_scan));
  scan_info.internal = false;
  scan_info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
  scan_info.SetQualifiedName(QualifiedName(Identifier(internal_catalog),
                                           Identifier(kLanceInternalSchemaName),
                                           Identifier(kLanceScanFunctionName)));
  catalog.CreateFunction(transaction, scan_info);
}

}  // namespace duckdb::hyleon::operators::lance

namespace hyleon::testing {

void LanceScanNonStandardExecAbandon(std::string& abandon_reason) {
  abandon_reason = "the exec plan failed with a non-standard exception";
  ::hyleon::common::failure::HyleonRethrowFatalAsFatal(::duckdb::ExceptionType::INTERNAL,
                                                       abandon_reason);
}

}
