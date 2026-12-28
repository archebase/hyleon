#include "hyleon_server/maintenance_plan.hpp"

#include <algorithm>
#include <string>

#include "statement_text.hpp"
#include "pgwire/whitespace.hpp"

namespace hyleon::maintenance {

namespace {

std::string NormalizeStatement(std::string_view sql) {
  std::string_view trimmed = pgwire::TrimSpace(sql);
  while (!trimmed.empty() && trimmed.back() == ';') {
    trimmed = pgwire::TrimSpace(trimmed.substr(0, trimmed.size() - 1));
  }
  return std::string(trimmed);
}

std::string TaskType(MaintenanceOperation operation) {
  return "maintenance." + std::string(OperationName(operation));
}

}

std::string_view OperationName(MaintenanceOperation operation) {
  switch (operation) {
    case MaintenanceOperation::kCreateIndex:
      return "create_index";
    case MaintenanceOperation::kDropIndex:
      return "drop_index";
    case MaintenanceOperation::kAlterTable:
      return "alter_table";
    case MaintenanceOperation::kOptimize:
      return "optimize";
    case MaintenanceOperation::kVacuum:
      return "vacuum";
    case MaintenanceOperation::kAnalyzeTable:
      return "analyze_table";
    case MaintenanceOperation::kPurge:
      return "purge";
    case MaintenanceOperation::kRestore:
      return "restore";
  }
  return "unknown";
}

std::optional<MaintenanceClassification> ClassifyMaintenanceStatement(std::string_view sql) {
  const std::string statement = NormalizeStatement(sql);
  if (statement.empty()) {
    return std::nullopt;
  }
  const pgwire::StatementText text(statement);
  MaintenanceClassification classification;
  classification.statement = statement;
  if (text.FirstIs("CREATE") && text.CreateObjectIs("INDEX")) {
    classification.operation = MaintenanceOperation::kCreateIndex;
    return classification;
  }
  if (text.FirstIs("DROP") && text.SecondIs("INDEX")) {
    classification.operation = MaintenanceOperation::kDropIndex;
    return classification;
  }
  if (text.FirstIs("ALTER") && text.SecondIs("TABLE")) {
    classification.operation = MaintenanceOperation::kAlterTable;
    return classification;
  }
  if (text.FirstIs("OPTIMIZE")) {
    classification.operation = MaintenanceOperation::kOptimize;
    classification.all_tables = text.Second().empty();
    return classification;
  }
  if (text.FirstIs("VACUUM")) {
    classification.operation = MaintenanceOperation::kVacuum;
    classification.all_tables = text.Second().empty();
    return classification;
  }
  if (text.FirstIs("ANALYZE") && text.SecondIs("TABLE")) {
    classification.operation = MaintenanceOperation::kAnalyzeTable;
    return classification;
  }
  if (text.FirstIs("PURGE")) {
    classification.operation = MaintenanceOperation::kPurge;
    return classification;
  }
  if (text.FirstIs("RESTORE")) {
    classification.operation = MaintenanceOperation::kRestore;
    return classification;
  }
  return std::nullopt;
}

MaintenancePlanSpec BuildMaintenancePlan(const MaintenanceClassification& classification,
                                         const std::vector<std::string>& tables) {
  MaintenancePlanSpec plan;
  plan.operation = classification.operation;
  plan.statement = classification.statement;
  const std::string task_type = TaskType(classification.operation);
  if (classification.all_tables &&
      (classification.operation == MaintenanceOperation::kOptimize ||
       classification.operation == MaintenanceOperation::kVacuum)) {
    std::vector<std::string> sorted = tables;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    const std::string keyword =
        classification.operation == MaintenanceOperation::kOptimize ? "OPTIMIZE" : "VACUUM";
    for (const std::string& table : sorted) {
      plan.tasks.push_back({task_type, keyword + " TABLE " + table});
    }
    return plan;
  }
  plan.tasks.push_back({task_type, classification.statement});
  return plan;
}

}
