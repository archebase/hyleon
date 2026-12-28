#include "hyleon_server/maintenance_extension.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/transaction_context.hpp"
#include "hyleon_server/maintenance_controller.hpp"
#include "hyleon_server/maintenance_plan.hpp"
#include "pgwire/errors.hpp"

namespace hyleon::maintenance {

namespace {

struct OperationSchema {
  bool query_result = false;
  std::vector<std::string> names;
  std::vector<duckdb::LogicalType> types;
};

OperationSchema SchemaFor(MaintenanceOperation operation) {
  using duckdb::LogicalType;
  switch (operation) {
    case MaintenanceOperation::kCreateIndex:
      return {true, {"Mode", "Target", "MetricsJSON"},
              {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}};
    case MaintenanceOperation::kOptimize:
      return {true, {"Operation", "Target", "MetricsJSON"},
              {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}};
    case MaintenanceOperation::kVacuum:
      return {true, {"Operation", "Target", "MetricsJSON"},
              {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR}};
    case MaintenanceOperation::kAnalyzeTable:
      return {true,
              {"catalog", "schema", "table", "row_count", "fragment_count", "disk_bytes",
               "snapshot_id"},
              {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
               LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT,
               LogicalType::VARCHAR}};
    case MaintenanceOperation::kDropIndex:
      return {false, {"Count"}, {LogicalType::BIGINT}};
    case MaintenanceOperation::kPurge:
      return {false, {"ok"}, {LogicalType::BOOLEAN}};
    case MaintenanceOperation::kRestore:
      return {false, {"ok"}, {LogicalType::BOOLEAN}};
    case MaintenanceOperation::kAlterTable:
      return {false, {"Success"}, {LogicalType::BOOLEAN}};
  }
  return {};
}

std::atomic<MaintenanceController*>& ActiveController() {
  static std::atomic<MaintenanceController*> controller{nullptr};
  return controller;
}

std::string CurrentCatalog(duckdb::ClientContext& context) {
  try {
    return duckdb::DatabaseManager::TryGetDefaultDatabase(context).GetIdentifierName();
  } catch (...) {
    return {};
  }
}

struct MaintenanceParseData final : public duckdb::ParserExtensionParseData {
  MaintenanceParseData(std::string sql_p, MaintenanceOperation operation_p)
      : sql(std::move(sql_p)), operation(operation_p) {}

  std::string sql;
  MaintenanceOperation operation;

  [[nodiscard]] duckdb::unique_ptr<duckdb::ParserExtensionParseData> Copy() const override {
    return duckdb::make_uniq<MaintenanceParseData>(sql, operation);
  }

  [[nodiscard]] std::string ToString() const override {
    return sql;
  }
};

struct MaintenanceFunctionInfo final : public duckdb::TableFunctionInfo {
  MaintenanceFunctionInfo(MaintenancePlan plan_p, MaintenanceOperation operation_p)
      : plan(std::move(plan_p)), operation(operation_p) {}

  MaintenancePlan plan;
  MaintenanceOperation operation;
};

struct MaintenanceBindData final : public duckdb::FunctionData {
  MaintenancePlan plan;
  MaintenanceOperation operation;
  std::vector<duckdb::LogicalType> types;

  [[nodiscard]] duckdb::unique_ptr<duckdb::FunctionData> Copy() const override {
    auto copy = std::make_unique<MaintenanceBindData>();
    copy->plan = plan;
    copy->operation = operation;
    copy->types = types;
    return copy;
  }

