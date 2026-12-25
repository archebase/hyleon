#pragma once

#include <cstdint>

inline constexpr const char* LANCE_OPTION_WRITER_CACHE_ENABLED = "lance_writer_cache_enabled";
inline constexpr const char* LANCE_OPTION_WRITER_CACHE_MAX_ENTRIES =
    "lance_writer_cache_max_entries";

extern "C" int32_t lance_configure_caches(uint8_t writer_enabled, uint64_t writer_max_entries);
