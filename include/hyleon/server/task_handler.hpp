#pragma once

#include <functional>
#include <memory>
#include <string>

#include "hyleon/server/task_store.hpp"

namespace hyleon::server {

struct TaskResult {
  ::hyleon::server::TaskState state = ::hyleon::server::TaskState::Failed;
  std::string result_uri;
  std::string error_message;
};

class TaskHandler {
public:
  TaskHandler() = default;
  virtual ~TaskHandler() = default;
  TaskHandler(const TaskHandler&) = delete;
  TaskHandler& operator=(const TaskHandler&) = delete;
  TaskHandler(TaskHandler&&) = delete;
  TaskHandler& operator=(TaskHandler&&) = delete;
  virtual TaskResult Execute(const ::hyleon::server::TaskRecord& task,
                             const std::function<bool()>& cancelled) = 0;
};

std::unique_ptr<TaskHandler> MakeDefaultTaskHandler();

}
