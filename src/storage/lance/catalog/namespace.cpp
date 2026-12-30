#include "catalog_helpers.hpp"
#include "catalog_state.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/copy_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_generator.hpp"
#include "duckdb/catalog/default/default_schemas.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/enums/access_mode.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/exception_format_value.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/operator/persistent/physical_batch_copy_to_file.hpp"
#include "duckdb/execution/operator/persistent/physical_copy_to_file.hpp"
#include "duckdb/execution/operator/scan/physical_empty_result.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/hyleon/auth/access_control.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/index/column_stats.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/sql/location_relative.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/delete.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge.hpp"
#include "duckdb/hyleon/storage/lance/transaction/pending_transaction_entries.hpp"
#include "duckdb/hyleon/storage/lance/transaction/update.hpp"
#include "duckdb/hyleon/storage/lance/transaction/write.hpp"
#include "duckdb/hyleon/storage/lance/transaction/writer_sink.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/common/text/whitespace.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "detail/namespace_create_seam.hpp"

using namespace duckdb::hyleon::storage::lance::catalog;
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance::index;
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance::transaction;
using namespace duckdb::hyleon::auth;
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::catalog {

transaction_t TransactionId(const Transaction& transaction) {
  return transaction.Cast<DuckTransaction>().GetTransactionId();
}

transaction_t TransactionId(ClientContext& context, Catalog& catalog) {
  return TransactionId(Transaction::Get(context, catalog));
}

string FindLanceNamespaceOption(const AttachInfo& info, std::string_view name) {
  for (const auto& kv : info.options) {
    if (::hyleon::common::text::EqualFold(kv.first, name) && !kv.second.IsNull()) {
      return kv.second.DefaultCastAs(LogicalType::VARCHAR).GetValue<string>();
    }
  }
  return "";
}

string LanceNamespaceHeaders(const AttachInfo& info) {
  string headers_tsv;
  for (auto& part : StringUtil::Split(FindLanceNamespaceOption(info, "header"), ';')) {
    part = ::hyleon::common::text::TrimSpaceCopy(part);
    auto eq_pos = part.find('=');
    if (eq_pos == string::npos || eq_pos == 0) {
      continue;
    }
    if (!headers_tsv.empty()) {
      headers_tsv += "\n";
    }
    headers_tsv += part.substr(0, eq_pos);
    headers_tsv += "\t";
    headers_tsv += part.substr(eq_pos + 1);
  }
  return headers_tsv;
}

string RestTablePrefix(const string& namespace_id, const string& delimiter) {
  if (namespace_id.empty()) {
    return "";
  }
  return namespace_id + (delimiter.empty() ? "$" : delimiter);
}

string RestTablePrefixedId(const string& prefix, const string& leaf_id) {
  if (prefix.empty() || StringUtil::StartsWith(leaf_id, prefix)) {
    return "";
  }
  return prefix + leaf_id;
}

LanceNamespaceTarget ResolveRestNamespaceTarget(ClientContext& context,
                                                const LanceRestNamespaceConfig& ns) {
  return ResolveLanceNamespaceTarget(context, ns.endpoint_options);
}

LanceRestTableId ResolveRestTableId(ClientContext& context, const LanceRestNamespaceConfig& ns,
                                    const LanceNamespaceTarget& target, const string& leaf_id) {
  auto prefixed_id =
      RestTablePrefixedId(RestTablePrefix(ns.namespace_id, ns.endpoint_options.delimiter), leaf_id);

  vector<string> discovered;
  string list_error;
  if (!TryLanceNamespaceListTables(context, target, ns.namespace_id, discovered, list_error)) {
    throw IOException("Failed to list tables from Lance namespace: " + LanceErrorText(list_error));
  }

  LanceRestTableId result;
  result.table_id = prefixed_id.empty() ? leaf_id : prefixed_id;
  for (auto& table : discovered) {
    if (!prefixed_id.empty() && ::hyleon::common::text::EqualFold(table, prefixed_id)) {
      result.table_id = prefixed_id;
      result.exists = true;
      break;
    }
    if (::hyleon::common::text::EqualFold(table, leaf_id)) {
      result.table_id = leaf_id;
      result.exists = true;
      break;
    }
  }
  return result;
}

LanceRestNamespaceCreateOutcome CreateRestNamespaceTable(
    const LanceRestNamespaceConfig& ns, const string& leaf_id, string table_id,
    const std::function<bool(const string&, LanceNamespaceTableDescription&)>& try_create) {
  LanceNamespaceTableDescription description;
  if (!try_create(table_id, description)) {
    auto prefixed_id = RestTablePrefixedId(
        RestTablePrefix(ns.namespace_id, ns.endpoint_options.delimiter), leaf_id);
    if (prefixed_id.empty() || table_id != prefixed_id) {
      ThrowLanceNamespaceCreateTable(description);
    }
    description = {};
    if (!try_create(leaf_id, description)) {
      ThrowLanceNamespaceCreateTable(description);
    }
    table_id = leaf_id;
  }
  if (description.location.empty()) {
    ThrowLanceNamespaceCreateTable(description);
  }
  return LanceRestNamespaceCreateOutcome{std::move(table_id), std::move(description)};
}

vector<string> ListDirectoryNamespaceTables(const LanceDirectoryNamespaceConfig& ns) {
  LanceStorageOptionPointers option_pointers(ns.option_keys, ns.option_values);

  const auto* ptr = lance_dir_namespace_list_tables(
      ns.root.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count());
  if (ptr == nullptr) {
    throw IOException("Failed to list tables from Lance directory namespace: " + ns.root +
                      LanceFormatErrorSuffix());
  }
  return LanceSplitFfiLines(ptr);
}

vector<string> ListRestNamespaceTables(const string& endpoint, const string& namespace_id,
                                       const string& bearer_token, const string& api_key,
                                       const string& delimiter, const string& headers_tsv) {
  LanceNamespaceAuthPointers const auth_pointers(bearer_token, api_key, delimiter, headers_tsv);

  const auto* ptr = lance_namespace_list_tables(
      endpoint.c_str(), namespace_id.c_str(), auth_pointers.BearerToken(), auth_pointers.ApiKey(),
      auth_pointers.Delimiter(), auth_pointers.HeadersTsv());
  if (ptr == nullptr) {
    throw IOException("Failed to list tables from Lance namespace: " +
                      ::hyleon::common::text::JoinUrlPath(endpoint, namespace_id) +
                      LanceFormatErrorSuffix());
  }
  return LanceSplitFfiLines(ptr);
}

bool DirectoryNamespaceTableExists(const LanceDirectoryNamespaceConfig& ns,
                                   const string& table_name) {
  auto tables = ListDirectoryNamespaceTables(ns);
  return std::ranges::any_of(tables, [&table_name](const std::string& table) {
    return ::hyleon::common::text::EqualFold(table, table_name);
  });
}

LanceDatasetPresence DirectoryNamespaceDatasetPresence(optional_ptr<ClientContext> context,
                                                       const LanceDirectoryNamespaceConfig& ns,
                                                       const string& table_name,
                                                       string& out_error) {
  string dataset_uri;
  auto dataset = context
                     ? LanceOpenDatasetInDirNamespace(*context, ns.root, table_name, ns.option_keys,
                                                      ns.option_values, dataset_uri)
                     : LanceOpenDatasetInDirNamespaceWithoutSession(
                           ns.root, table_name, ns.option_keys, ns.option_values, dataset_uri);
  if (dataset) {
    return LanceDatasetPresence::READABLE;
  }
  const auto error = LanceConsumeLastError();
  out_error = LanceErrorText(error);
  if (error.code == LANCE_ERROR_DATASET_NOT_FOUND) {
    return LanceDatasetPresence::MISSING;
  }
  return LanceDatasetPresence::UNREADABLE;
}

void DropDirectoryNamespaceTable(const LanceDirectoryNamespaceConfig& ns,
                                 const string& table_name) {
  LanceStorageOptionPointers option_pointers(ns.option_keys, ns.option_values);

  auto rc =
      lance_dir_namespace_drop_table(ns.root.c_str(), table_name.c_str(), option_pointers.Keys(),
                                     option_pointers.Values(), option_pointers.Count());
  if (rc != 0) {
    throw IOException(
        "Failed to drop Lance dataset: " +
        duckdb::hyleon::storage::JoinStoragePath(ns.root, LanceDatasetDirectoryName(table_name)) +
        LanceFormatErrorSuffix());
  }
}

bool LanceReplacementReusesDataset(ClientContext& context, const string& path) {
  return !LanceStorageLocationMarkedForDeletion(context, path) &&
         LanceRegistryDatasetReadable(context, path);
}

void RemoveDirectoryNamespaceTable(ClientContext& context, const LanceDirectoryNamespaceConfig& ns,
                                   const LanceNamespaceTableDataset& dataset) {
  LanceInvalidateColumnStatsForPath(dataset.dataset_path);
  if (!::hyleon::common::text::UriHasScheme(dataset.dataset_path)) {
    RemoveLanceDatasetAt(context, dataset.dataset_path);
    return;
  }
  DropDirectoryNamespaceTable(ns, dataset.table_name);
}

}  // namespace duckdb::hyleon::storage::lance::catalog

namespace duckdb::hyleon::storage::lance::catalog::detail {

LanceRestNamespaceCreatedTable LanceCreateRestNamespaceTableSeam(
    const LanceRestNamespaceCreateInput& input,
    const std::function<bool(const string&, LanceNamespaceTableDescription&)>& create) {
  LanceRestNamespaceConfig ns;
  ns.namespace_id = input.namespace_id;
  ns.endpoint_options.delimiter = input.delimiter;
  auto created = CreateRestNamespaceTable(ns, input.leaf_id, input.table_id, create);
  LanceRestNamespaceCreatedTable result;
  result.table_id = std::move(created.table_id);
  result.location = std::move(created.description.location);
  result.option_keys = std::move(created.description.option_keys);
  result.option_values = std::move(created.description.option_values);
  return result;
}
}  // namespace duckdb::hyleon::storage::lance::catalog::detail
