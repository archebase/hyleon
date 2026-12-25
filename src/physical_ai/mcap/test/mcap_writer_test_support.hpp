#pragma once

#include <string>

#include "duckdb/common/file_system.hpp"

namespace duckdb::physical_ai::hyleon_testing {

unique_ptr<FileHandle> McapOpenForWriteSeam(FileSystem& fs, const std::string& path);

}