  [[nodiscard]] bool Equals(const duckdb::FunctionData& other) const override {
    const auto* const bind = dynamic_cast<const MaintenanceBindData*>(&other);
    return bind != nullptr && bind->operation == operation &&
           bind->plan.statements == plan.statements;
  }
};

struct MaintenanceGlobalState final : public duckdb::GlobalTableFunctionState {
  bool executed = false;
  std::vector<std::vector<duckdb::Value>> rows;
  std::size_t offset = 0;
};

duckdb::TableFunction MaintenanceTableFunction();
duckdb::ParserExtensionPlanResult MaintenanceExtensionPlan(
    duckdb::ParserExtensionInfo*, duckdb::ClientContext& context,
    duckdb::unique_ptr<duckdb::ParserExtensionParseData> parse_data_p);

duckdb::unique_ptr<duckdb::FunctionData> MaintenanceBind(
    duckdb::ClientContext&, duckdb::TableFunctionBindInput& input,
    duckdb::vector<duckdb::LogicalType>& return_types, duckdb::vector<duckdb::Identifier>& names) {
  if (!input.info) {
    throw duckdb::InternalException("serverless maintenance bind received no function info");
  }
  const auto& info = input.info->Cast<MaintenanceFunctionInfo>();
  const OperationSchema schema = SchemaFor(info.operation);
  return_types.clear();
  names.clear();
  for (const duckdb::LogicalType& type : schema.types) {
    return_types.push_back(type);
  }
  names.reserve(schema.names.size());
  for (const std::string& name : schema.names) {
    names.emplace_back(name);
  }
  auto bind_data = std::make_unique<MaintenanceBindData>();
  bind_data->plan = info.plan;
  bind_data->operation = info.operation;
  bind_data->types = schema.types;
  return bind_data;
}

duckdb::unique_ptr<duckdb::GlobalTableFunctionState> MaintenanceInit(
    [[maybe_unused]] duckdb::ClientContext& context,
    [[maybe_unused]] duckdb::TableFunctionInitInput& input) {
  return std::make_unique<MaintenanceGlobalState>();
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

duckdb::Value ParseField(const std::string& field, const duckdb::LogicalType& type) {
  if (type.id() == duckdb::LogicalTypeId::BIGINT) {
    try {
      return duckdb::Value::BIGINT(std::stoll(field));
    } catch (...) {
      throw duckdb::IOException("maintenance result field is not a BIGINT: " + field);
    }
  }
  if (type.id() == duckdb::LogicalTypeId::BOOLEAN) {
    return duckdb::Value::BOOLEAN(field == "true" || field == "t" || field == "1");
  }
  return duckdb::Value(field);
}

void AppendResultText(const std::string& text, const std::vector<duckdb::LogicalType>& types,
                      std::vector<std::vector<duckdb::Value>>& rows) {
  if (text.empty()) {
    return;
  }
  const std::size_t newline = text.find('\n');
  if (newline == std::string::npos) {
    return;
  }
  std::size_t start = newline + 1;
  while (start < text.size()) {
    const std::size_t end = text.find('\n', start);
    const std::string line =
        end == std::string::npos ? text.substr(start) : text.substr(start, end - start);
    const std::vector<std::string> fields = SplitFields(line);
    std::vector<duckdb::Value> row;
    row.reserve(types.size());
    for (std::size_t column = 0; column < types.size(); column++) {
      const std::string field = column < fields.size() ? fields[column] : std::string();
      row.push_back(ParseField(field, types[column]));
    }
    rows.push_back(std::move(row));
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
}

void MaintenanceExecute(duckdb::ClientContext& context, duckdb::TableFunctionInput& data,
                        duckdb::DataChunk& output) {
  auto& state = data.global_state->Cast<MaintenanceGlobalState>();
  const auto& bind_data = data.bind_data->Cast<MaintenanceBindData>();
  if (!state.executed) {
    state.executed = true;
    if (!context.transaction.IsAutoCommit()) {
      throw duckdb::NotImplementedException(
          "maintenance statements do not support explicit transactions yet");
    }
    if (context.transaction.HasActiveTransaction() &&
        context.transaction.ActiveTransaction().IsReadOnly()) {
      throw duckdb::PermissionException(
          "Cannot execute maintenance statements in a read-only transaction");
    }
    MaintenanceController* const controller = ActiveController().load();
    if (controller == nullptr) {
      throw duckdb::InternalException("serverless maintenance controller is not registered");
    }
    MaintenanceExecuteResult execution = controller->Execute(bind_data.plan);
    if (!execution.ok) {
      throw duckdb::IOException(execution.error_message.empty() ? "maintenance execution failed"
                                                                : execution.error_message);
    }
    for (const std::string& result : execution.task_results) {
      AppendResultText(result, bind_data.types, state.rows);
    }
  }
  if (state.offset >= state.rows.size()) {
    output.SetChildCardinality(0);
    return;
  }
  const std::size_t count =
      std::min<std::size_t>(state.rows.size() - state.offset,
                            static_cast<std::size_t>(STANDARD_VECTOR_SIZE));
  output.SetChildCardinality(static_cast<duckdb::idx_t>(count));
  for (std::size_t row = 0; row < count; row++) {
    const auto& values = state.rows[state.offset + row];
    for (std::size_t column = 0; column < values.size(); column++) {
      output.data[column].SetValue(static_cast<duckdb::idx_t>(row), values[column]);
    }
  }
  state.offset += count;
}

duckdb::TableFunction MaintenanceTableFunction() {
  duckdb::TableFunction function("__hyleon_serverless_maintenance", {}, MaintenanceExecute,
                                 MaintenanceBind, MaintenanceInit);
  function.projection_pushdown = false;
  return function;
}

duckdb::ParserExtension MaintenanceStatementExtension() {
  duckdb::ParserExtension extension;
  extension.plan_function = &MaintenanceExtensionPlan;
  extension.parser_info = duckdb::make_shared_ptr<duckdb::ParserExtensionInfo>();
  return extension;
}

duckdb::ParserExtensionPlanResult MaintenanceExtensionPlan(
    duckdb::ParserExtensionInfo*, duckdb::ClientContext& context,
    duckdb::unique_ptr<duckdb::ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<MaintenanceParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw duckdb::InternalException("serverless maintenance parser received unexpected data");
  }
  MaintenanceController* const controller = ActiveController().load();
  if (controller == nullptr || !controller->Enabled()) {
    throw duckdb::InternalException("serverless maintenance parser extension is not active");
  }
  MaintenancePlan plan = controller->Plan(parse_data->sql, CurrentCatalog(context));
  const OperationSchema schema = SchemaFor(parse_data->operation);
  duckdb::TableFunction function = MaintenanceTableFunction();
  function.function_info = duckdb::make_shared_ptr<MaintenanceFunctionInfo>(std::move(plan),
                                                                           parse_data->operation);
  duckdb::ParserExtensionPlanResult result;
  result.function = std::move(function);
  result.parameters = {};
  result.return_type =
      schema.query_result ? duckdb::StatementReturnType::QUERY_RESULT
                          : duckdb::StatementReturnType::NOTHING;
  return result;
}

duckdb::ParserOverrideResult MaintenanceParserOverride(duckdb::ParserExtensionInfo*,
                                                       const std::string& query,
                                                       duckdb::ParserOptions&) {
  MaintenanceController* const controller = ActiveController().load();
  if (controller == nullptr || !controller->Enabled()) {
    return duckdb::ParserOverrideResult();
  }
  const auto classification = ClassifyMaintenanceStatement(query);
  if (!classification.has_value()) {
    return duckdb::ParserOverrideResult();
  }
  auto statement = duckdb::make_uniq<duckdb::ExtensionStatement>(
      MaintenanceStatementExtension(),
      duckdb::make_uniq<MaintenanceParseData>(classification->statement, classification->operation));
  statement->query = classification->statement;
  std::vector<duckdb::unique_ptr<duckdb::SQLStatement>> statements;
  statements.push_back(std::move(statement));
  return duckdb::ParserOverrideResult(std::move(statements));
}

}

void RegisterMaintenanceParserExtension(duckdb::DuckDB& database, MaintenanceController& controller) {
  ActiveController().store(&controller);
  duckdb::Connection bootstrap(database);
  auto result = bootstrap.Query("SET GLOBAL allow_parser_override_extension = 'fallback'");
  if (!result || result->HasError()) {
    const std::string message =
        result ? hyleon::pgwire::DescribeFailure(result.get()).message : "query returned no result";
    throw std::runtime_error(
        "could not enable the serverless maintenance parser extension: " + message);
  }
  duckdb::ParserExtension extension;
  extension.parser_override = &MaintenanceParserOverride;
  extension.parser_info = duckdb::make_shared_ptr<duckdb::ParserExtensionInfo>();
  duckdb::ParserExtension::Register(duckdb::DBConfig::GetConfig(*database.instance),
                                    std::move(extension));
}

}
