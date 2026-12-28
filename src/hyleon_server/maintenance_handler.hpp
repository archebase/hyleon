#pragma once

#include <string>
#include <string_view>

#include "hyleon_server/maintenance_controller.hpp"
#include "pgwire/maintenance.hpp"

namespace hyleon::server {

class ServerMaintenanceHandler final : public pgwire::MaintenanceHandler {
public:
  explicit ServerMaintenanceHandler(maintenance::MaintenanceController& controller);

  pgwire::MaintenanceStatementInfo Inspect(std::string_view sql) const override;
  pgwire::MaintenanceOutcome Execute(std::string_view sql, std::string_view catalog) override;

private:
  maintenance::MaintenanceController& controller_;
};

}
