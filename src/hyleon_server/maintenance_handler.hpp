#pragma once

#include <string>
#include <string_view>

#include "hyleon_server/maintenance_controller.hpp"
#include "pgwire/extension_statement.hpp"

namespace hyleon::server {

class ServerMaintenanceHandler final : public pgwire::ExtensionStatementHandler {
public:
  explicit ServerMaintenanceHandler(maintenance::MaintenanceController& controller);

  pgwire::ExtensionStatementInfo Inspect(std::string_view sql) const override;
  pgwire::ExtensionStatementOutcome Execute(std::string_view sql,
                                            std::string_view catalog) override;

private:
  maintenance::MaintenanceController& controller_;
};

}