#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "pgwire/protocol.hpp"

namespace hyleon::pgwire {

struct MaintenanceStatementInfo {
  bool handled = false;
  bool returns_rows = false;
  std::vector<FieldDescription> fields;
  std::string command_tag;
};

struct MaintenanceOutcome {
  bool ok = true;
  std::string sqlstate;
  std::string message;
  bool returns_rows = false;
  std::vector<FieldDescription> fields;
  std::vector<std::vector<std::string>> rows;
  std::string command_tag;
};

class MaintenanceHandler {
public:
  MaintenanceHandler() = default;
  virtual ~MaintenanceHandler() = default;
  MaintenanceHandler(const MaintenanceHandler&) = delete;
  MaintenanceHandler& operator=(const MaintenanceHandler&) = delete;
  MaintenanceHandler(MaintenanceHandler&&) = delete;
  MaintenanceHandler& operator=(MaintenanceHandler&&) = delete;

  virtual MaintenanceStatementInfo Inspect(std::string_view sql) const = 0;
  virtual MaintenanceOutcome Execute(std::string_view sql, std::string_view catalog) = 0;
};

}
