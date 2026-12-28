#include "hyleon_server/maintenance_task_handler.hpp"

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon_server/maintenance_plan.hpp"
#include "hyleon_server/task_store.hpp"
#include "pgwire/errors.hpp"

namespace hyleon::server {

MaintenanceTaskHandler::MaintenanceTaskHandler(const ServerConfig& config,
                                               const EngineRuntime& runtime)
    : config_(config), runtime_(runtime), fallback_(worker::MakeDefaultTaskHandler()) {}

worker::TaskResult MaintenanceTaskHandler::Execute(const coordinator::TaskRecord& task,
                                                   const std::function<bool()>& cancelled) {
  if (task.task_type == maintenance::kMaintenanceTaskType) {
    return ExecuteMaintenance(task, cancelled);
  }
  return fallback_->Execute(task, cancelled);
}

worker::TaskResult MaintenanceTaskHandler::ExecuteMaintenance(
    const coordinator::TaskRecord& task, const std::function<bool()>& cancelled) {
  worker::TaskResult response;
  try {
    auto connection = OpenSessionConnection(runtime_, config_);
    std::atomic<bool> finished{false};
    std::atomic<bool> interrupted{false};
    std::thread watcher([&]() {
      while (!finished.load()) {
        if (cancelled()) {
          interrupted.store(true);
          connection->Interrupt();
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    });
    std::unique_ptr<duckdb::QueryResult> result;
    std::string query_error;
    try {
      result = connection->Query(task.payload);
    } catch (const std::exception& error) {
      query_error = error.what();
    }
    finished.store(true);
    watcher.join();

    if (!query_error.empty()) {
      response.state =
          interrupted.load() ? coordinator::TaskState::Cancelled : coordinator::TaskState::Failed;
      response.error_message = interrupted.load() ? "task cancelled" : query_error;
      return response;
    }
    if (hyleon::pgwire::Failed(result.get())) {
      response.state =
          interrupted.load() ? coordinator::TaskState::Cancelled : coordinator::TaskState::Failed;
      response.error_message = interrupted.load()
                                   ? "task cancelled"
                                   : hyleon::pgwire::DescribeFailure(result.get()).message;
      return response;
    }

    std::string result_text;
    const auto append_row = [&](const std::vector<std::string>& fields) {
      for (std::size_t index = 0; index < fields.size(); index++) {
        if (index > 0) {
          result_text.push_back('\t');
        }
        result_text += fields[index];
      }
      result_text.push_back('\n');
    };
    std::vector<std::string> header;
    for (const auto& name : result->GetNames()) {
      header.push_back(name.GetIdentifierName());
    }
    if (!header.empty()) {
      append_row(header);
      for (;;) {
        const auto chunk = result->Fetch();
        if (!chunk || chunk->size() == 0) {
          break;
        }
        for (duckdb::idx_t row = 0; row < chunk->size(); row++) {
          std::vector<std::string> fields;
          fields.reserve(chunk->ColumnCount());
          for (duckdb::idx_t column = 0; column < chunk->ColumnCount(); column++) {
            fields.push_back(chunk->GetValue(column, row).ToString());
          }
          append_row(fields);
        }
      }
    }
    response.state = coordinator::TaskState::Succeeded;
    response.result_text = std::move(result_text);
    return response;
  } catch (const std::exception& error) {
    response.state = coordinator::TaskState::Failed;
    response.error_message = error.what();
    return response;
  }
}

}
