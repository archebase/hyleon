#include "hyleon/sql/functions/mcap_options.hpp"
#include <cstdint>

#include "duckdb/common/exception.hpp"
#include "hyleon/extension/session_option.hpp"
#include "hyleon/sql/functions/mcap_chunk_cache.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
using namespace ::duckdb;
namespace hyleon::extension {}
using namespace hyleon::extension;

namespace hyleon::sql {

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
