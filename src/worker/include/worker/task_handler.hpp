#pragma once

#include <functional>
#include <memory>
#include <string>

#include "coordinator/task_store.hpp"

namespace hyleon::worker {

struct TaskResult {
  hyleon::coordinator::TaskState state = hyleon::coordinator::TaskState::Failed;
  std::string result_uri;
  std::string result_text;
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
  virtual TaskResult Execute(const hyleon::coordinator::TaskRecord& task,
                             const std::function<bool()>& cancelled) = 0;
};

std::unique_ptr<TaskHandler> MakeDefaultTaskHandler();

}
