#include "hyleon_server/maintenance_plan.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "catch.hpp"
#include "hyleon_server/config.hpp"
#include "hyleon_server/engine.hpp"
#include "hyleon_server/maintenance_controller.hpp"
#include "hyleon_server/maintenance_handler.hpp"
#include "hyleon_server/maintenance_task_handler.hpp"

TEST_CASE("maintenance statements are classified by operation", "[maintenance]") {
  using hyleon::maintenance::ClassifyMaintenanceStatement;
  using hyleon::maintenance::MaintenanceOperation;
  struct Case {
    std::string sql;
    MaintenanceOperation operation;
    bool all_tables;
  };
  const std::vector<Case> cases = {
      {"CREATE INDEX idx ON t (id)", MaintenanceOperation::kCreateIndex, false},
      {"create unique index if not exists idx on t using btree (id)",
       MaintenanceOperation::kCreateIndex, false},
      {"DROP INDEX IF EXISTS idx", MaintenanceOperation::kDropIndex, false},
      {"ALTER TABLE t ADD COLUMN c BIGINT", MaintenanceOperation::kAlterTable, false},
      {"ALTER TABLE t ALTER COLUMN c DROP NOT NULL", MaintenanceOperation::kAlterTable, false},
      {"OPTIMIZE TABLE t WITH (target_rows_per_fragment = 1)", MaintenanceOperation::kOptimize,
       false},
      {"OPTIMIZE", MaintenanceOperation::kOptimize, true},
      {"VACUUM TABLE t WITH (older_than_seconds = 0)", MaintenanceOperation::kVacuum, false},
      {"VACUUM;", MaintenanceOperation::kVacuum, true},
      {"ANALYZE TABLE t", MaintenanceOperation::kAnalyzeTable, false},
      {"PURGE TABLE t", MaintenanceOperation::kPurge, false},
      {"RESTORE TABLE t", MaintenanceOperation::kRestore, false},
  };
  for (const Case& entry : cases) {
    INFO(entry.sql);
    const auto classification = ClassifyMaintenanceStatement(entry.sql);
    REQUIRE(classification.has_value());
    if (!classification.has_value()) {
      continue;
    }
    REQUIRE((classification->operation == entry.operation));
    REQUIRE((classification->all_tables == entry.all_tables));
  }
  for (const char* const sql : {"SELECT 1", "INSERT INTO t VALUES (1)",
                                "CREATE TABLE t (id BIGINT)", "ANALYZE t", "DROP TABLE t", ""}) {
    INFO(sql);
    REQUIRE_FALSE(ClassifyMaintenanceStatement(sql).has_value());
  }
}

TEST_CASE("maintenance planning trims statements", "[maintenance]") {
  using hyleon::maintenance::BuildMaintenancePlan;
  using hyleon::maintenance::ClassifyMaintenanceStatement;
  const auto classification = ClassifyMaintenanceStatement("  CREATE INDEX idx ON t (id);  ");
  REQUIRE(classification.has_value());
  if (!classification.has_value()) {
    return;
  }
  REQUIRE((classification->statement == "CREATE INDEX idx ON t (id)"));
  const auto plan = BuildMaintenancePlan(*classification, {});
  REQUIRE((plan.statements.size() == 1));
  REQUIRE((plan.statements[0] == "CREATE INDEX idx ON t (id)"));
}

TEST_CASE("bare compaction and vacuum plans fan out over registered tables", "[maintenance]") {
  using hyleon::maintenance::BuildMaintenancePlan;
  using hyleon::maintenance::ClassifyMaintenanceStatement;
  const auto optimize = ClassifyMaintenanceStatement("OPTIMIZE");
  REQUIRE(optimize.has_value());
  if (!optimize.has_value()) {
    return;
  }
  const auto plan = BuildMaintenancePlan(
      *optimize,
      {"\"lake\".\"public\".\"b\"", "\"lake\".\"public\".\"a\"", "\"lake\".\"public\".\"a\""});
  REQUIRE((plan.statements.size() == 2));
  REQUIRE((plan.statements[0] == "OPTIMIZE TABLE \"lake\".\"public\".\"a\""));
  REQUIRE((plan.statements[1] == "OPTIMIZE TABLE \"lake\".\"public\".\"b\""));
  const auto empty = BuildMaintenancePlan(*optimize, {});
  REQUIRE(empty.statements.empty());

  const auto targeted = ClassifyMaintenanceStatement("OPTIMIZE TABLE t");
  REQUIRE(targeted.has_value());
  if (targeted.has_value()) {
    const auto single = BuildMaintenancePlan(*targeted, {"\"lake\".\"public\".\"a\""});
    REQUIRE((single.statements.size() == 1));
    REQUIRE((single.statements[0] == "OPTIMIZE TABLE t"));
  }

  const auto vacuum = ClassifyMaintenanceStatement("VACUUM");
  REQUIRE(vacuum.has_value());
  if (vacuum.has_value()) {
    const auto clean = BuildMaintenancePlan(*vacuum, {"\"lake\".\"public\".\"a\""});
    REQUIRE((clean.statements.size() == 1));
    REQUIRE((clean.statements[0] == "VACUUM TABLE \"lake\".\"public\".\"a\""));
  }
}

