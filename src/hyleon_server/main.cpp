#include <unistd.h>
#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <duckdb/common/helper.hpp>
#include <duckdb/common/shared_ptr_ipp.hpp>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/main/config.hpp>
#include <duckdb/main/connection.hpp>
#include <duckdb/main/database.hpp>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "duckdb/common/sql_identifier.hpp"

#include "hyleon/env.hpp"
#include "hyleon_server/config.hpp"
#include "hyleon_server/startup.hpp"
#include "lance_cache_config.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/catalog_compat.hpp"
#include "pgwire/catalog_display.hpp"
#include "pgwire/compatibility_settings.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/security_observability.hpp"
#include "pgwire/server.hpp"
#include "pgwire/server_diagnostics.hpp"

namespace {

volatile std::sig_atomic_t& WakeFd() {
  static volatile std::sig_atomic_t wake_fd = -1;
  return wake_fd;
}

volatile std::sig_atomic_t& StopRequested() {
  static volatile std::sig_atomic_t stop_requested = 0;
  return stop_requested;
}

void HandleStopSignal([[maybe_unused]] int signal_number) {
  StopRequested() = 1;
  const int wake_fd = static_cast<int>(WakeFd());
  if (wake_fd < 0) {
    return;
  }
  const char byte = 1;
  const ssize_t written = ::write(wake_fd, &byte, 1);
  (void)written;
}

bool RunSql(duckdb::Connection& connection, const std::string& sql, std::string& error) {
  const auto result = connection.Query(sql);
  if (hyleon::pgwire::Failed(result.get())) {
    error = hyleon::pgwire::DescribeFailure(result.get()).message;
    return false;
  }
  return true;
}

std::string BuildAttachSql(const hyleon::metadata::CatalogInfo& catalog) {
  return "ATTACH IF NOT EXISTS " + duckdb::SQLString::ToString(catalog.location) + " AS " +
         duckdb::SQLQuotedIdentifier::ToString(catalog.name) +
         " (TYPE LANCE, READ_ONLY false, LANCE_READ_ONLY " +
         std::string(hyleon::pgwire::BoolText(catalog.ReadOnly())) + ", HYLEON_CATALOG_ID " +
         std::to_string(catalog.id) + ");";
}

std::string BuildAdoptCatalogSql(const hyleon::CatalogConfig& catalog) {
  return "CREATE DATABASE IF NOT EXISTS " + duckdb::SQLQuotedIdentifier::ToString(catalog.name) +
         " LOCATION " + duckdb::SQLString::ToString(catalog.location) +
         " WITH (READ_ONLY = " + std::string(hyleon::pgwire::BoolText(catalog.ReadOnly())) +
         (catalog.endpoint.empty()
              ? std::string()
              : ", ENDPOINT = " + duckdb::SQLString::ToString(catalog.endpoint)) +
         ");";
}

std::string BuildGrammarSetupSql(const std::vector<std::string>& extensions) {
  std::string sql = "SET active_grammar_extensions=[";
  for (size_t index = 0; index < extensions.size(); index++) {
    sql += index == 0 ? "" : ", ";
    sql += duckdb::SQLString::ToString(extensions[index]);
  }
  sql += "]";
  return sql;
}

std::vector<std::string> BuildEngineSetupSql(const hyleon::ServerConfig& config) {
  std::vector<std::string> statements;
  statements.emplace_back("SET GLOBAL allow_community_extensions = false");
  statements.push_back("SET GLOBAL hyleon_dynamic_library_path = " +
                       duckdb::SQLString::ToString(config.engine.dynamic_library_path));
  statements.push_back("SET GLOBAL hyleon_default_catalog = " +
                       duckdb::SQLString::ToString(config.default_catalog));
  statements.push_back("SET GLOBAL hyleon_default_storage_location = " +
                       duckdb::SQLString::ToString(config.default_storage_location));
  statements.push_back("SET GLOBAL temp_directory = " +
                       duckdb::SQLString::ToString(config.engine.temp_directory));
  if (!config.engine.memory_limit.empty()) {
    statements.push_back("SET GLOBAL memory_limit = " +
                         duckdb::SQLString::ToString(config.engine.memory_limit));
  }
  if (!config.engine.secret_directory.empty()) {
    statements.push_back("SET GLOBAL secret_directory = " +
                         duckdb::SQLString::ToString(config.engine.secret_directory));
  }
  if (!config.engine.ai_secret.empty()) {
    statements.push_back("SET GLOBAL ai_secret = " +
                         duckdb::SQLString::ToString(config.engine.ai_secret));
  }
  if (!config.engine.ai_model.empty()) {
    statements.push_back("SET GLOBAL ai_model = " +
                         duckdb::SQLString::ToString(config.engine.ai_model));
  }
  if (!config.engine.max_temp_directory_size.empty()) {
    statements.push_back("SET GLOBAL max_temp_directory_size = " +
                         duckdb::SQLString::ToString(config.engine.max_temp_directory_size));
  }
  return statements;
}

std::vector<std::string> BuildMetadataSetupSql(const hyleon::metadata::MetadataConfig& metadata,
                                               const hyleon::TransactionConfig& transaction) {
  return {"SET GLOBAL hyleon_metadata_backend = " +
              duckdb::SQLString::ToString(std::string(hyleon::metadata::NameOf(metadata.backend))),
          "SET GLOBAL hyleon_metadata_path = " + duckdb::SQLString::ToString(metadata.path),
          "SET GLOBAL hyleon_metadata_dsn = " + duckdb::SQLString::ToString(metadata.dsn),
          "SET GLOBAL hyleon_metadata_pool_size = " + std::to_string(metadata.pool_size),
          "SET GLOBAL hyleon_transaction_timeout_seconds = " +
              std::to_string(transaction.transaction_timeout_seconds),
          "SET GLOBAL hyleon_transaction_snapshot_retention_seconds = " +
              std::to_string(transaction.snapshot_retention_seconds),
          "SET GLOBAL hyleon_transaction_gc_task_claim_seconds = " +
              std::to_string(transaction.gc_task_claim_seconds)};
}

std::vector<std::string> BuildCacheSetupSql(const hyleon::CacheConfig& cache) {
  const auto boolean = [](bool value) {
    return value ? std::string("true") : std::string("false");
  };
  return {std::string("SET GLOBAL ") + LANCE_OPTION_WRITER_CACHE_ENABLED + " = " +
              boolean(cache.writer_cache_enabled),
          std::string("SET GLOBAL ") + LANCE_OPTION_WRITER_CACHE_MAX_ENTRIES + " = " +
              std::to_string(cache.writer_cache_max_entries)};
}

void PrintUsage(const char* program) {
  std::cout << "usage: " << program << " [--config PATH] [--print-config] [--version]\n"
            << "\n"
            << "  --config PATH   TOML configuration file (default: $HYLEON_SERVER_CONFIG or"
               " hyleon.toml)\n"
            << "  --print-config  print the effective configuration and exit\n"
            << "  --version       print the Hyleon version and exit\n";
}

struct Arguments {
  std::string config_path;
  bool print_config = false;
};

enum class ArgumentAction : std::uint8_t { kRun, kExitOk, kExitUsage };

ArgumentAction ParseArguments(int argc, char** argv, Arguments& arguments) {
  const auto args = std::span(argv, static_cast<size_t>(argc));
  for (int index = 1; index < argc; index++) {
    const std::string argument = args[static_cast<size_t>(index)];
    if (argument == "--config" && index + 1 < argc) {
      arguments.config_path = args[static_cast<size_t>(++index)];
    } else if (argument == "--print-config") {
      arguments.print_config = true;
    } else if (argument == "--version") {
      std::cout << "hyleon-server " << HYLEON_SERVER_VERSION << "\n";
      return ArgumentAction::kExitOk;
    } else if (argument == "--help" || argument == "-h") {
      PrintUsage(args[0]);
      return ArgumentAction::kExitOk;
    } else {
      hyleon::pgwire::LogServerDiagnostic("unknown argument: ", argument);
      PrintUsage(args[0]);
      return ArgumentAction::kExitUsage;
    }
  }
  if (arguments.config_path.empty()) {
    arguments.config_path = hyleon::env::Read("HYLEON_SERVER_CONFIG").value_or("hyleon.toml");
  }
  return ArgumentAction::kRun;
}

duckdb::shared_ptr<duckdb::DuckDB> OpenEngine(const hyleon::ServerConfig& config) {
  duckdb::DBConfig engine_config;
  hyleon::pgwire::RegisterCompatibilitySettings(engine_config);
  if (!config.engine.require_library_signature) {
    engine_config.SetOptionByName("allow_unsigned_extensions", duckdb::Value::BOOLEAN(true));
  }
  if (config.engine.threads_count > 0) {
    engine_config.options.maximum_threads = static_cast<duckdb::idx_t>(config.engine.threads_count);
    engine_config.options.async_threads =
        config.engine.async_threads_count > 0
            ? static_cast<duckdb::idx_t>(config.engine.async_threads_count)
            : engine_config.options.maximum_threads;
  }
  return duckdb::DuckDB::CreateEmpty(&engine_config);
}

bool RunStatements(duckdb::Connection& connection, const std::vector<std::string>& statements,
                   std::string& error) {
  for (const auto& statement : statements) {
    if (!RunSql(connection, statement, error)) {
      return false;
    }
  }
  return true;
}

bool EnsureTempDirectory(const std::string& directory) {
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error) {
    hyleon::pgwire::LogServerDiagnostic("could not create the temp directory ", directory, ": ",
                                        error.message());
    return false;
  }
  return true;
}

