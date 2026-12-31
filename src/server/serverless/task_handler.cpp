#include "hyleon/server/task_handler.hpp"
#include "hyleon/server/task_store.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace hyleon::server {

namespace {

std::filesystem::path OutputDirectory(const std::string& prefix) {
  if (prefix.empty()) {
    throw std::runtime_error("task has empty output_prefix");
  }
  const std::filesystem::path directory(prefix);
  std::filesystem::create_directories(directory);
  return directory;
}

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

class DefaultTaskHandler final : public ServerlessTaskHandler {
public:
  ServerlessTaskResult Execute(const ::hyleon::server::ServerlessTaskRecord& task,
                               const std::function<bool()>& cancelled) override {
    try {
      if (task.task_type == "echo") {
        const std::filesystem::path directory = OutputDirectory(task.output_prefix);
        const std::filesystem::path result = directory / "result.bin";
        std::ofstream output(result, std::ios::binary);
        if (!output) {
          throw std::runtime_error("cannot write " + result.string());
        }
        output.write(task.payload.data(), static_cast<std::streamsize>(task.payload.size()));
        output.close();
        ServerlessTaskResult response;
        response.state = ::hyleon::server::ServerlessTaskState::Succeeded;
        response.result_uri = result.string();
        return response;
      }
      if (task.task_type == "sleep") {
        const int64_t milliseconds = std::stoll(ReadSleepMilliseconds(task.payload));
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
        while (std::chrono::steady_clock::now() < deadline) {
          if (cancelled()) {
            ServerlessTaskResult response;
            response.state = ::hyleon::server::ServerlessTaskState::Cancelled;
            response.error_message = "task cancelled";
            return response;
          }
          const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now());
          std::this_thread::sleep_for(std::min(remaining, std::chrono::milliseconds(50)));
        }
        const std::filesystem::path directory = OutputDirectory(task.output_prefix);
        ServerlessTaskResult response;
        response.state = ::hyleon::server::ServerlessTaskState::Succeeded;
        response.result_uri = directory.string();
        return response;
      }
      ServerlessTaskResult response;
      response.state = ::hyleon::server::ServerlessTaskState::Failed;
      response.error_message = "unsupported task_type: " + task.task_type;
      return response;
    } catch (const std::exception& error) {
      ServerlessTaskResult response;
      response.state = ::hyleon::server::ServerlessTaskState::Failed;
      response.error_message = error.what();
      return response;
    }
  }
};

}

std::unique_ptr<ServerlessTaskHandler> MakeDefaultTaskHandler() {
  return std::make_unique<DefaultTaskHandler>();
}

}
