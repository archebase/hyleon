#include "hyleon/dag/operator.hpp"

#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>

namespace hyleon::dag {
namespace {

std::mutex& OperatorMutex() {
  static std::mutex mutex;
  return mutex;
}

std::map<std::string, OperatorHandler>& OperatorMap() {
  static std::map<std::string, OperatorHandler> handlers;
  return handlers;
}

OperatorOutput Failure(const std::string& sqlstate, const std::string& message) {
  OperatorOutput output;
  output.ok = false;
  output.error_sqlstate = sqlstate;
  output.error_message = message;
  return output;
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
  return children;
}

struct ExecutionState {
  std::set<std::string> visiting;
  std::map<std::string, OperatorOutput> memo;
};

OperatorOutput ExecuteNode(const v1::OperatorDag& dag, const std::string& node_id,
                           const OperatorExecution& context, ExecutionState& state) {
  auto memo = state.memo.find(node_id);
  if (memo != state.memo.end()) return memo->second;
  if (state.visiting.find(node_id) != state.visiting.end()) {
    return Failure("XX000", "operator DAG contains a cycle at " + node_id);
  }
  const v1::OperatorNode* node = FindNode(dag, node_id);
  if (node == nullptr) {
    return Failure("XX000", "operator DAG references unknown node " + node_id);
  }
  if (context.cancelled && context.cancelled()) {
    return Failure("57014", "task cancelled before operator " + node->name());
  }
  state.visiting.insert(node_id);
  std::vector<OperatorOutput> children;
  for (const auto& child_id : ChildIds(dag, node_id)) {
    OperatorOutput child = ExecuteNode(dag, child_id, context, state);
    if (!child.ok) {
      state.visiting.erase(node_id);
      state.memo[node_id] = child;
      return child;
    }
    children.push_back(std::move(child));
  }
  state.visiting.erase(node_id);
  auto handler = FindOperator(node->name());
  if (!handler) {
    OperatorOutput result = Failure("0A000", "no operator registered for " + node->name());
    state.memo[node_id] = result;
    return result;
  }
  OperatorOutput result;
  try {
    result = handler(context, children);
    if (result.ok && context.cancelled && context.cancelled()) {
      result = Failure("57014", "task cancelled after operator " + node->name());
    }
  } catch (const std::exception& error) {
    result = Failure("XX000", error.what());
  } catch (...) {
    result = Failure("XX000", "unknown operator exception in " + node->name());
  }
  state.memo[node_id] = result;
  return result;
}

}  // namespace

void RegisterOperator(const std::string& name, OperatorHandler handler) {
  const std::lock_guard lock(OperatorMutex());
  OperatorMap()[name] = std::move(handler);
}

OperatorHandler FindOperator(const std::string& name) {
  const std::lock_guard lock(OperatorMutex());
  auto iter = OperatorMap().find(name);
  if (iter == OperatorMap().end()) return {};
  return iter->second;
}

std::vector<std::string> RegisteredOperators() {
  const std::lock_guard lock(OperatorMutex());
  std::vector<std::string> names;
  names.reserve(OperatorMap().size());
  for (const auto& entry : OperatorMap()) names.push_back(entry.first);
  return names;
}

OperatorOutput ExecuteOperatorDag(const v1::OperatorDag& dag, const OperatorExecution& context) {
  if (dag.root_operator_id().empty()) {
    return Failure("XX000", "operator DAG has no root operator");
  }
  ExecutionState state;
  return ExecuteNode(dag, dag.root_operator_id(), context, state);
}

}  // namespace hyleon::dag
