#pragma once

#include "duckdb.hpp"

#include <string>

namespace duckdb::hyleon::storage::lance::sql {

string ResolveLanceDatasetUri(ClientContext& context, const Value& input,
                              const string& function_name);

}
