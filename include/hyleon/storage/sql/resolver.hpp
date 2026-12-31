#pragma once

#include "duckdb.hpp"

#include <string>

namespace hyleon::storage {
using namespace ::duckdb;

string ResolveLanceDatasetUri(ClientContext& context, const Value& input,
                              const string& function_name);

}
