#pragma once

#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "hyleon/sql/functions/ai.hpp"

#include <cstdint>
#include <mutex>

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::ClientContextState;
using duckdb::shared_ptr;

class AIProviderConfigCache final : public ClientContextState {
public:
  AIProviderConfigCache() = default;
  AIProviderConfigCache(const AIProviderConfigCache&) = delete;
  AIProviderConfigCache& operator=(const AIProviderConfigCache&) = delete;
  AIProviderConfigCache(AIProviderConfigCache&&) = delete;
  AIProviderConfigCache& operator=(AIProviderConfigCache&&) = delete;
  ~AIProviderConfigCache() override = default;

  shared_ptr<const AIProviderConfig> Get(bool& out_hit) const;

  void Store(const shared_ptr<const AIProviderConfig>& resolved);

  void Invalidate();

  uint64_t Resolutions() const;

private:
  mutable std::mutex lock;
  shared_ptr<const AIProviderConfig> config;
  uint64_t resolutions = 0;
};

AIProviderConfigCache& GetAIProviderConfigCache(ClientContext& context);

}
