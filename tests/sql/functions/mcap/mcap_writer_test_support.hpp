#pragma once

#include <string>

#include "duckdb/common/file_system.hpp"
namespace hyleon::sql {}
using namespace hyleon::sql;

namespace hyleon::testing {

unique_ptr<FileHandle> McapOpenForWriteSeam(FileSystem& fs, const std::string& path);

}
