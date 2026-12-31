#pragma once

#include "duckdb.hpp"

#include <string>

namespace hyleon::storage {

using duckdb::ClientContext;
using duckdb::Value;
using std::string;

string ResolveLanceDatasetUri(ClientContext& context, const Value& input,
                              const string& function_name);

}
