#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hyleon::maintenance {

inline constexpr std::string_view kMaintenanceTaskType = "maintenance.sql";

enum class MaintenanceOperation : std::uint8_t {
  kCreateIndex = 1,
  kDropIndex = 2,
  kAlterTable = 3,
  kOptimize = 4,
  kVacuum = 5,
  kAnalyzeTable = 6,
  kPurge = 7,
  kRestore = 8,
};

struct MaintenanceClassification {
  MaintenanceOperation operation = MaintenanceOperation::kCreateIndex;
  std::string statement;
  bool all_tables = false;
};

struct MaintenancePlanSpec {
  std::vector<std::string> statements;
};

std::optional<MaintenanceClassification> ClassifyMaintenanceStatement(std::string_view sql);

MaintenancePlanSpec BuildMaintenancePlan(const MaintenanceClassification& classification,
                                         const std::vector<std::string>& tables);

}
