#pragma once

#include "duckdb/function/function.hpp"

#include "hyleon/storage/sql/lance_metadata_store.hpp"

namespace hyleon::storage {

using duckdb::ClientContext;
using duckdb::FunctionData;
using duckdb::vector;
using std::string;

void LanceWritePruneReplacedVersions(FunctionData& bind_data);

void LanceWriteUnregisterReplacedTable(FunctionData& bind_data, RegistrationPath path);

void LanceWriteCreatedTable(FunctionData& bind_data, RegistrationPath path,
                            string registry_location, bool replaces_row);

void LanceDropReplacedVersionsAfterWrite(ClientContext& context, const string& dataset_path,
                                         const vector<string>& option_keys,
                                         const vector<string>& option_values);

}
