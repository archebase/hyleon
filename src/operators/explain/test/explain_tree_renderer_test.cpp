#include "duckdb/hyleon/operators/explain/explain_tree_renderer.hpp"

#include <string>
#include <utility>

#include "catch.hpp"
#include "duckdb/common/render_tree.hpp"
#include "duckdb/common/tree_renderer/base_tree_renderer.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;

namespace {

std::string RenderProfiledScan(const std::string& cardinality) {
  duckdb::InsertionOrderPreservingMap<std::string> extra_text;
  extra_text.insert(duckdb::RenderTreeNode::TIMING, std::string("1.5"));
  extra_text.insert(duckdb::RenderTreeNode::CARDINALITY, cardinality);
  duckdb::ProfilingNode profiling_node;
  auto& metrics = profiling_node.GetOperatorMetrics();
  metrics.name = "SEQ_SCAN";
  metrics.time = 1.5;
  metrics.elements_returned = 1000;
  metrics.SetExtraInfo(std::move(extra_text));
  ::duckdb::hyleon::operators::explain::ExplainTreeRenderer renderer;
  duckdb::StringTreeRenderer sink;
  renderer.Render(profiling_node, sink);
  return sink.str();
}

std::string RenderPlannedScan(const std::string& timing, const std::string& cardinality) {
  duckdb::InsertionOrderPreservingMap<std::string> extra_text;
  extra_text.insert(duckdb::RenderTreeNode::TIMING, timing);
  extra_text.insert(duckdb::RenderTreeNode::CARDINALITY, cardinality);
  duckdb::RenderTree tree(1, 1);
  tree.SetNode(0, 0, duckdb::make_uniq<duckdb::RenderTreeNode>("SEQ_SCAN", std::move(extra_text)));
  ::duckdb::hyleon::operators::explain::ExplainTreeRenderer renderer;
  duckdb::StringTreeRenderer sink;
  renderer.ToStream(tree, sink);
  return sink.str();
}

}

TEST_CASE("a planned cardinality detail is grouped when it is a number",
          "[explain_tree_renderer]") {
  for (const auto& [text, expected] :
       {std::pair{"1234567", "rows=\"1,234,567\""}, std::pair{"1000", "rows=\"1,000\""}}) {
    INFO("cardinality: " << text);
    REQUIRE((RenderPlannedScan("", text).find(expected) != std::string::npos));
  }
}

TEST_CASE("a planned cardinality detail that is not a bare unsigned integer is passed through",
          "[explain_tree_renderer]") {
  REQUIRE((RenderPlannedScan("", "0").find("rows=\"0\"") == std::string::npos));
  for (const char* const cardinality :
       {"abc", "12.5", "-5", " 12", "12 ", "0x10", "1e6", "+5", "18446744073709551616"}) {
    INFO("cardinality: " << cardinality);
    const std::string rendered = RenderPlannedScan("", cardinality);
    INFO("rendered: " << rendered);
    REQUIRE((rendered.find(cardinality) != std::string::npos));
  }
}

TEST_CASE("a planned timing detail is rendered as a duration", "[explain_tree_renderer]") {
  REQUIRE((RenderPlannedScan("1.5", "1000").find("time=1.50s") != std::string::npos));
  REQUIRE((RenderPlannedScan("0.002", "1000").find("time=2.00ms") != std::string::npos));
  REQUIRE((RenderPlannedScan("0.000002", "1000").find("time=2.00us") != std::string::npos));
}

TEST_CASE("a profiled scan groups its rows and renders the operator time it measured",
          "[explain_tree_renderer]") {
  const std::string rendered = RenderProfiledScan("1234567");
  INFO(rendered);
  REQUIRE((rendered.find("SeqScan") != std::string::npos));
  REQUIRE((rendered.find("actual_rows=\"1,000\"") != std::string::npos));
  REQUIRE((rendered.find("time=-") == std::string::npos));
  REQUIRE((rendered.find("time=1.50s") != std::string::npos));
}
