#include "hyleon/common/dag_ids.hpp"

#include <algorithm>
#include <chrono>
#include <random>

namespace hyleon::common {
namespace {

constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
constexpr std::size_t kRandomLength = 10;

std::mt19937_64 MakeGenerator() {
  std::random_device random;
  const auto now = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  std::seed_seq seed{random(), random(), random(), random(),
                     static_cast<uint32_t>(now), static_cast<uint32_t>(now >> 32U)};
  return std::mt19937_64(seed);
}

}

std::string GenerateQueryId() {
  static thread_local std::mt19937_64 generator = MakeGenerator();
  std::uniform_int_distribution<std::size_t> distribution(0, sizeof(kAlphabet) - 2);
  std::string id = "q-";
  id.reserve(kQueryIdLength);
  for (std::size_t i = 0; i < kRandomLength; ++i) {
    id.push_back(kAlphabet[distribution(generator)]);
  }
  return id;
}

std::string PlanIdForQuery(std::string_view query_id) {
  return std::string(query_id) + "-p";
}

std::string StageIdForQuery(std::string_view query_id, uint32_t stage_no) {
  return std::string(query_id) + "-s" + std::to_string(stage_no);
}

std::string TaskIdForStage(std::string_view stage_id, uint32_t task_no) {
  return std::string(stage_id) + "-t" + std::to_string(task_no);
}

std::string ExchangeIdForQuery(std::string_view query_id, uint32_t exchange_no) {
  return std::string(query_id) + "-x" + std::to_string(exchange_no);
}

bool IsQueryId(std::string_view id) {
  if (id.size() != kQueryIdLength || id.substr(0, 2) != "q-") return false;
  for (const char character : id.substr(2)) {
    const auto* end = kAlphabet + sizeof(kAlphabet) - 1;
    if (std::find(kAlphabet, end, character) == end) return false;
  }
  return true;
}

std::string QueryIdFromId(std::string_view id) {
  if (id.size() < kQueryIdLength) return {};
  const std::string_view candidate = id.substr(0, kQueryIdLength);
  if (!IsQueryId(candidate)) return {};
  if (id.size() > kQueryIdLength && id[kQueryIdLength] != '-') return {};
  return std::string(candidate);
}

std::string QueryIdFromPlanId(std::string_view plan_id) {
  if (plan_id.size() <= kQueryIdLength || !plan_id.ends_with("-p")) return {};
  const std::string_view candidate = plan_id.substr(0, kQueryIdLength);
  if (!IsQueryId(candidate)) return {};
  if (plan_id.size() != kQueryIdLength + 2) return {};
  return std::string(candidate);
}

}  // namespace hyleon::common
