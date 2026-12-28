#include "hyleon_server/maintenance_plan.hpp"

#include <algorithm>
#include <string>

#include "pgwire/whitespace.hpp"
#include "statement_text.hpp"

namespace hyleon::maintenance {

namespace {

std::string NormalizeStatement(std::string_view sql) {
  std::string_view trimmed = pgwire::TrimSpace(sql);
  while (!trimmed.empty() && trimmed.back() == ';') {
    trimmed = pgwire::TrimSpace(trimmed.substr(0, trimmed.size() - 1));
  }
  return std::string(trimmed);
}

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
  if (classification.all_tables && (classification.operation == MaintenanceOperation::kOptimize ||
                                    classification.operation == MaintenanceOperation::kVacuum)) {
    std::vector<std::string> sorted = tables;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    const std::string keyword =
        classification.operation == MaintenanceOperation::kOptimize ? "OPTIMIZE" : "VACUUM";
    for (const std::string& table : sorted) {
      plan.statements.push_back(keyword + " TABLE " + table);
    }
    return plan;
  }
  plan.statements.push_back(classification.statement);
  return plan;
}

}
