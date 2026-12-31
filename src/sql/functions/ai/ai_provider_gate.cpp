#include "hyleon/sql/functions/ai_provider_gate.hpp"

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

using namespace ::duckdb;

namespace hyleon::sql {

namespace {

constexpr idx_t kMaxGateRegistrySize = 64;

constexpr idx_t kGateFastSlots = 256;

constexpr std::chrono::milliseconds kGatePollInterval{50};

struct GateEntry {
  string provider;
  std::shared_ptr<AIProviderGate> gate;
};

struct FastEntry {
  std::atomic<std::shared_ptr<GateEntry>> entry{nullptr};
};

struct GateRegistryState {
  std::mutex lock;
  std::array<std::shared_ptr<GateEntry>, kMaxGateRegistrySize> entries;
  std::array<FastEntry, kGateFastSlots> fast{};
};

GateRegistryState& GateRegistry() {
  static GateRegistryState state;
  return state;
}

idx_t FastSlotOf(const string& provider) {
  uint64_t hash = 1469598103934665603ULL;
  for (const char character : provider) {
    hash ^= static_cast<uint64_t>(static_cast<unsigned char>(character));
    hash *= 1099511628211ULL;
  }
  return static_cast<idx_t>(hash % kGateFastSlots);
}

}

std::shared_ptr<AIProviderGate> AIProviderGate::For(const string& provider) {
  auto& state = GateRegistry();
  const auto slot = FastSlotOf(provider);
  const auto published = state.fast.at(slot).entry.load(std::memory_order_acquire);
  if (published != nullptr && published->provider == provider) {
    return published->gate;
  }
  std::lock_guard<std::mutex> const guard(state.lock);
  for (const auto& entry : state.entries) {
    if (entry && entry->provider == provider) {
      state.fast.at(slot).entry.store(entry, std::memory_order_release);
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
  state.fast.at(slot).entry.store(*target, std::memory_order_release);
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
        guard, std::min<std::chrono::steady_clock::duration>(kGatePollInterval, deadline - now));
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
