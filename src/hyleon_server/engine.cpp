#include "hyleon_server/engine.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <optional>
#include <sstream>
#include <system_error>
#include <utility>

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"

#include "lance_cache_config.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/catalog_compat.hpp"
#include "pgwire/catalog_display.hpp"
#include "pgwire/compatibility_settings.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/security_observability.hpp"
#include "pgwire/server.hpp"
#include "pgwire/server_diagnostics.hpp"
#include "pgwire/sql_quote.hpp"

namespace hyleon::server {

namespace {

bool RunSql(duckdb::Connection& connection, const std::string& sql, std::string& error) {
  const auto result = connection.Query(sql);
  if (hyleon::pgwire::Failed(result.get())) {
    error = hyleon::pgwire::DescribeFailure(result.get()).message;
    return false;
  }
  return true;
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

std::string BuildAttachSql(const metadata::CatalogInfo& catalog) {
  return "ATTACH IF NOT EXISTS " + duckdb::SQLString::ToString(catalog.location) + " AS " +
         duckdb::SQLQuotedIdentifier::ToString(catalog.name) +
         " (TYPE LANCE, READ_ONLY false, LANCE_READ_ONLY " +
         std::string(hyleon::pgwire::BoolText(catalog.ReadOnly())) + ", HYLEON_CATALOG_ID " +
         std::to_string(catalog.id) + ");";
}

std::string BuildAdoptCatalogSql(const CatalogConfig& catalog) {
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

std::vector<std::string> BuildEngineSetupSql(const ServerConfig& config) {
  std::vector<std::string> statements;
  statements.emplace_back("SET GLOBAL allow_community_extensions = false");
  statements.emplace_back("SET GLOBAL enable_global_s3_configuration = false");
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

std::vector<std::string> BuildMetadataSetupSql(const metadata::MetadataConfig& metadata,
                                               const TransactionConfig& transaction) {
  return {"SET GLOBAL hyleon_metadata_backend = " +
              duckdb::SQLString::ToString(std::string(metadata::NameOf(metadata.backend))),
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

std::vector<std::string> BuildCacheSetupSql(const CacheConfig& cache) {
  const auto boolean = [](bool value) {
    return value ? std::string("true") : std::string("false");
  };
  return {std::string("SET GLOBAL ") + LANCE_OPTION_WRITER_CACHE_ENABLED + " = " +
              boolean(cache.writer_cache_enabled),
          std::string("SET GLOBAL ") + LANCE_OPTION_WRITER_CACHE_MAX_ENTRIES + " = " +
              std::to_string(cache.writer_cache_max_entries)};
}

std::vector<std::string> BuildObjectStorageSetupSql(const ObjectStorageConfig& object_storage) {
  std::vector<std::pair<std::string, std::string>> options;
  if (!object_storage.access_key_id.empty()) {
    options.emplace_back("access_key_id", object_storage.access_key_id);
  }
  if (!object_storage.secret_access_key.empty()) {
    options.emplace_back("secret_access_key", object_storage.secret_access_key);
  }
  if (!object_storage.session_token.empty()) {
    options.emplace_back("session_token", object_storage.session_token);
  }
  if (!object_storage.region.empty()) {
    options.emplace_back("region", object_storage.region);
  }
  if (!object_storage.endpoint_url.empty()) {
    options.emplace_back("endpoint", object_storage.endpoint_url);
  }
  options.emplace_back("virtual_hosted_style_request",
                        object_storage.path_style_access ? "false" : "true");
  if (object_storage.allow_http) {
    options.emplace_back("allow_http", "true");
  }
  if (options.size() == 1) {
    return {};
  }
  std::string sql = "CREATE OR REPLACE SECRET hyleon_object_storage "
                    "(TYPE lance, PROVIDER config";
  for (const auto& option : options) {
    sql += ", " + option.first + " " + duckdb::SQLString::ToString(option.second);
  }
  sql += ")";
  std::string s3_sql = "CREATE OR REPLACE SECRET hyleon_object_storage_s3 (TYPE s3";
  if (!object_storage.access_key_id.empty()) {
    s3_sql += ", KEY_ID " + duckdb::SQLString::ToString(object_storage.access_key_id);
  }
  if (!object_storage.secret_access_key.empty()) {
    s3_sql += ", SECRET " + duckdb::SQLString::ToString(object_storage.secret_access_key);
  }
  if (!object_storage.session_token.empty()) {
    s3_sql += ", SESSION_TOKEN " + duckdb::SQLString::ToString(object_storage.session_token);
  }
  if (!object_storage.region.empty()) {
    s3_sql += ", REGION " + duckdb::SQLString::ToString(object_storage.region);
  }
  if (!object_storage.endpoint_url.empty()) {
    s3_sql += ", ENDPOINT " + duckdb::SQLString::ToString(object_storage.endpoint_url);
  }
  s3_sql += ", URL_STYLE " +
            duckdb::SQLString::ToString(object_storage.path_style_access ? "path" : "vhost");
  if (object_storage.allow_http) {
    s3_sql += ", USE_SSL false";
  }
  s3_sql += ")";
  return {std::move(sql), std::move(s3_sql)};
}

duckdb::shared_ptr<duckdb::DuckDB> OpenEngine(const ServerConfig& config) {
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

void ConfigureConnection(duckdb::Connection& bootstrap, const ServerConfig& config,
                         std::string_view owner) {
  std::string error;
  if (!RunStatements(bootstrap, BuildEngineSetupSql(config), error)) {
    throw std::runtime_error("could not configure the query engine: " + error);
  }
  if (!RunStatements(bootstrap, BuildObjectStorageSetupSql(config.object_storage), error)) {
    throw std::runtime_error("could not configure the object storage: " + error);
  }
  if (!RunStatements(bootstrap, BuildCacheSetupSql(config.cache), error)) {
    throw std::runtime_error("could not configure the cache options: " + error);
  }
  if (lance_configure_caches(config.cache.writer_cache_enabled ? 1 : 0,
                             static_cast<uint64_t>(config.cache.writer_cache_max_entries)) != 0) {
    throw std::runtime_error("could not configure the Rust cache limits");
  }
  if (!RunStatements(bootstrap, BuildMetadataSetupSql(config.metadata, config.transaction),
                     error)) {
    throw std::runtime_error("could not configure the metadata store: " + error);
  }
  if (!hyleon::pgwire::InstallCatalogCompatibility(bootstrap, owner, error,
                                                   config.wire.server_version)) {
    throw std::runtime_error("could not install the PostgreSQL catalog compatibility entries: " +
                             error);
  }
}

void AdoptConfiguredCatalogs(duckdb::Connection& bootstrap, ServerConfig& config,
                             metadata::MetadataStore& store,
                             std::vector<metadata::CatalogInfo>& catalogs,
                             std::vector<std::string>& unserved) {
  config.wire.grammar_extensions = {"physical_ai"};
  if (config.catalogs.empty()) {
    return;
  }
  std::string error;
  if (!RunSql(bootstrap, BuildGrammarSetupSql(config.wire.grammar_extensions), error)) {
    throw std::runtime_error("could not enable the catalog statements: " + error);
  }
  for (const auto& catalog : config.catalogs) {
    if (!RunSql(bootstrap, BuildAdoptCatalogSql(catalog), error)) {
      hyleon::pgwire::LogServerDiagnostic("could not adopt catalog ", catalog.name, " at ",
                                          catalog.location, ": ", error);
      unserved.push_back(catalog.name + "=" + catalog.location);
    }
  }
  const auto registry = ReadCatalogRegistry([&store] { return store.ListCatalogs(); });
  if (!registry.ok) {
    throw std::runtime_error("could not read the catalog registry from the metadata store: " +
                             registry.error);
  }
  catalogs = registry.catalogs;
}

void ReportCatalogDiagnostics(const ServerConfig& config,
                              const std::vector<metadata::CatalogInfo>& catalogs) {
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

std::vector<metadata::CatalogInfo> AttachCatalogs(
    duckdb::Connection& bootstrap, const std::vector<metadata::CatalogInfo>& catalogs,
    std::vector<std::string>& unserved) {
  std::vector<metadata::CatalogInfo> attached;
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

}

EngineRuntime StartEngine(ServerConfig& config, bool adopt_configured_catalogs) {
  EngineRuntime runtime;
  try {
    runtime.database = OpenEngine(config);
  } catch (...) {
    throw EngineStartupError(
        "could not open the query engine: " +
        hyleon::pgwire::DescribeCaughtException("the operation gave no reason").message);
  }
  duckdb::Connection bootstrap(*runtime.database);

  std::vector<metadata::CatalogInfo> catalogs;
  try {
    runtime.store =
        std::shared_ptr<metadata::MetadataStore>(metadata::CreateMetadataStore(config.metadata));
    const int64_t previous_version = runtime.store->Initialize();
    const bool roles_empty = runtime.store->ListRoles().empty();
    hyleon::pgwire::LogMetadataStartup(previous_version, metadata::kMetadataSchemaVersion,
                                       roles_empty);
    catalogs = runtime.store->ListCatalogs();
  } catch (...) {
    throw EngineStartupError(
        "could not open the metadata store: " +
        hyleon::pgwire::DescribeCaughtException("the operation gave no reason").message);
  }

  BootstrapInput bootstrap_input;
  bootstrap_input.role = config.bootstrap_role;
  bootstrap_input.password_file = config.bootstrap_password_file;
  bootstrap_input.legacy_user = config.legacy_auth_user;
  bootstrap_input.legacy_password = config.legacy_auth_password;
  bootstrap_input.require_password = config.wire.auth == hyleon::pgwire::AuthMethod::SCRAM;
  const BootstrapOutcome bootstrap_outcome = BootstrapSuperuser(*runtime.store, bootstrap_input);
  if (!bootstrap_outcome.ok) {
    throw EngineStartupError("could not prepare the bootstrap role: " + bootstrap_outcome.error);
  }
  config.wire.role_lookup =
      [store = runtime.store](std::string_view name) -> std::optional<hyleon::pgwire::LoginRole> {
    metadata::RoleInfo role;
    if (!store->GetRole(std::string(name), role) || !role.can_login) {
      return std::nullopt;
    }
    return hyleon::pgwire::LoginRole{role.id, role.name, role.superuser, role.password_verifier};
  };

  if (!EnsureTempDirectory(config.engine.temp_directory)) {
    throw EngineStartupError("could not create the temp directory");
  }
  hyleon::pgwire::SetCatalogDisplaySource(hyleon::pgwire::CreateMetadataCatalogDisplaySource());
  try {
    ConfigureConnection(bootstrap, config, bootstrap_outcome.role_name);
  } catch (const std::exception& error) {
    throw EngineStartupError(error.what());
  }

  std::vector<std::string> unserved;
  if (adopt_configured_catalogs) {
    try {
      AdoptConfiguredCatalogs(bootstrap, config, *runtime.store, catalogs, unserved);
    } catch (const std::exception& error) {
      throw EngineStartupError(error.what());
    }
  } else {
    config.wire.grammar_extensions = {"physical_ai"};
  }

  if (bootstrap_outcome.role_id > 0) {
    try {
      (void)runtime.store->ClaimUnownedObjects(bootstrap_outcome.role_id);
    } catch (const std::exception& error) {
      throw EngineStartupError("could not claim unowned catalog objects: " +
                               std::string(error.what()));
    }
  }

  if (config.default_catalog.empty() && catalogs.size() == 1) {
    config.default_catalog = catalogs.front().name;
  }
  ReportCatalogDiagnostics(config, catalogs);

  runtime.attached = AttachCatalogs(bootstrap, catalogs, unserved);

  const auto session_catalog = SelectSessionCatalog(config.default_catalog, runtime.attached);
  if (!session_catalog.error.empty()) {
    hyleon::pgwire::LogServerDiagnostic(session_catalog.error);
  }
  config.wire.catalog = session_catalog.name;
  config.wire.max_streaming_buffer_size = config.engine.max_streaming_buffer_size;
  runtime.session_catalog = session_catalog.name;

  runtime.functions = RestoreFunctionLibrary(bootstrap);
  if (!runtime.functions.ok) {
    throw EngineStartupError("could not restore the function library: " + runtime.functions.error);
  }
  runtime.unserved = std::move(unserved);
  return runtime;
}

std::unique_ptr<duckdb::Connection> OpenSessionConnection(const EngineRuntime& runtime,
                                                          const ServerConfig& config,
                                                          std::string_view catalog) {
  auto connection = std::make_unique<duckdb::Connection>(*runtime.database);
  std::string error;
  if (!config.wire.grammar_extensions.empty()) {
    if (!RunSql(*connection, BuildGrammarSetupSql(config.wire.grammar_extensions), error)) {
      throw std::runtime_error("could not enable the grammar extensions: " + error);
    }
  }
  const std::string selected = catalog.empty() ? config.wire.catalog : std::string(catalog);
  if (!selected.empty()) {
    if (!RunSql(*connection, "USE " + duckdb::SQLQuotedIdentifier::ToString(selected), error)) {
      throw std::runtime_error("could not switch to catalog \"" + selected + "\": " + error);
    }
  }
  return connection;
}

std::vector<std::string> ListRegisteredTables(metadata::MetadataStore& store,
                                              const std::string& catalog_name) {
  std::vector<std::string> tables;
  if (catalog_name.empty()) {
    return tables;
  }
  metadata::CatalogInfo catalog;
  if (!store.GetCatalog(catalog_name, catalog) || catalog.deleted) {
    return tables;
  }
  for (const auto& schema : store.ListSchemas(catalog.id)) {
    if (schema.deleted) {
      continue;
    }
    for (const auto& table : store.ListTables(schema.id)) {
      if (table.deleted) {
        continue;
      }
      tables.push_back(hyleon::pgwire::QuoteDoubleQuoted(catalog.name) + "." +
                       hyleon::pgwire::QuoteDoubleQuoted(schema.name) + "." +
                       hyleon::pgwire::QuoteDoubleQuoted(table.name));
    }
  }
  return tables;
}

}
