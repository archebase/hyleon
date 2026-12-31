#include "hyleon/sql/functions/ai_provider_config_cache.hpp"
#include <cstdint>
#include <mutex>

#include "duckdb/main/client_context.hpp"
#include "sql/functions/ai/ai_internal.hpp"

using namespace ::duckdb;

namespace hyleon::sql {

namespace {

constexpr const char* kAiProviderConfigCacheKey = "ai_provider_config_cache";

}

shared_ptr<const AIProviderConfig> AIProviderConfigCache::Get(bool& out_hit) const {
  std::lock_guard<std::mutex> const guard(lock);
  out_hit = config != nullptr;
  return config;
}

void AIProviderConfigCache::Store(const shared_ptr<const AIProviderConfig>& resolved) {
  std::lock_guard<std::mutex> const guard(lock);
  config = resolved;
  resolutions++;
}

void AIProviderConfigCache::Invalidate() {
  std::lock_guard<std::mutex> const guard(lock);
  config = nullptr;
}

uint64_t AIProviderConfigCache::Resolutions() const {
  std::lock_guard<std::mutex> const guard(lock);
  return resolutions;
}

AIProviderConfigCache& GetAIProviderConfigCache(duckdb::ClientContext& context) {
  return *context.registered_state->GetOrCreate<AIProviderConfigCache>(kAiProviderConfigCacheKey);
}

}
