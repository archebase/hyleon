#include "catch.hpp"
#include "hyleon/dag/plan_renderer.hpp"

#include <string>
#include <utility>
#include <vector>

using namespace hyleon::dag;
using namespace hyleon::dag::v1;

namespace {

ExchangeSpec GatherExchange(const std::string& id) {
  ExchangeSpec spec;
  spec.set_exchange_id(id);
  spec.set_kind(EXCHANGE_KIND_GATHER);
  spec.mutable_partitioning()->set_type(PARTITIONING_UNPARTITIONED);
  spec.set_transport(EXCHANGE_TRANSPORT_ARROW_FLIGHT);
  spec.set_delivery(EXCHANGE_DELIVERY_MATERIALIZE);
  spec.set_barrier(true);
  spec.set_from_stage("stage_1");
  spec.set_to_stage("stage_2");
  return spec;
}

DistributedPlan BuildPlan() {
  DistributedPlan plan;
  plan.set_plan_id("plan-render-test");
  plan.set_plan_kind(PLAN_KIND_ADD_INDEX);
  auto* stage1 = plan.add_stages();
  stage1->set_plan_id(plan.plan_id());
  stage1->set_stage_id("stage_1");
  stage1->set_stage_no(1);
  stage1->set_stage_kind(STAGE_KIND_EXECUTE);
  stage1->set_name("build_index_fragments");
  *stage1->add_outputs() = GatherExchange("ex_0");
  auto* dag1 = stage1->mutable_operator_dag();
  dag1->set_root_operator_id("writer");
  auto* writer = dag1->add_nodes();
  writer->set_id("writer");
  writer->set_name("ExchangeWriter");
  (*writer->mutable_properties()->mutable_fields())["exchange_id"].set_string_value("ex_0");
  auto* build = dag1->add_nodes();
  build->set_id("build");
  build->set_name("LanceIndexBuild");
  (*build->mutable_properties()->mutable_fields())["index"].set_string_value("events_idx");
  auto* edge = dag1->add_edges();
  edge->set_from("writer");
  edge->set_to("build");
  auto* t1 = stage1->add_tasks();
  t1->set_task_id("t1");
  t1->set_operator_name("LanceIndexBuild");
  auto* stage2 = plan.add_stages();
  stage2->set_plan_id(plan.plan_id());
  stage2->set_stage_id("stage_2");
  stage2->set_stage_no(2);
  stage2->set_stage_kind(STAGE_KIND_FINALIZE);
  stage2->set_name("finalize_index");
  stage2->add_depends_on_stage_ids("stage_1");
  *stage2->add_inputs() = GatherExchange("ex_0");
  auto* dag2 = stage2->mutable_operator_dag();
  dag2->set_root_operator_id("finalize");
  auto* finalize = dag2->add_nodes();
  finalize->set_id("finalize");
  finalize->set_name("LanceIndexFinalize");
  auto* edge2 = dag2->add_edges();
  edge2->set_from("finalize");
  edge2->set_to("reader");
  auto* reader = dag2->add_nodes();
  reader->set_id("reader");
  reader->set_name("ExchangeReader");
  auto* t2 = stage2->add_tasks();
  t2->set_task_id("t2");
  t2->set_operator_name("LanceIndexFinalize");
  return plan;
}

}

TEST_CASE("Plan renderer emits stage tree and per-stage operator trees", "[plan_renderer]") {
  const auto plan = BuildPlan();
  const auto rows = RenderDistributedPlan(plan);
  REQUIRE((rows.size() == 3));
  REQUIRE((rows[0].first == "stage_dag"));
  REQUIRE((rows[0].second.find("Stage 2: finalize_index") != std::string::npos));
  REQUIRE((rows[0].second.find("Stage 1: build_index_fragments") != std::string::npos));
  REQUIRE((rows[0].second.find("ex_0 (GATHER") != std::string::npos));
  REQUIRE((rows[1].first == "stage_1_operator_tree"));
  REQUIRE((rows[1].second.find("ExchangeWriter_1") != std::string::npos));
  REQUIRE((rows[1].second.find("LanceIndexBuild_2") != std::string::npos));
  REQUIRE((rows[2].first == "stage_2_operator_tree"));
  REQUIRE((rows[2].second.find("LanceIndexFinalize_1") != std::string::npos));
  REQUIRE((rows[2].second.find("ExchangeReader_2") != std::string::npos));
}

TEST_CASE("Plan renderer handles stages without operator DAG", "[plan_renderer]") {
  DistributedPlan plan;
  auto* stage = plan.add_stages();
  stage->set_stage_no(1);
  stage->set_name("empty");
  auto rows = RenderDistributedPlan(plan);
  REQUIRE((rows.size() == 2));
  REQUIRE((rows[0].second.find("Stage 1: empty, tasks=0") != std::string::npos));
  REQUIRE((rows[1].first == "stage_1_operator_tree"));
}
