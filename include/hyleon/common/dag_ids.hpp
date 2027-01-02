#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace hyleon::common {

// DAG identifiers are short, lowercase, and hierarchical:
//   query:    q-<10 base32 chars>   e.g. q-7k3m9x2a4c (12 chars)
//   plan:     <query-id>-p          e.g. q-7k3m9x2a4c-p (14 chars)
//   stage:    <query-id>-s<N>       e.g. q-7k3m9x2a4c-s1 (15 chars)
//   task:     <stage-id>-t<N>       e.g. q-7k3m9x2a4c-s1-t1 (18 chars)
//   exchange: <query-id>-x<N>       e.g. q-7k3m9x2a4c-x1 (15 chars)
//
// The query ID is the search key: it is a literal prefix of the plan, stage,
// task, and exchange IDs, so grep/SQL prefix search finds every related ID.
inline constexpr std::size_t kQueryIdLength = 12;

std::string GenerateQueryId();
std::string PlanIdForQuery(std::string_view query_id);
std::string StageIdForQuery(std::string_view query_id, uint32_t stage_no);
std::string TaskIdForStage(std::string_view stage_id, uint32_t task_no);
std::string ExchangeIdForQuery(std::string_view query_id, uint32_t exchange_no);

// Extract the query ID prefix from a plan/stage/task/exchange ID.
std::string QueryIdFromId(std::string_view id);
std::string QueryIdFromPlanId(std::string_view plan_id);
bool IsQueryId(std::string_view id);

}  // namespace hyleon::common
