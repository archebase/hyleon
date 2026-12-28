#include "hyleon_server/task_handler.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace hyleon::worker {

namespace {

std::string ReadSleepMilliseconds(const std::string& payload) {
  if (payload.empty()) {
    return "100";
  }
  for (const char character : payload) {
    if (std::isdigit(static_cast<unsigned char>(character)) == 0) {
      throw std::runtime_error("sleep task payload must be milliseconds");
    }
  }
  return payload;
}

class DefaultTaskHandler final : public TaskHandler {
public:
  TaskResult Execute(const hyleon::coordinator::TaskRecord& task,
                     const std::function<bool()>& cancelled) override {
    try {
      if (task.task_type == "echo") {
        TaskResult response;
        response.state = hyleon::coordinator::TaskState::Succeeded;
        response.result_text = task.payload;
        return response;
      }
      if (task.task_type == "sleep") {
        const int64_t milliseconds = std::stoll(ReadSleepMilliseconds(task.payload));
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
        while (std::chrono::steady_clock::now() < deadline) {
          if (cancelled()) {
            TaskResult response;
            response.state = hyleon::coordinator::TaskState::Cancelled;
            response.error_message = "task cancelled";
            return response;
          }
          const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now());
          std::this_thread::sleep_for(std::min(remaining, std::chrono::milliseconds(50)));
        }
        TaskResult response;
        response.state = hyleon::coordinator::TaskState::Succeeded;
        response.result_text = "ok";
        return response;
      }
      TaskResult response;
      response.state = hyleon::coordinator::TaskState::Failed;
      response.error_message = "unsupported task_type: " + task.task_type;
      return response;
    } catch (const std::exception& error) {
      TaskResult response;
      response.state = hyleon::coordinator::TaskState::Failed;
      response.error_message = error.what();
      return response;
    }
  }
};

}

std::unique_ptr<TaskHandler> MakeDefaultTaskHandler() {
  return std::make_unique<DefaultTaskHandler>();
}

}
