#include "catch.hpp"

#include <set>
#include <string>

#include "hyleon/common/dag_ids.hpp"

using namespace hyleon::common;

TEST_CASE("DAG IDs are short and hierarchical", "[dag_ids]") {
  const std::string query = GenerateQueryId();
  REQUIRE((IsQueryId(query)));
  REQUIRE((query.size() == kQueryIdLength));
  REQUIRE((query.size() == 12));
  REQUIRE((query.substr(0, 2) == "q-"));

  const std::string plan = PlanIdForQuery(query);
  REQUIRE((plan == query + "-p"));
  REQUIRE((plan.size() == 14));
  const std::string stage1 = StageIdForQuery(query, 1);
  const std::string stage2 = StageIdForQuery(query, 2);
  REQUIRE((stage1 == query + "-s1"));
  REQUIRE((stage2 == query + "-s2"));
  REQUIRE((stage1.size() == 15));
  const std::string task1 = TaskIdForStage(stage1, 1);
  const std::string task2 = TaskIdForStage(stage1, 2);
  const std::string finalize = TaskIdForStage(stage2, 1);
  REQUIRE((task1 == query + "-s1-t1"));
  REQUIRE((task2 == query + "-s1-t2"));
  REQUIRE((finalize == query + "-s2-t1"));
  REQUIRE((task1.size() == 18));
  const std::string exchange = ExchangeIdForQuery(query, 1);
  REQUIRE((exchange == query + "-x1"));
  REQUIRE((exchange.size() == 15));

  REQUIRE((QueryIdFromPlanId(plan) == query));
  REQUIRE((QueryIdFromPlanId(query + "-p") == query));
  REQUIRE((QueryIdFromId(plan) == query));
  REQUIRE((QueryIdFromId(stage1) == query));
  REQUIRE((QueryIdFromId(task1) == query));
  REQUIRE((QueryIdFromId(exchange) == query));
  REQUIRE((QueryIdFromPlanId(query).empty()));
  REQUIRE((QueryIdFromId("q-short").empty()));
  REQUIRE((!IsQueryId("q-" + std::string(9, 'a'))));
  REQUIRE((!IsQueryId("q-" + std::string(10, '0'))));
}

TEST_CASE("DAG query IDs are generated independently", "[dag_ids]") {
  std::set<std::string> ids;
  for (int i = 0; i < 1000; ++i) {
    const std::string id = GenerateQueryId();
    REQUIRE((IsQueryId(id)));
    ids.insert(id);
  }
  REQUIRE((ids.size() == 1000));
}
