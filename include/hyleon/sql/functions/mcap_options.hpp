#pragma once

#include <array>

#include "duckdb/common/common.hpp"
#include "hyleon/extension/session_option.hpp"
#include "hyleon/sql/functions/mcap_chunk_cache.hpp"

namespace duckdb {
class ClientContext;
class DatabaseInstance;
}

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::DatabaseInstance;
using duckdb::LogicalTypeId;
using duckdb::Value;
using hyleon::extension::SessionOptionSpec;

constexpr const char* kMcapOptionChunkCacheBytes = "mcap_chunk_cache_bytes";

inline const std::array<SessionOptionSpec, 1>& MCAP_OPTIONS() {
  static const std::array<SessionOptionSpec, 1> spec = {{
      {kMcapOptionChunkCacheBytes, LogicalTypeId::UBIGINT,
       "Most bytes the mcap chunk cache may hold; zero settles on its default budget",
       Value::UBIGINT(0), 0, ChunkCache::kMaxBytes},
  }};
  return spec;
}

void RegisterMcapOptions(DatabaseInstance& instance);

uint64_t GetMcapChunkCacheBytes(ClientContext& context);

void ConfigureChunkCache(ClientContext& context);

}