int ConfigureConnection(duckdb::Connection& bootstrap, const hyleon::ServerConfig& config,
                        std::string_view owner) {
  std::string error;
  if (!RunStatements(bootstrap, BuildEngineSetupSql(config), error)) {
    hyleon::pgwire::LogServerDiagnostic("could not configure the query engine: ", error);
    return 1;
  }
  if (!RunStatements(bootstrap, BuildCacheSetupSql(config.cache), error)) {
    hyleon::pgwire::LogServerDiagnostic("could not configure the cache options: ", error);
    return 1;
  }
  if (lance_configure_caches(config.cache.writer_cache_enabled ? 1 : 0,
                             static_cast<uint64_t>(config.cache.writer_cache_max_entries)) != 0) {
    hyleon::pgwire::LogServerDiagnostic("could not configure the Rust cache limits");
    return 1;
  }
  if (!RunStatements(bootstrap, BuildMetadataSetupSql(config.metadata, config.transaction),
                     error)) {
    hyleon::pgwire::LogServerDiagnostic("could not configure the metadata store: ", error);
    return 1;
  }
  if (!hyleon::pgwire::InstallCatalogCompatibility(bootstrap, owner, error)) {
    hyleon::pgwire::LogServerDiagnostic(
        "could not install the PostgreSQL catalog compatibility entries: ", error);
    return 1;
  }
  return 0;
}

