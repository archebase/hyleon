#pragma once

#include <string>

#include "duckdb/common/file_system.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;

namespace hyleon::testing {

unique_ptr<FileHandle> McapOpenForWriteSeam(FileSystem& fs, const std::string& path);

}
