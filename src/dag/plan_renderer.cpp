#include "hyleon/dag/plan_renderer.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace hyleon::dag {
namespace {

std::string KindName(v1::ExchangeKind kind) {
  switch (kind) {
    case v1::EXCHANGE_KIND_LOCAL: return "LOCAL";
    case v1::EXCHANGE_KIND_GATHER: return "GATHER";
    case v1::EXCHANGE_KIND_SINGLE: return "SINGLE";
    case v1::EXCHANGE_KIND_BROADCAST: return "BROADCAST";
    case v1::EXCHANGE_KIND_REDISTRIBUTE: return "REDISTRIBUTE";
    default: return "UNSPECIFIED";
  }
}

std::string PartitionName(v1::PartitioningType type) {
  switch (type) {
    case v1::PARTITIONING_UNPARTITIONED: return "UNPARTITIONED";
    case v1::PARTITIONING_FRAGMENT: return "FRAGMENT";
    case v1::PARTITIONING_HASH: return "HASH";
    case v1::PARTITIONING_RANGE: return "RANGE";
    case v1::PARTITIONING_LIST: return "LIST";
    case v1::PARTITIONING_ROUND_ROBIN: return "ROUND_ROBIN";
    case v1::PARTITIONING_DIRECTED: return "DIRECTED";
    default: return "UNSPECIFIED";
  }
}

std::string DeliveryName(v1::ExchangeDelivery delivery) {
  switch (delivery) {
    case v1::EXCHANGE_DELIVERY_STREAM: return "stream";
    case v1::EXCHANGE_DELIVERY_MATERIALIZE: return "materialize";
    default: return "unspecified";
  }
}

std::string TransportName(v1::ExchangeTransport transport) {
  return transport == v1::EXCHANGE_TRANSPORT_ARROW_FLIGHT ? "arrow_flight" : "unspecified";
}

std::string ExchangeShort(const v1::ExchangeSpec& spec) {
  if (spec.kind() == v1::EXCHANGE_KIND_LOCAL) {
    return "FragmentPartition (LOCAL, partitioning=" + PartitionName(spec.partitioning().type()) +
           ")";
  }
  std::ostringstream out;
  out << spec.exchange_id() << " (" << KindName(spec.kind()) << ", partitioning="
      << PartitionName(spec.partitioning().type()) << ", barrier="
      << (spec.barrier() ? "true" : "false") << ", transport=" << TransportName(spec.transport())
      << ")";
  return out.str();
}

const std::vector<std::string>& PropertyOrder() {
  static const std::vector<std::string> keys = {
      "exchange_id", "kind", "partitioning", "transport", "delivery", "barrier", "from_stage",
      "index", "type", "column", "table", "snapshot_version", "phases", "transaction"};
  return keys;
}

std::string OperatorProperties(const v1::OperatorNode& node) {
  std::ostringstream out;
  const auto& fields = node.properties().fields();
  bool first = true;
  for (const auto& key : PropertyOrder()) {
    auto iter = fields.find(key);
    if (iter == fields.end()) continue;
    out << (first ? "" : ", ") << key << "=";
    first = false;
    const auto& value = iter->second;
    if (value.kind_case() == google::protobuf::Value::kStringValue) {
      out << value.string_value();
    } else if (value.kind_case() == google::protobuf::Value::kBoolValue) {
      out << (value.bool_value() ? "true" : "false");
    } else if (value.kind_case() == google::protobuf::Value::kNumberValue) {
      const long long number = static_cast<long long>(value.number_value());
      if (value.number_value() == static_cast<double>(number)) {
        out << number;
      } else {
        out << value.number_value();
      }
    } else {
      out << value.ShortDebugString();
    }
  }
  return out.str();
}

const v1::OperatorNode* FindNode(const v1::OperatorDag& dag, const std::string& id) {
  for (const auto& node : dag.nodes()) {
    if (node.id() == id) return &node;
  }
  return nullptr;
}

std::vector<std::string> ChildIds(const v1::OperatorDag& dag, const std::string& id) {
  std::vector<std::string> children;
  for (const auto& edge : dag.edges()) {
    if (edge.from() == id) children.push_back(edge.to());
  }
  std::sort(children.begin(), children.end());
  return children;
}

void AssignOperatorIds(const v1::OperatorDag& dag, const std::string& id,
                       std::map<std::string, int>& ids, int& next) {
  if (ids.find(id) != ids.end()) return;
  ids[id] = next++;
  for (const auto& child : ChildIds(dag, id)) AssignOperatorIds(dag, child, ids, next);
}

std::string StageLine(const v1::PlanFragment& stage) {
  std::ostringstream out;
  out << "Stage " << stage.stage_no() << ": " << stage.name()
      << ", tasks=" << stage.tasks_size();
  if (stage.inputs_size() > 0) {
    out << ", input=";
    for (int i = 0; i < stage.inputs_size(); ++i) {
      if (i != 0) out << " + ";
      out << ExchangeShort(stage.inputs(i));
    }
  }
  return out.str();
}

void PrintStageTree(const std::vector<const v1::PlanFragment*>& stages,
                    const v1::PlanFragment& stage, const std::string& prefix, bool root,
                    bool last, std::ostringstream& out) {
  if (!root) out << prefix << (last ? "\u2514\u2500\u2500 " : "\u251c\u2500\u2500 ");
  out << StageLine(stage) << "\n";
  std::vector<const v1::PlanFragment*> children;
  for (const auto& dependency : stage.depends_on_stage_ids()) {
    for (const auto* candidate : stages) {
      if (candidate->stage_id() == dependency) children.push_back(candidate);
    }
  }
  const std::string child_prefix = root ? "" : prefix + (last ? "    " : "\u2502   ");
  for (std::size_t i = 0; i < children.size(); ++i) {
    PrintStageTree(stages, *children[i], child_prefix, false, i + 1 == children.size(), out);
  }
}

void PrintOperatorTree(const v1::OperatorDag& dag, const std::map<std::string, int>& ids,
                       const std::string& id, const std::string& prefix, bool root, bool last,
                       std::ostringstream& out) {
  const v1::OperatorNode* node = FindNode(dag, id);
  if (node == nullptr) return;
  if (!root) out << prefix << (last ? "\u2514\u2500\u2500 " : "\u251c\u2500\u2500 ");
  out << node->name() << "_" << ids.at(id);
  const std::string props = OperatorProperties(*node);
  if (!props.empty()) out << ", " << props;
  out << "\n";
  const std::string child_prefix = root ? "" : prefix + (last ? "    " : "\u2502   ");
  const auto children = ChildIds(dag, id);
  for (std::size_t i = 0; i < children.size(); ++i) {
    PrintOperatorTree(dag, ids, children[i], child_prefix, false, i + 1 == children.size(), out);
  }
}

}  // namespace