int AdoptConfiguredCatalogs(duckdb::Connection& bootstrap, hyleon::ServerConfig& config,
                            hyleon::metadata::MetadataStore& store,
                            std::vector<hyleon::metadata::CatalogInfo>& catalogs,
                            std::vector<std::string>& unserved) {
  config.wire.grammar_extensions = {"physical_ai"};
  if (config.catalogs.empty()) {
    return 0;
  }
  std::string error;
  if (!RunSql(bootstrap, BuildGrammarSetupSql(config.wire.grammar_extensions), error)) {
    hyleon::pgwire::LogServerDiagnostic("could not enable the catalog statements: ", error);
    return 1;
  }
  for (const auto& catalog : config.catalogs) {
    if (!RunSql(bootstrap, BuildAdoptCatalogSql(catalog), error)) {
      hyleon::pgwire::LogServerDiagnostic("could not adopt catalog ", catalog.name, " at ",
                                          catalog.location, ": ", error);
      unserved.push_back(catalog.name + "=" + catalog.location);
    }
  }
  const auto registry =
      hyleon::server::ReadCatalogRegistry([&store] { return store.ListCatalogs(); });
  if (!registry.ok) {
    hyleon::pgwire::LogServerDiagnostic(
        "could not read the catalog registry from the metadata store: ", registry.error);
    return 1;
  }
  catalogs = registry.catalogs;
  return 0;
}

void ReportCatalogDiagnostics(const hyleon::ServerConfig& config,
                              const std::vector<hyleon::metadata::CatalogInfo>& catalogs) {
  const bool default_found =
      config.default_catalog.empty() ||
      std::any_of(catalogs.begin(), catalogs.end(),
                  [&](const auto& catalog) { return catalog.name == config.default_catalog; });
  if (catalogs.empty()) {
    hyleon::pgwire::LogServerDiagnostic(
        "the metadata registry is empty and the configuration declares no catalog; create the "
        "first one with CREATE DATABASE <name> LOCATION '<uri>' or declare it in a [[catalog]] "
        "section");
  } else if (config.default_catalog.empty()) {
    hyleon::pgwire::LogServerDiagnostic(
        catalogs.size(),
        " catalogs are registered but server.default_catalog is empty; unqualified names have no "
        "default catalog");
  } else if (!default_found) {
    hyleon::pgwire::LogServerDiagnostic(
        config.default_catalog,
        " is not a registered catalog; sessions start without a default catalog until it is "
        "created with CREATE DATABASE");
  }
}

