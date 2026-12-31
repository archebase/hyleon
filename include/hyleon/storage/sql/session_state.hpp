#pragma once

#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/storage/object_cache.hpp"

namespace hyleon::storage {

using duckdb::ClientContext;
using duckdb::ClientContextState;
using duckdb::ObjectCacheEntry;
using duckdb::optional_idx;
using duckdb::shared_ptr;
using std::string;

class LanceSharedSessionEntry final : public ObjectCacheEntry {
public:
  LanceSharedSessionEntry();
  LanceSharedSessionEntry(const LanceSharedSessionEntry&) = default;
  LanceSharedSessionEntry& operator=(const LanceSharedSessionEntry&) = default;
  LanceSharedSessionEntry(LanceSharedSessionEntry&&) = default;
  LanceSharedSessionEntry& operator=(LanceSharedSessionEntry&&) = default;
  ~LanceSharedSessionEntry() override;

  static string ObjectType();
  string GetObjectType() override;
  [[nodiscard]] optional_idx GetEstimatedCacheMemory() const override;

  [[nodiscard]] void* Handle() const {
    return session;
  }
  [[nodiscard]] uint64_t Id() const {
    return session_id;
  }

private:
  void* session = nullptr;
  uint64_t session_id = 0;
};

class LanceSessionState final : public ClientContextState {
public:
  explicit LanceSessionState(ClientContext& context);
  LanceSessionState(const LanceSessionState&) = default;
  LanceSessionState& operator=(const LanceSessionState&) = default;
  LanceSessionState(LanceSessionState&&) = default;
  LanceSessionState& operator=(LanceSessionState&&) = default;
  ~LanceSessionState() override;
  void WriteProfilingInformation(std::ostream& ss) override;

  [[nodiscard]] void* Handle() const;

private:
  bool shared_session_cache_hit = false;
  shared_ptr<LanceSharedSessionEntry> shared_session;
};

shared_ptr<LanceSharedSessionEntry> GetOrCreateLanceSharedSessionEntry(
    ClientContext& context, bool* out_cache_hit = nullptr);
shared_ptr<LanceSessionState> GetOrCreateLanceSessionState(ClientContext& context);
void* LanceGetSessionHandle(ClientContext& context);

}
