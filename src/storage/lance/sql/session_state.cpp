#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"

#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "hyleon/common/text/bool_text.hpp"

#include <atomic>
#include <cstdint>
#include <ostream>
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::sql {

static constexpr const char* kLanceSessionStateKey = "lance_session_state";
static constexpr const char* kLanceSharedSessionCacheKey = "lance.shared_session.v1";

namespace {

std::atomic<uint64_t>& LanceSharedSessionIdGenerator() {
  static std::atomic<uint64_t> generator{1};
  return generator;
}

}

LanceSharedSessionEntry::LanceSharedSessionEntry()
    : session(lance_create_session(0, 0)),
      session_id(LanceSharedSessionIdGenerator().fetch_add(1)) {
  if (session == nullptr) {
    throw IOException("Failed to create Lance session" + LanceFormatErrorSuffix());
  }
}

LanceSharedSessionEntry::~LanceSharedSessionEntry() {
  if (session != nullptr) {
    lance_close_session(session);
    session = nullptr;
  }
}

string LanceSharedSessionEntry::ObjectType() {
  return "lance_shared_session";
}

string LanceSharedSessionEntry::GetObjectType() {
  return ObjectType();
}

optional_idx LanceSharedSessionEntry::GetEstimatedCacheMemory() const {
  return optional_idx{};
}

shared_ptr<LanceSharedSessionEntry> GetOrCreateLanceSharedSessionEntry(ClientContext& context,
                                                                       bool* out_cache_hit) {
  auto& cache = ObjectCache::GetObjectCache(context);
  auto existing = cache.Get<LanceSharedSessionEntry>(kLanceSharedSessionCacheKey);
  if (out_cache_hit != nullptr) {
    *out_cache_hit = existing != nullptr;
  }
  auto entry =
      existing ? existing : cache.GetOrCreate<LanceSharedSessionEntry>(kLanceSharedSessionCacheKey);
  if (!entry || (entry->Handle() == nullptr)) {
    throw IOException("Failed to access shared Lance session");
  }
  return entry;
}

LanceSessionState::LanceSessionState(ClientContext& context)
    : shared_session(GetOrCreateLanceSharedSessionEntry(context, &shared_session_cache_hit)) {}

LanceSessionState::~LanceSessionState() = default;

void* LanceSessionState::Handle() const {
  return shared_session ? shared_session->Handle() : nullptr;
}

void LanceSessionState::WriteProfilingInformation(std::ostream& ss) {
  LanceSessionStats stats{};

  auto* session = Handle();
  if ((session != nullptr) && lance_session_get_stats(session, &stats) == 0) {
    ss << "Lance Session Cache: scope=database_shared shared_session_id=" << shared_session->Id()
       << " object_cache_hit=" << ::hyleon::common::text::BoolText(shared_session_cache_hit)
       << " approx_num_items=" << stats.approx_num_items << " size_bytes=" << stats.size_bytes
       << "\n";
    return;
  }

  ss << "Lance Session Cache: scope=database_shared shared_session_id="
     << (shared_session ? shared_session->Id() : 0)
     << " object_cache_hit=" << ::hyleon::common::text::BoolText(shared_session_cache_hit)
     << " unavailable\n";
}

shared_ptr<LanceSessionState> GetOrCreateLanceSessionState(ClientContext& context) {
  return context.registered_state->GetOrCreate<LanceSessionState>(kLanceSessionStateKey, context);
}

void* LanceGetSessionHandle(ClientContext& context) {
  auto state = GetOrCreateLanceSessionState(context);
  if (!state || (state->Handle() == nullptr)) {
    throw IOException("Failed to access Lance session state");
  }
  return state->Handle();
}

}
