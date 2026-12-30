#include "duckdb/hyleon/functions/mcap/mcap_options.hpp"
#include <cstdint>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;

namespace duckdb::hyleon::functions::mcap {

void RegisterMcapOptions(DatabaseInstance& instance) {
  auto& config = DBConfig::GetConfig(instance);
  RegisterSessionOptions(config, MCAP_OPTIONS());
}

uint64_t GetMcapChunkCacheBytes(ClientContext& context) {
  return ReadOptionCount(context, MCAP_OPTIONS(), kMcapOptionChunkCacheBytes);
}

void ConfigureChunkCache(ClientContext& context) {
  ChunkCache::Get().SetLimit(GetMcapChunkCacheBytes(context));
}

}
