#pragma once

#include <functional>
#include <memory>
#include <string>

#include "hyleon/server/task_store.hpp"

namespace hyleon::server {

struct ServerlessTaskResult {
  ::hyleon::server::ServerlessTaskState state = ::hyleon::server::ServerlessTaskState::Failed;
  std::string result_uri;
  std::string error_message;
};

class ServerlessTaskHandler {
public:
  ServerlessTaskHandler() = default;
  virtual ~ServerlessTaskHandler() = default;
  ServerlessTaskHandler(const ServerlessTaskHandler&) = delete;
  ServerlessTaskHandler& operator=(const ServerlessTaskHandler&) = delete;
  ServerlessTaskHandler(ServerlessTaskHandler&&) = delete;
  ServerlessTaskHandler& operator=(ServerlessTaskHandler&&) = delete;
  virtual ServerlessTaskResult Execute(const ::hyleon::server::ServerlessTaskRecord& task,
                                       const std::function<bool()>& cancelled) = 0;
};

std::unique_ptr<ServerlessTaskHandler> MakeDefaultTaskHandler();

}
