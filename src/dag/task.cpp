#include "hyleon/dag/task.hpp"

#include <map>
#include <mutex>
#include <utility>

namespace hyleon::dag {
namespace {

std::mutex& HandlerMutex() {
  static std::mutex mutex;
  return mutex;
}

std::map<std::string, TaskHandler>& HandlerMap() {
  static std::map<std::string, TaskHandler> handlers;
  return handlers;
}

}

void RegisterTaskHandler(const std::string& operator_name, TaskHandler handler) {
  const std::lock_guard lock(HandlerMutex());
  HandlerMap()[operator_name] = std::move(handler);
}

TaskHandler FindTaskHandler(const std::string& operator_name) {
  const std::lock_guard lock(HandlerMutex());
  auto iter = HandlerMap().find(operator_name);
  if (iter == HandlerMap().end()) {
    return {};
  }
  return iter->second;
}

std::vector<std::string> RegisteredTaskOperators() {
  const std::lock_guard lock(HandlerMutex());
  std::vector<std::string> names;
  names.reserve(HandlerMap().size());
  for (const auto& entry : HandlerMap()) {
    names.push_back(entry.first);
  }
  return names;
}

}  // namespace hyleon::dag
