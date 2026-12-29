#pragma once

#include <string>
#include <string_view>

#include "duckdb.hpp"

namespace hyleon::pgwire {

bool InstallCatalogCompatibility(duckdb::Connection& connection, std::string_view user,
                                 std::string& error, std::string_view server_version = "16.0");

}
