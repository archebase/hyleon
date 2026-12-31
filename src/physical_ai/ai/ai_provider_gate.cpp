#include "ai_provider_gate.hpp"

#include "duckdb/main/client_context.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

namespace duckdb {

namespace {

constexpr idx_t MAX_GATE_REGISTRY_SIZE = 64;

constexpr idx_t GATE_FAST_SLOTS = 256;

constexpr std::chrono::milliseconds GATE_POLL_INTERVAL{50};

struct GateEntry {
  string provider;
  std::shared_ptr<AIProviderGate> gate;
};

// libc++ does not provide the C++20 atomic<shared_ptr> specialization yet, so
// keep the same interface with a mutex-protected shared_ptr where the
// specialization is missing.
class FastEntry {
public:
  [[nodiscard]] std::shared_ptr<GateEntry> Load() const {
#if defined(__cpp_lib_atomic_shared_ptr)
    return entry_.load(std::memory_order_acquire);
#else
    std::lock_guard<std::mutex> const guard(lock_);
    return entry_;
#endif
  }

  void Store(std::shared_ptr<GateEntry> entry) {
#if defined(__cpp_lib_atomic_shared_ptr)
    entry_.store(std::move(entry), std::memory_order_release);
#else
    std::lock_guard<std::mutex> const guard(lock_);
    entry_ = std::move(entry);
#endif
  }

private:
#if defined(__cpp_lib_atomic_shared_ptr)
  std::atomic<std::shared_ptr<GateEntry>> entry_{nullptr};
#else
  mutable std::mutex lock_;
  std::shared_ptr<GateEntry> entry_;
#endif
};

struct GateRegistryState {
  std::mutex lock;
  std::array<std::shared_ptr<GateEntry>, MAX_GATE_REGISTRY_SIZE> entries;
  std::array<FastEntry, GATE_FAST_SLOTS> fast{};
#if !defined(__cpp_lib_atomic_shared_ptr)
  std::atomic<uint64_t> epoch{0};
#endif
};

GateRegistryState& GateRegistry() {
  static GateRegistryState state;
  return state;
}

#if !defined(__cpp_lib_atomic_shared_ptr)
struct GateThreadCache {
  uint64_t epoch = 0;
  std::array<std::shared_ptr<GateEntry>, GATE_FAST_SLOTS> entries{};
};

GateThreadCache& CurrentGateThreadCache() {
  thread_local GateThreadCache cache;
  return cache;
}
#endif

void PublishFastEntry(GateRegistryState& state, idx_t slot,
                      const std::shared_ptr<GateEntry>& entry) {
  state.fast.at(slot).Store(entry);
#if !defined(__cpp_lib_atomic_shared_ptr)
  const uint64_t epoch = state.epoch.fetch_add(1, std::memory_order_release) + 1;
  auto& cache = CurrentGateThreadCache();
  cache.entries.fill(nullptr);
  cache.epoch = epoch;
  cache.entries.at(slot) = entry;
#endif
}

idx_t FastSlotOf(const string& provider) {
  uint64_t hash = 1469598103934665603ULL;
  for (const char character : provider) {
    hash ^= static_cast<uint64_t>(static_cast<unsigned char>(character));
    hash *= 1099511628211ULL;
  }
  return static_cast<idx_t>(hash % GATE_FAST_SLOTS);
}

}

std::shared_ptr<AIProviderGate> AIProviderGate::For(const string& provider) {
  auto& state = GateRegistry();
  const auto slot = FastSlotOf(provider);
#if !defined(__cpp_lib_atomic_shared_ptr)
  auto& cache = CurrentGateThreadCache();
  const uint64_t epoch = state.epoch.load(std::memory_order_acquire);
  if (cache.epoch != epoch) {
    cache.entries.fill(nullptr);
    cache.epoch = epoch;
  }
  const auto cached = cache.entries.at(slot);
  if (cached != nullptr && cached->provider == provider) {
    return cached->gate;
  }
#endif
  const auto published = state.fast.at(slot).Load();
  if (published != nullptr && published->provider == provider) {
#if !defined(__cpp_lib_atomic_shared_ptr)
    cache.entries.at(slot) = published;
#endif
    return published->gate;
  }
  std::lock_guard<std::mutex> const guard(state.lock);
  for (const auto& entry : state.entries) {
    if (entry && entry->provider == provider) {
      PublishFastEntry(state, slot, entry);
      return entry->gate;
    }
  }
  auto fresh = std::make_shared<AIProviderGate>();
  std::shared_ptr<GateEntry>* target = nullptr;
  for (auto& entry : state.entries) {
    if (!entry) {
      target = &entry;
      break;
    }
    if (target == nullptr && entry->gate->InFlight() == 0) {
      target = &entry;
    }
  }
  if (target == nullptr) {
    return fresh;
  }
  *target = std::make_shared<GateEntry>(GateEntry{provider, fresh});
  PublishFastEntry(state, slot, *target);
  return fresh;
}

void AIProviderGate::SetLimit(idx_t new_limit) {
  if (limit.load() == new_limit) {
    return;
  }
  {
    std::lock_guard<std::mutex> const guard(limit_lock);
    limit.store(new_limit);
  }
  condition.notify_all();
}

bool AIProviderGate::IsInterrupted(const ClientContext& context) {
  if (context.IsInterrupted()) {
    return true;
  }
  try {
    context.BlockingInterruptCheck();
  } catch (const InterruptException&) {
    return true;
  }
  return false;
}

bool AIProviderGate::Enter(const ClientContext& context,
                           std::chrono::steady_clock::time_point deadline) {
  if (IsInterrupted(context)) {
    throw InterruptException();
  }
  std::unique_lock<std::mutex> guard(lock);
  while (in_flight.load() >= limit.load()) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return false;
    }
    condition.wait_for(
        guard, std::min<std::chrono::steady_clock::duration>(GATE_POLL_INTERVAL, deadline - now));
    if (IsInterrupted(context)) {
      throw InterruptException();
    }
  }
  in_flight.fetch_add(1);
  return true;
}

void AIProviderGate::Leave() {
  D_ASSERT(in_flight.load() > 0);
  in_flight.fetch_sub(1);
  condition.notify_all();
}

idx_t AIProviderGate::InFlight() const {
  return in_flight.load();
}

idx_t AIProviderGate::Limit() const {
  return limit.load();
}

AIProviderSlot::AIProviderSlot(std::shared_ptr<AIProviderGate> gate_p, const ClientContext& context,
                               idx_t attempt_limit, std::chrono::steady_clock::time_point deadline)
    : gate(std::move(gate_p)) {
  if (attempt_limit == 0) {
    return;
  }
  if (gate->Limit() != attempt_limit) {
    gate->SetLimit(attempt_limit);
  }
  entered = gate->Enter(context, deadline);
  timed_out = !entered;
}

AIProviderSlot::~AIProviderSlot() {
  if (entered) {
    gate->Leave();
  }
}

bool IsRetryableHttpStatus(int status) {
  switch (status) {
    case 408:
    case 425:
    case 429:
    case 500:
    case 502:
    case 503:
    case 504:
      return true;
    default:
      return false;
  }
}

}
