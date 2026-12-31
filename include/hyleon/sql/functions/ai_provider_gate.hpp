#pragma once

#include "duckdb/common/common.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace duckdb {
class ClientContext;
}

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::idx_t;
using std::string;

class AIProviderGate : public std::enable_shared_from_this<AIProviderGate> {
public:
  static std::shared_ptr<AIProviderGate> For(const string& provider);

  void SetLimit(idx_t limit);

  bool Enter(const ClientContext& context, std::chrono::steady_clock::time_point deadline);

  void Leave();

  idx_t InFlight() const;

  idx_t Limit() const;

private:
  static bool IsInterrupted(const ClientContext& context);

  mutable std::mutex lock;
  mutable std::mutex limit_lock;
  std::condition_variable condition;
  std::atomic<idx_t> in_flight{0};
  std::atomic<idx_t> limit{0};
};

class AIProviderSlot {
public:
  AIProviderSlot(std::shared_ptr<AIProviderGate> gate_p, const ClientContext& context,
                 idx_t attempt_limit, std::chrono::steady_clock::time_point deadline);
  ~AIProviderSlot();

  AIProviderSlot(const AIProviderSlot&) = delete;
  AIProviderSlot& operator=(const AIProviderSlot&) = delete;
  AIProviderSlot(AIProviderSlot&&) = delete;
  AIProviderSlot& operator=(AIProviderSlot&&) = delete;

  [[nodiscard]] bool TimedOut() const {
    return timed_out;
  }

private:
  std::shared_ptr<AIProviderGate> gate;
  bool entered = false;
  bool timed_out = false;
};

bool IsRetryableHttpStatus(int status);

}
