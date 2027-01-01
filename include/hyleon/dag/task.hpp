#pragma once

#include <functional>
#include <string>
#include <vector>

#include "hyleon/dag/v1/plan.pb.h"

namespace duckdb {
class Connection;
}

namespace hyleon::dag {

class ExchangeServer;

struct TaskContext {
  duckdb::Connection* connection = nullptr;
  ExchangeServer* exchange = nullptr;
  std::string worker_id;
  std::string pod_ip;
  uint32_t exchange_port = 0;
};

using CancellationFn = std::function<bool()>;
using TaskHandler =
    std::function<v1::TaskResult(const v1::TaskPayload&, TaskContext&, const CancellationFn&)>;

void RegisterTaskHandler(const std::string& operator_name, TaskHandler handler);
TaskHandler FindTaskHandler(const std::string& operator_name);
std::vector<std::string> RegisteredTaskOperators();

}  // namespace hyleon::dag
