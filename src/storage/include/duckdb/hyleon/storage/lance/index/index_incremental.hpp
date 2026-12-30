#pragma once

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "hyleon/metadata/metadata_store.hpp"

#include <string>
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::index {

struct LanceIndexPlanInfo final : public TableFunctionInfo {
  explicit LanceIndexPlanInfo(unique_ptr<SelectStatement> query_p)
      : fragment_query(std::move(query_p)) {}
  unique_ptr<SelectStatement> fragment_query;
};

struct LanceIndexStatementOptions {
  string mode = "create";
  bool replace = false;
  bool train = true;
  string index_uuid;
  string transaction_properties;
  string options_json;
  string params_json;
};

void LanceBuildIndexStatementOptions(const case_insensitive_map_t<Value>& options,
                                     const string& index_type, LanceIndexStatementOptions& out);

string NormalizeLanceIndexType(const string& index_type);

string LanceIndexMissingMessage(const string& index_name);

string LanceIndexExistsMessage(const string& index_name);

[[noreturn]] void ThrowLanceIndexMissing(const string& index_name);

[[noreturn]] void ThrowLanceIndexExists(const string& index_name);

TableFunction LanceIndexCreatePlanTableFunction();

void LanceSyncTableIndexMetadataRow(ClientContext& context,
                                    const ::hyleon::metadata::TableInfo& table, void* dataset);
void LanceSyncTableIndexMetadata(ClientContext& context, const LanceTableEntry& table,
                                 const string& display_uri, void* dataset);
void LanceSyncIndexMetadataAfterCommit(ClientContext& context, const string& location,
                                       const vector<string>& option_keys,
                                       const vector<string>& option_values);

}
