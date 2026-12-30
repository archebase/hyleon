#pragma once

#include <cstdint>

namespace duckdb::hyleon::storage::lance::sql {

inline constexpr const char* kLanceOptionWriterCacheEnabled = "lance_writer_cache_enabled";
inline constexpr const char* kLanceOptionWriterCacheMaxEntries = "lance_writer_cache_max_entries";

}
