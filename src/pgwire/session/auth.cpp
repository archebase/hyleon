#include <duckdb.h>
#include "hyleon/pgwire/session.hpp"

#include <cctype>
#include <cstddef>
#include <duckdb/catalog/catalog_entry.hpp>
#include <duckdb/common/enums/catalog_type.hpp>
#include <duckdb/common/enums/on_entry_not_found.hpp>
#include <duckdb/common/enums/statement_type.hpp>
#include <duckdb/common/exception.hpp>
#include <duckdb/common/optional_ptr.hpp>
#include <duckdb/common/shared_ptr_ipp.hpp>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types.hpp>
#include <duckdb/common/vector.hpp>
#include <duckdb/main/client_data.hpp>
#include <duckdb/main/connection.hpp>
#include <duckdb/main/database.hpp>
#include <duckdb/main/prepared_statement_data.hpp>
#include <duckdb/parser/constraint.hpp>
#include <duckdb/parser/qualified_name.hpp>
#include <duckdb/transaction/meta_transaction.hpp>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../detail/session_settings.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/execution/operator/helper/physical_prepare.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/copy_query_node.hpp"
#include "duckdb/parser/query_node/cte_node.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/query_node/statement_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/pragma_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/scram.hpp"
#include "hyleon/pgwire/session_identity.hpp"
#include "hyleon/pgwire/values.hpp"