std::vector<hyleon::metadata::CatalogInfo> AttachCatalogs(
    duckdb::Connection& bootstrap, const std::vector<hyleon::metadata::CatalogInfo>& catalogs,
    std::vector<std::string>& unserved) {
  std::vector<hyleon::metadata::CatalogInfo> attached;
  std::string error;
  for (const auto& catalog : catalogs) {
    if (!RunSql(bootstrap, BuildAttachSql(catalog), error)) {
      hyleon::pgwire::LogServerDiagnostic("could not attach catalog ", catalog.name, " at ",
                                          catalog.location, ": ", error,
                                          "; serving the other catalogs without it");
      unserved.push_back(catalog.name + "=" + catalog.location);
      continue;
    }
    attached.push_back(catalog);
  }
  return attached;
}

int StartServer(hyleon::pgwire::Server& server) {
  std::string listen_error;
  if (!server.Start(listen_error)) {
    hyleon::pgwire::LogServerDiagnostic(listen_error);
    return 1;
  }
  WakeFd() = server.WakeFd();
  if (std::signal(SIGINT, HandleStopSignal) == SIG_ERR ||
      std::signal(SIGTERM, HandleStopSignal) == SIG_ERR ||
      std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    hyleon::pgwire::LogServerDiagnostic("could not install the signal handlers");
    return 1;
  }
  return 0;
}

void PrintListeningSummary(const hyleon::ServerConfig& config, const hyleon::pgwire::Server& server,
                           const std::vector<hyleon::metadata::CatalogInfo>& attached,
                           const std::vector<std::string>& unserved,
                           const hyleon::server::FunctionRestore& functions) {
  std::cout << "hyleon-server: listening on " << config.wire.host << ":" << server.BoundPort()
            << " metadata=" << hyleon::metadata::NameOf(config.metadata.backend)
            << " default_catalog=" << config.default_catalog << " catalogs=";
  for (size_t index = 0; index < attached.size(); index++) {
    if (index > 0) {
      std::cout << ",";
    }
    std::cout << attached[index].name << "=" << attached[index].location
              << (attached[index].ReadOnly() ? "(read only)" : "");
  }
  std::cout << " functions=" << functions.restored << " functions_disabled=" << functions.disabled
            << " functions_changed=" << functions.changed
            << " functions_skipped=" << functions.skipped << " catalogs_skipped=";
  for (size_t index = 0; index < unserved.size(); index++) {
    if (index > 0) {
      std::cout << ",";
    }
    std::cout << unserved[index];
  }
  std::cout << '\n' << std::flush;
}

int ServeUntilStopped(hyleon::pgwire::Server& server) {
  if (StopRequested() == 0) {
    server.Serve();
  }
  WakeFd() = -1;
  const bool drained = server.Stop();
  if (!drained) {
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(0);
  }
  return 0;
}

void ReportStartupFailure(std::string_view stage) {
  hyleon::pgwire::LogServerDiagnostic(
      stage, ": ", hyleon::pgwire::DescribeCaughtException("the operation gave no reason").message);
}