std::string RenderStageOperatorTree(const v1::PlanFragment& stage) {
  std::ostringstream out;
  out << "Stage " << stage.stage_no() << ": " << stage.name()
      << ", tasks=" << stage.tasks_size() << "\n";
  if (stage.operator_dag().root_operator_id().empty()) return out.str();
  std::map<std::string, int> ids;
  int next = 1;
  AssignOperatorIds(stage.operator_dag(), stage.operator_dag().root_operator_id(), ids, next);
  PrintOperatorTree(stage.operator_dag(), ids, stage.operator_dag().root_operator_id(), "", true,
                    true, out);
  return out.str();
}

std::vector<std::pair<std::string, std::string>> RenderDistributedPlan(
    const v1::DistributedPlan& plan) {
  std::vector<const v1::PlanFragment*> stages;
  for (const auto& stage : plan.stages()) stages.push_back(&stage);
  std::vector<const v1::PlanFragment*> roots;
  for (const auto* stage : stages) {
    bool is_dependency = false;
    for (const auto* other : stages) {
      for (const auto& dependency : other->depends_on_stage_ids()) {
        if (dependency == stage->stage_id()) is_dependency = true;
      }
    }
    if (!is_dependency) roots.push_back(stage);
  }
  std::sort(roots.begin(), roots.end(),
            [](const auto* left, const auto* right) { return left->stage_no() > right->stage_no(); });
  std::ostringstream stage_dag;
  stage_dag << "stage_dag\n";
  for (std::size_t i = 0; i < roots.size(); ++i) {
    PrintStageTree(stages, *roots[i], "", true, i + 1 == roots.size(), stage_dag);
  }
  std::vector<std::pair<std::string, std::string>> rows;
  rows.emplace_back("stage_dag", stage_dag.str());

  std::vector<const v1::PlanFragment*> ordered = stages;
  std::sort(ordered.begin(), ordered.end(),
            [](const auto* left, const auto* right) { return left->stage_no() < right->stage_no(); });
  for (const auto* stage : ordered) {
    rows.emplace_back("stage_" + std::to_string(stage->stage_no()) + "_operator_tree",
                      RenderStageOperatorTree(*stage));
  }
  return rows;
}

}  // namespace hyleon::dag