TEST_CASE("the maintenance handler inspects direct SQL by operation", "[maintenance]") {
  hyleon::ServerConfig config;
  hyleon::server::EngineRuntime runtime;
  hyleon::maintenance::MaintenanceController disabled(config, runtime, nullptr, nullptr, 0);
  hyleon::server::ServerMaintenanceHandler disabled_handler(disabled);
  REQUIRE_FALSE(disabled_handler.Inspect("OPTIMIZE TABLE t").handled);

  config.serverless.enabled = true;
  hyleon::maintenance::MaintenanceController enabled(config, runtime, nullptr, nullptr, 0);
  hyleon::server::ServerMaintenanceHandler handler(enabled);
  const auto alter = handler.Inspect("ALTER TABLE t ADD COLUMN c BIGINT");
  REQUIRE(alter.handled);
  REQUIRE_FALSE(alter.returns_rows);
  REQUIRE((alter.command_tag == "ALTER TABLE"));
  const auto optimize = handler.Inspect("OPTIMIZE TABLE t");
  REQUIRE(optimize.handled);
  REQUIRE(optimize.returns_rows);
  REQUIRE((optimize.fields.size() == 3));
  REQUIRE((optimize.fields[0].name == "Operation"));
  REQUIRE((optimize.command_tag == "OPTIMIZE"));
  const auto create_index = handler.Inspect("CREATE INDEX idx ON t (id)");
  REQUIRE(create_index.handled);
  REQUIRE((create_index.fields.size() == 3));
  REQUIRE((create_index.fields[0].name == "Mode"));
  const auto analyze = handler.Inspect("ANALYZE TABLE t");
  REQUIRE(analyze.handled);
  REQUIRE((analyze.fields.size() == 7));
  REQUIRE((analyze.fields[3].name == "row_count"));
  REQUIRE_FALSE(handler.Inspect("SELECT 1").handled);
}

TEST_CASE("a worker maintenance task executes SQL and returns its result", "[maintenance]") {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-maintenance-handler-test";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  const std::string config_text =
      "[metadata]\npath = \"" + (directory / "metadata.duckdb").string() + "\"\n" +
      "[engine]\ntemp_directory = \"" + (directory / "tmp").string() + "\"\n";
  const auto config_path = directory / "config.toml";
  {
    std::ofstream config(config_path);
    config << config_text;
  }
  hyleon::ServerConfig config = hyleon::LoadConfigFile(config_path.string());
  hyleon::server::EngineRuntime runtime = hyleon::server::StartEngine(config, false);
  hyleon::server::MaintenanceTaskHandler handler(config, runtime);

  hyleon::coordinator::TaskRecord task;
  task.task_id = "task-1";
  task.task_type = std::string(hyleon::maintenance::kMaintenanceTaskType);
  task.payload = "SELECT 42::BIGINT AS answer";
  const auto result = handler.Execute(task, []() { return false; });
  REQUIRE((result.state == hyleon::coordinator::TaskState::Succeeded));
  REQUIRE((result.result_text == "answer\n42\n"));

  task.payload = "SELECT * FROM missing_maintenance_table_xyz";
  const auto failed = handler.Execute(task, []() { return false; });
  REQUIRE((failed.state == hyleon::coordinator::TaskState::Failed));
  REQUIRE_FALSE(failed.error_message.empty());

  task.task_type = "echo";
  task.payload = "fallback";
  const auto fallback = handler.Execute(task, []() { return false; });
  REQUIRE((fallback.state == hyleon::coordinator::TaskState::Succeeded));
  REQUIRE((fallback.result_text == "fallback"));
}

TEST_CASE("a worker maintenance task observes cancellation", "[maintenance]") {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-maintenance-cancel-test";
  std::filesystem::remove_all(directory);
  std::filesystem::create_directories(directory);
  const std::string config_text =
      "[metadata]\npath = \"" + (directory / "metadata.duckdb").string() + "\"\n" +
      "[engine]\ntemp_directory = \"" + (directory / "tmp").string() + "\"\n";
  const auto config_path = directory / "config.toml";
  {
    std::ofstream config(config_path);
    config << config_text;
  }
  hyleon::ServerConfig config = hyleon::LoadConfigFile(config_path.string());
  hyleon::server::EngineRuntime runtime = hyleon::server::StartEngine(config, false);
  hyleon::server::MaintenanceTaskHandler handler(config, runtime);
  hyleon::coordinator::TaskRecord task;
  task.task_id = "task-cancel";
  task.task_type = std::string(hyleon::maintenance::kMaintenanceTaskType);
  task.payload = "SELECT sum(sin(i::DOUBLE)) FROM range(100000000000) r(i)";
  int checks = 0;
  const auto result = handler.Execute(task, [&]() { return ++checks > 2; });
  REQUIRE((result.state == hyleon::coordinator::TaskState::Cancelled));
}
