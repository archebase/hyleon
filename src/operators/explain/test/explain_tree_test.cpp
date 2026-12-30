#include "hyleon/testing/plan_fixture.hpp"

#include <cstddef>
#include <string>
#include <vector>
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
using namespace ::hyleon::testing;

namespace {

struct ExplainedPlan {
  std::string key;
  std::vector<std::string> lines;
};

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string joined;
  for (const auto& line : lines) {
    joined += line;
    joined += "\n";
  }
  return joined;
}

ExplainedPlan ExplainStatement(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  RequireNoError(*result, "explain failed: " + sql);
  REQUIRE((result->ColumnCount() == 2));
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->ColumnName(0).GetIdentifierName() == "explain_key"));
  REQUIRE((result->ColumnName(1).GetIdentifierName() == "explain_value"));
  ExplainedPlan plan;
  plan.key = result->Collection().GetValue(0, 0).GetValue<std::string>();
  const auto text = result->Collection().GetValue(1, 0).GetValue<std::string>();
  std::string line;
  for (const char character : text) {
    if (character == '\n') {
      plan.lines.push_back(line);
      line.clear();
    } else {
      line.push_back(character);
    }
  }
  if (!line.empty()) {
    plan.lines.push_back(line);
  }
  return plan;
}

void RequireLines(const ExplainedPlan& plan, const std::vector<std::string>& expected) {
  INFO("plan:\n" << JoinLines(plan.lines));
  REQUIRE((plan.lines.size() == expected.size()));
  for (std::size_t index = 0; index < expected.size(); index++) {
    INFO("line " << index);
    REQUIRE((plan.lines[index] == expected[index]));
  }
}

TEST_CASE("a binary join renders the build side first and marks both sides", "[explain_tree]") {
  PlanFixture fixture("explain_tree_join");

  const auto plan = ExplainStatement(
      fixture.Db(), "EXPLAIN SELECT count(*) FROM range(10) a(i) JOIN range(3) b(j) ON a.i = b.j");
  REQUIRE((plan.key == "physical_plan"));
  RequireLines(plan, {"UngroupedAggregate_4, Aggregates=count_star(), rows=1",
                      "└── HashJoin_3, INNER JOIN, i = j, rows=10",
                      "    ├── Range_1(build), Function=RANGE, rows=3",
                      "    └── Range_2(probe), Function=RANGE, rows=10"});
}

TEST_CASE("an explicit built-in format bypasses the tree renderer", "[explain_tree]") {
  PlanFixture fixture("explain_tree_text");

  const auto plan = ExplainStatement(fixture.Db(), "EXPLAIN (FORMAT text) SELECT 1");
  const auto rendered = JoinLines(plan.lines);
  INFO("plan:\n" << rendered);
  REQUIRE((plan.key == "physical_plan"));
  REQUIRE((rendered.find("Projection") != std::string::npos));
  REQUIRE((rendered.find("│ Projections: 1 │") != std::string::npos));
  REQUIRE((rendered.find("Dummy Scan") != std::string::npos));
  REQUIRE((rendered.find("rows=") == std::string::npos));
  REQUIRE((rendered.find("├──") == std::string::npos));
  REQUIRE((rendered.find("└──") == std::string::npos));
}

TEST_CASE("EXPLAIN ANALYZE reports the scan wall clock next to the summed operator time",
          "[explain_tree]") {
  PlanFixture fixture("explain_tree_scan_wall");
  auto& db = fixture.Db();
  Execute(db, "COPY (SELECT * FROM '" + LanceTestData("test_data.lance") + "') TO " +
                  fixture.Quoted("scan_wall.lance") + " (FORMAT lance, mode 'overwrite')");
  const auto dataset = fixture.Quoted("scan_wall.lance");

  const auto analyzed = ExplainStatement(db, "EXPLAIN ANALYZE SELECT sum(age) FROM " + dataset);
  const auto rendered = JoinLines(analyzed.lines);
  INFO("plan:\n" << rendered);
  REQUIRE((rendered.find("scan_wall=") != std::string::npos));
  REQUIRE((rendered.find("scan_parallelism=") != std::string::npos));

  const auto without_timing = ExplainStatement(
      db, "EXPLAIN (ANALYZE, FORMAT tree_notiming) SELECT sum(age) FROM " + dataset);
  const auto rendered_without_timing = JoinLines(without_timing.lines);
  INFO("plan without timing:\n" << rendered_without_timing);
  REQUIRE((rendered_without_timing.find("scan_wall=") == std::string::npos));
  REQUIRE((rendered_without_timing.find("scan_parallelism=") == std::string::npos));
  REQUIRE((rendered_without_timing.find("time=") == std::string::npos));
}

}