using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {

namespace {

std::optional<FailureReport> ApplyStartupTimezone(
    duckdb::Connection& connection, const std::string& timezone,
    std::map<std::string, std::string, std::less<>>& settings) {
  auto applied = connection.Query(SetTimeZoneSql(timezone));
  if (Failed(applied.get())) {
    return DescribeFailure(applied.get());
  }
  auto current = connection.Query("SELECT current_setting('TimeZone')");
  if (Failed(current.get())) {
    return DescribeFailure(current.get());
  }
  if (current->RowCount() == 0) {
    return DescribeFailure("the session TimeZone could not be read back");
  }
  settings["TimeZone"] = FirstValue(*current).ToString();
  return std::nullopt;
}

std::string StartupSettingValue(const SettingDefinition& definition, const SessionOptions& options,
                                const std::string& application_name) {
  switch (definition.default_kind) {
    case SettingDefault::ApplicationName:
      return application_name;
    case SettingDefault::TimeZone:
      return options.timezone;
    case SettingDefault::ServerVersion:
      return options.server_version;
    case SettingDefault::SessionUser:
      return options.user;
    case SettingDefault::Superuser:
      return options.superuser ? "on" : "off";
    case SettingDefault::ScramIterations:
      return std::to_string(ScramIterations());
    case SettingDefault::ServerVersionNum:
      return std::to_string(ParseServerVersionNum(options.server_version));
    case SettingDefault::Literal:
      break;
  }
  return std::string(definition.literal_default);
}

void PopulateStartupSettings(std::map<std::string, std::string, std::less<>>& settings,
                             const SessionOptions& options, const std::string& application_name) {
  for (const auto& definition : SessionSettings()) {
    settings[std::string(definition.name)] =
        StartupSettingValue(definition, options, application_name);
  }
}

std::optional<FailureReport> ReportedServerVersion(duckdb::Connection& connection,
                                                   const SessionOptions& options,
                                                   std::string& reported) {
  auto engine_version = connection.Query("SELECT version()");
  if (Failed(engine_version.get())) {
    return DescribeFailure(engine_version.get());
  }
  if (engine_version->RowCount() == 0) {
    return DescribeFailure("the engine version could not be read");
  }
  const std::string base =
      options.server_version.empty() ? std::string("16.0") : options.server_version;
  reported = "PostgreSQL " + base + " (Hyleon " + FirstValue(*engine_version).ToString() + ")";
  return std::nullopt;
}

std::string GrammarExtensionsSql(const std::vector<std::string>& extensions) {
  std::string sql = "SET active_grammar_extensions=[";
  for (size_t index = 0; index < extensions.size(); index++) {
    if (index > 0) {
      sql += ", ";
    }
    sql += duckdb::SQLString::ToString(extensions[index]);
  }
  sql += "]";
  return sql;
}

std::string JoinSettingList(std::string_view value) {
  std::vector<std::string> elements;
  if (!SplitSettingList(value, elements)) {
    return std::string(value);
  }
  return EncodeSettingList(elements);
}

std::optional<FailureReport> AvailableDatabases(duckdb::Connection& connection,
                                                std::string& summary) {
  auto result = connection.Query(
      "SELECT string_agg(database_name, ', ' ORDER BY database_name) FROM duckdb_databases()");
  if (Failed(result.get())) {
    return DescribeFailure(result.get());
  }
  auto chunk = result->Fetch();
  if (!chunk || chunk->size() == 0) {
    summary = "no database of that name is served";
    return std::nullopt;
  }
  const auto names = chunk->GetValue(0, 0).ToString();
  summary = names.empty() ? "no database of that name is served" : "available databases: " + names;
  return std::nullopt;
}

}

Session::Session(duckdb::shared_ptr<duckdb::DuckDB> database, SessionOptions options)
    : database_(std::move(database)), connection_(*database_), options_(std::move(options)) {}

Session::~Session() = default;

bool Session::Start(const std::string& application_name, MessageSink& sink) {
  PopulateStartupSettings(settings_, options_, application_name);

  if (!options_.timezone.empty()) {
    const std::optional<FailureReport> failure =
        ApplyStartupTimezone(connection_, options_.timezone, settings_);
    if (failure.has_value()) {
      ReportFatal(*failure, sink);
      return false;
    }
  }
  SyncStartupSessionSettings();

  if (!options_.max_streaming_buffer_size.empty()) {
    const std::string sql = "SET max_streaming_buffer_size = " +
                            duckdb::SQLString::ToString(options_.max_streaming_buffer_size);
    if (!RunStartupSql(sql, sink)) {
      return false;
    }
  }

  if (!ApplyStartupMacros(sink)) {
    return false;
  }
  if (!SelectStartupCatalog(sink)) {
    return false;
  }
  if (!ApplyStartupOptions(sink)) {
    return false;
  }

  defaults_ = settings_;
  ::hyleon::pgwire::InstallSessionIdentity(*connection_.context, options_.role_id, options_.user,
                                           options_.superuser);
  return true;
}

bool Session::ApplyStartupMacros(MessageSink& sink) {
  if (!options_.user.empty()) {
    const std::string identity = duckdb::SQLString::ToString(options_.user);
    for (const char* const name : {"current_user", "current_role", "session_user"}) {
      const std::string sql =
          std::string("CREATE OR REPLACE TEMPORARY MACRO ") + name + "() AS " + identity;
      if (!RunStartupSql(sql, sink)) {
        return false;
      }
    }
  }

  {
    std::string reported_version;
    const std::optional<FailureReport> failure =
        ReportedServerVersion(connection_, options_, reported_version);
    if (failure.has_value()) {
      ReportFatal(*failure, sink);
      return false;
    }
    auto result = connection_.Query("CREATE OR REPLACE TEMPORARY MACRO version() AS " +
                                    duckdb::SQLString::ToString(reported_version));
    if (Failed(result.get())) {
      ReportFatal(DescribeFailure(result.get(), "statement failed"), sink);
      return false;
    }
  }

  if (!options_.grammar_extensions.empty()) {
    auto result = connection_.Query(GrammarExtensionsSql(options_.grammar_extensions));
    if (Failed(result.get())) {
      ReportFatal(DescribeFailure(result.get(), "statement failed"), sink);
      return false;
    }
  }
  return true;
}

bool Session::SelectStartupCatalog(MessageSink& sink) {
  const bool maintenance = EqualFold(options_.requested_catalog, "postgres");
  const std::string catalog = options_.requested_catalog.empty() || maintenance
                                  ? options_.catalog
                                  : options_.requested_catalog;
  if (catalog.empty()) {
    return true;
  }
  const std::string sql = EqualFold(catalog, "system")
                              ? "SET search_path = 'system.pg_catalog'"
                              : "USE " + duckdb::SQLQuotedIdentifier::ToString(catalog);
  auto result = connection_.Query(sql);
  if (Failed(result.get())) {
    if (result == nullptr) {
      ReportFatal(DescribeFailure("could not switch to database \"" + catalog + "\""), sink);
      return false;
    }
    const std::string message = result->GetErrorObject().Message();
    if (result->GetErrorType() != duckdb::ExceptionType::CATALOG) {
      ReportFatal(message, result->GetErrorType(), sink);
      return false;
    }
    if (!maintenance) {
      std::string databases;
      const std::optional<FailureReport> failure = AvailableDatabases(connection_, databases);
      if (failure.has_value()) {
        ReportFatal(*failure, sink);
        return false;
      }
      ReportFatal(sqlstate::kInvalidCatalogName,
                  "database \"" + catalog + "\" does not exist; " + databases, sink);
      return false;
    }
  }
  return true;
}

bool Session::ApplyStartupOptions(MessageSink& sink) {
  for (const auto& option : options_.startup_options) {
    const std::string_view canonical = CanonicalSetting(option.first);
    if (!canonical.empty()) {
      const SettingDefinition* const definition = FindSetting(canonical);
      std::string failure_sqlstate;
      std::string failure_message;
      if (definition == nullptr || !ContextAllowsSetting(*definition, SessionIsSuperuser(),
                                                         failure_sqlstate, failure_message)) {
        if (definition == nullptr) {
          failure_sqlstate = std::string(sqlstate::kCannotChangeRuntimeParam);
          failure_message = "parameter \"" + option.first + "\" cannot be changed";
        }
        ReportFatal(failure_sqlstate, failure_message, sink);
        return false;
      }
      if (!ApplySessionSetting(canonical, option.second, sink)) {
        return false;
      }
      continue;
    }
    std::string value = option.second;
    if (IsListValuedSetting(option.first)) {
      value = JoinSettingList(value);
    }
    if (!RunStartupSql("SET " + duckdb::SQLQuotedIdentifier::ToString(option.first) + "=" +
                           duckdb::SQLString::ToString(value),
                       sink)) {
      return false;
    }
  }
  return true;
}

void Session::AppendStartupParameters(Buffer& out) const {
  for (const auto& definition : ReportedSettings()) {
    const auto entry = settings_.find(definition.name);
    AppendParameterStatus(
        out, {definition.name, entry == settings_.end() ? std::string_view() : entry->second});
  }
}

bool Session::RunStartupSql(const std::string& sql, MessageSink& sink) {
  auto result = connection_.Query(sql);
  if (Failed(result.get())) {
    ReportFatal(DescribeFailure(result.get()), sink);
    return false;
  }
  return true;
}

}
