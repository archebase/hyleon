#pragma once

#include "duckdb/function/function.hpp"

#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;

namespace duckdb::hyleon::storage::lance::transaction {

void LanceWritePruneReplacedVersions(FunctionData& bind_data);

void LanceWriteUnregisterReplacedTable(FunctionData& bind_data, RegistrationPath path);

void LanceWriteCreatedTable(FunctionData& bind_data, RegistrationPath path,
                            string registry_location, bool replaces_row);

void LanceDropReplacedVersionsAfterWrite(ClientContext& context, const string& dataset_path,
                                         const vector<string>& option_keys,
                                         const vector<string>& option_values);

}
