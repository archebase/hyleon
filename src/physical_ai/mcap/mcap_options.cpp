#include "mcap_options.hpp"
#include <cstdint>

#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "mcap_chunk_cache.hpp"
#include "session_option.hpp"

namespace duckdb::physical_ai {

void RegisterMcapOptions(DatabaseInstance& instance) {
  auto& config = DBConfig::GetConfig(instance);
  RegisterSessionOptions(config, MCAP_OPTIONS());
}

uint64_t GetMcapChunkCacheBytes(ClientContext& context) {
  return ReadOptionCount(context, MCAP_OPTIONS(), MCAP_OPTION_CHUNK_CACHE_BYTES);
}

void ConfigureChunkCache(ClientContext& context) {
  ChunkCache::Get().SetLimit(GetMcapChunkCacheBytes(context));
}

}
