#include "duckdb.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"

#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/authorization.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/arrow_compat.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/storage/transaction/writer_sink.hpp"

#include <cstdint>
#include <utility>

using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::extension;

namespace hyleon::storage {

LanceFinishOutcome FinishLanceAppend(int32_t rc, void* transaction, const string& dataset_uri,
                                     const string& statement, const string& error_context) {
  if (rc == LANCE_STATUS_EMPTY) {
    return {};
  }
  if (rc != 0) {
    return {nullptr, "Failed to finish Lance " + statement + " transaction for '" + dataset_uri +
                         "'" + LanceFormatErrorSuffix()};
  }
  if (transaction == nullptr) {
    return {nullptr, "Failed to finish Lance " + statement + " transaction for '" + dataset_uri +
                         "': no pending transaction" + error_context};
  }
  return {transaction, string()};
}

void CommitOrRegisterLanceAppend(ClientContext& context, const LanceTableEntry& table,
                                 string dataset_uri, vector<string> option_keys,
                                 vector<string> option_values, const LanceFinishOutcome& outcome,
                                 const string& write_mode) {
  if (outcome.transaction == nullptr) {
    return;
  }
  auto cache_key = LanceBuildDatasetCacheKeyForTable(context, table);
  if (!context.transaction.IsAutoCommit() && table.RegistryTableId() > 0 &&
      table.RegistryStore() != nullptr) {
    PublishLanceExplicitAppend(context, table.catalog, std::move(dataset_uri),
                               std::move(option_keys), std::move(option_values),
                               std::move(cache_key), outcome.transaction, table.RegistryTableId(),
                               table.RegistryStore(), write_mode, table.DisplayUri());
    return;
  }
  RegisterLancePendingAppend(context, table.catalog, std::move(dataset_uri), std::move(option_keys),
                             std::move(option_values), std::move(cache_key), outcome.transaction,
                             table.RegistryTableId(), table.RegistryStore(), write_mode,
                             table.DisplayUri());
}

}  // namespace hyleon::storage
