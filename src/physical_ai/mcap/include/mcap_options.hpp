#pragma once

#include <array>

#include "duckdb/common/common.hpp"
#include "mcap_chunk_cache.hpp"
#include "session_option.hpp"

namespace duckdb {

class DatabaseInstance;
class ClientContext;

namespace physical_ai {

constexpr const char* MCAP_OPTION_CHUNK_CACHE_BYTES = "mcap_chunk_cache_bytes";

inline const std::array<SessionOptionSpec, 1>& MCAP_OPTIONS() {
  static const std::array<SessionOptionSpec, 1> spec = {{
      {MCAP_OPTION_CHUNK_CACHE_BYTES, LogicalTypeId::UBIGINT,
       "Most bytes the mcap chunk cache may hold; zero settles on its default budget",
       Value::UBIGINT(0), 0, ChunkCache::kMaxBytes},
  }};
  return spec;
}

void RegisterMcapOptions(DatabaseInstance& instance);

uint64_t GetMcapChunkCacheBytes(ClientContext& context);

void ConfigureChunkCache(ClientContext& context);

}
}