int RunServer(hyleon::ServerConfig& config) {
  duckdb::shared_ptr<duckdb::DuckDB> database;
  try {
    database = OpenEngine(config);
  } catch (...) {
    ReportStartupFailure("could not open the query engine");
    return 1;
  }
  duckdb::Connection bootstrap(*database);

  std::shared_ptr<hyleon::metadata::MetadataStore> store;
  std::vector<hyleon::metadata::CatalogInfo> catalogs;
  std::vector<std::string> unserved;
  try {
    store = std::shared_ptr<hyleon::metadata::MetadataStore>(
        hyleon::metadata::CreateMetadataStore(config.metadata));
    const int64_t previous_version = store->Initialize();
    const bool roles_empty = store->ListRoles().empty();
    hyleon::pgwire::LogMetadataStartup(previous_version, hyleon::metadata::kMetadataSchemaVersion,
                                       roles_empty);
    std::weak_ptr<hyleon::metadata::MetadataStore> weak_store = store;
    hyleon::pgwire::SetSecurityCountsProvider([weak_store]() {
      hyleon::pgwire::SecurityCounts counts;
      const auto locked = weak_store.lock();
      if (locked) {
        counts.roles = static_cast<int64_t>(locked->ListRoles().size());
        counts.role_members = locked->CountRoleMembers();
        counts.privileges = locked->CountPrivileges();
      }
      return counts;
    });
    catalogs = store->ListCatalogs();
  } catch (...) {
    ReportStartupFailure("could not open the metadata store");
    return 1;
  }

  hyleon::server::BootstrapInput bootstrap_input;
  bootstrap_input.role = config.bootstrap_role;
  bootstrap_input.password_file = config.bootstrap_password_file;
  bootstrap_input.legacy_user = config.legacy_auth_user;
  bootstrap_input.legacy_password = config.legacy_auth_password;
  bootstrap_input.require_password = config.wire.auth == hyleon::pgwire::AuthMethod::SCRAM;
  const hyleon::server::BootstrapOutcome bootstrap_outcome =
      hyleon::server::BootstrapSuperuser(*store, bootstrap_input);
  if (!bootstrap_outcome.ok) {
    hyleon::pgwire::LogServerDiagnostic("could not prepare the bootstrap role: ",
                                        bootstrap_outcome.error);
    return 1;
  }
  config.wire.role_lookup =
      [store](std::string_view name) -> std::optional<hyleon::pgwire::LoginRole> {
    hyleon::metadata::RoleInfo role;
    if (!store->GetRole(std::string(name), role) || !role.can_login) {
      return std::nullopt;
    }
    return hyleon::pgwire::LoginRole{role.id, role.name, role.superuser, role.password_verifier};
  };

  if (!EnsureTempDirectory(config.engine.temp_directory)) {
    return 1;
  }
  hyleon::pgwire::SetCatalogDisplaySource(hyleon::pgwire::CreateMetadataCatalogDisplaySource());
  if (ConfigureConnection(bootstrap, config, bootstrap_outcome.role_name) != 0) {
    return 1;
  }
  if (AdoptConfiguredCatalogs(bootstrap, config, *store, catalogs, unserved) != 0) {
    return 1;
  }
  if (bootstrap_outcome.role_id > 0) {
    try {
      (void)store->ClaimUnownedObjects(bootstrap_outcome.role_id);
    } catch (const std::exception& error) {
      hyleon::pgwire::LogServerDiagnostic("could not claim unowned catalog objects: ",
                                          error.what());
      return 1;
    }
  }

  if (config.default_catalog.empty() && catalogs.size() == 1) {
    config.default_catalog = catalogs.front().name;
  }
  ReportCatalogDiagnostics(config, catalogs);

  const auto attached = AttachCatalogs(bootstrap, catalogs, unserved);

  const auto session_catalog =
      hyleon::server::SelectSessionCatalog(config.default_catalog, attached);
  if (!session_catalog.error.empty()) {
    hyleon::pgwire::LogServerDiagnostic(session_catalog.error);
  }
  config.wire.catalog = session_catalog.name;
  config.wire.max_streaming_buffer_size = config.engine.max_streaming_buffer_size;

  const auto functions = hyleon::server::RestoreFunctionLibrary(bootstrap);
  if (!functions.ok) {
    hyleon::pgwire::LogServerDiagnostic("could not restore the function library: ",
                                        functions.error);
    return 1;
  }

  hyleon::pgwire::Server server(database, config.wire);
  if (StartServer(server) != 0) {
    return 1;
  }
  PrintListeningSummary(config, server, attached, unserved, functions);
  return ServeUntilStopped(server);
}

}

int main(int argc, char** argv) {
  Arguments arguments;
  const ArgumentAction action = ParseArguments(argc, argv, arguments);
  if (action == ArgumentAction::kExitOk) {
    return 0;
  }
  if (action == ArgumentAction::kExitUsage) {
    return 2;
  }
  hyleon::ServerConfig config;
  try {
    config = hyleon::LoadConfigFile(arguments.config_path);
  } catch (...) {
    ReportStartupFailure("could not load the configuration");
    return 2;
  }
  if (arguments.print_config) {
    std::cout << hyleon::RenderConfig(config);
    return 0;
  }
  return RunServer(config);
}
