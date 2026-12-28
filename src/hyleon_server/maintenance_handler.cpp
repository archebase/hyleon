#include "hyleon_server/maintenance_handler.hpp"

#include <exception>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/types.hpp"
#include "hyleon_server/maintenance_plan.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/types.hpp"

namespace hyleon::server {

namespace {

struct OperationSpec {
  bool returns_rows = false;
  std::vector<std::string> fields;
  std::string command_tag;
};

OperationSpec SpecFor(maintenance::MaintenanceOperation operation) {
  using maintenance::MaintenanceOperation;
  switch (operation) {
    case MaintenanceOperation::kCreateIndex:
      return {true, {"Mode", "Target", "MetricsJSON"}, "CREATE INDEX"};
    case MaintenanceOperation::kOptimize:
      return {true, {"Operation", "Target", "MetricsJSON"}, "OPTIMIZE"};
    case MaintenanceOperation::kVacuum:
      return {true, {"Operation", "Target", "MetricsJSON"}, "VACUUM"};
    case MaintenanceOperation::kAnalyzeTable:
      return {true,
              {"catalog", "schema", "table", "row_count", "fragment_count", "disk_bytes",
               "snapshot_id"},
              "ANALYZE TABLE"};
    case MaintenanceOperation::kDropIndex:
      return {true, {"Count"}, "DROP INDEX"};
    case MaintenanceOperation::kPurge:
      return {true, {"ok"}, "PURGE"};
    case MaintenanceOperation::kRestore:
      return {true, {"ok"}, "RESTORE"};
    case MaintenanceOperation::kAlterTable:
      return {false, {}, "ALTER TABLE"};
  }
  return {};
}

pgwire::FieldDescription FieldFor(std::string_view name) {
  if (pgwire::EqualFold(name, "Count") || pgwire::EqualFold(name, "row_count") ||
      pgwire::EqualFold(name, "fragment_count") || pgwire::EqualFold(name, "disk_bytes")) {
    return pgwire::MakeFieldDescription(std::string(name), duckdb::LogicalType::BIGINT);
  }
  return pgwire::MakeFieldDescription(std::string(name), duckdb::LogicalType::VARCHAR);
}

std::vector<pgwire::FieldDescription> FieldsFor(const std::vector<std::string>& names) {
  std::vector<pgwire::FieldDescription> fields;
  fields.reserve(names.size());
  for (const std::string& name : names) {
    fields.push_back(FieldFor(name));
  }
  return fields;
}

std::vector<std::string> SplitFields(const std::string& line) {
  std::vector<std::string> fields;
  std::size_t start = 0;
  for (;;) {
    const std::size_t tab = line.find('\t', start);
    if (tab == std::string::npos) {
      fields.push_back(line.substr(start));
      return fields;
    }
    fields.push_back(line.substr(start, tab - start));
    start = tab + 1;
  }
}

void AppendResultText(const std::string& text, std::string& header,
                      std::vector<std::vector<std::string>>& rows) {
  if (text.empty()) {
    return;
  }
  const std::size_t newline = text.find('\n');
  const std::string first = text.substr(0, newline);
  if (header.empty()) {
    header = first;
  }
  if (newline == std::string::npos) {
    return;
  }
  std::size_t start = newline + 1;
  while (start < text.size()) {
    const std::size_t end = text.find('\n', start);
    const std::string line =
        end == std::string::npos ? text.substr(start) : text.substr(start, end - start);
    rows.push_back(SplitFields(line));
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
}

}

ServerMaintenanceHandler::ServerMaintenanceHandler(maintenance::MaintenanceController& controller)
    : controller_(controller) {}

pgwire::MaintenanceStatementInfo ServerMaintenanceHandler::Inspect(std::string_view sql) const {
  pgwire::MaintenanceStatementInfo info;
  if (!controller_.Enabled()) {
    return info;
  }
  const auto classification = maintenance::ClassifyMaintenanceStatement(sql);
  if (!classification.has_value()) {
    return info;
  }
  const OperationSpec spec = SpecFor(classification->operation);
  info.handled = true;
  info.returns_rows = spec.returns_rows;
  info.fields = FieldsFor(spec.fields);
  info.command_tag = spec.command_tag;
  return info;
}

pgwire::MaintenanceOutcome ServerMaintenanceHandler::Execute(std::string_view sql,
                                                              std::string_view catalog) {
  pgwire::MaintenanceOutcome outcome;
  const auto classification = maintenance::ClassifyMaintenanceStatement(sql);
  if (!classification.has_value() || !controller_.Enabled()) {
    outcome.ok = false;
    outcome.sqlstate = pgwire::sqlstate::FEATURE_NOT_SUPPORTED;
    outcome.message = "serverless maintenance execution is not enabled";
    return outcome;
  }
  const OperationSpec spec = SpecFor(classification->operation);
  outcome.command_tag = spec.command_tag;
  try {
    const maintenance::MaintenancePlanResult plan = controller_.Plan(sql, catalog);
    const maintenance::MaintenanceExecuteResult execution =
        controller_.Execute(plan.plan_id);
    if (execution.state != "SUCCEEDED") {
      outcome.ok = false;
      outcome.sqlstate = pgwire::sqlstate::IO_ERROR;
      outcome.message = execution.error_message.empty() ? "maintenance plan failed"
                                                        : execution.error_message;
      return outcome;
    }
    std::string header;
    std::vector<std::vector<std::string>> rows;
    for (const std::string& result : execution.task_results) {
      AppendResultText(result, header, rows);
    }
    if (header.empty()) {
      outcome.returns_rows = spec.returns_rows;
      outcome.fields = FieldsFor(spec.fields);
      return outcome;
    }
    outcome.returns_rows = true;
    outcome.fields = FieldsFor(SplitFields(header));
    outcome.rows = std::move(rows);
    return outcome;
  } catch (const std::exception& error) {
    const pgwire::FailureReport report =
        pgwire::DescribeFailure(error, "maintenance statement failed");
    outcome.ok = false;
    outcome.sqlstate = report.sqlstate;
    outcome.message = report.message;
    return outcome;
  }
}

}
