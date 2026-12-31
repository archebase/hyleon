#pragma once

#include <string>
#include <vector>

#include "duckdb.hpp"

namespace hyleon::storage {

using duckdb::ClientContext;
using duckdb::vector;
using std::string;

struct LanceStorageOptions {
  vector<string> keys;
  vector<string> values;
};

LanceStorageOptions LanceLocationStorageOptions(ClientContext& context, const string& path,
                                                string& out_open_path);
void NormalizeLanceObjectStoreEndpoint(LanceStorageOptions& options, const string& location);
string LanceLocationSecretType(const string& resolved_location);

}
