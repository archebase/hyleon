#include "hyleon_server/config.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <toml++/toml.hpp>
#include <type_traits>
#include <utility>

#include <vector>

#include "duckdb/common/string_util.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/numeric_text.hpp"
#include "pgwire/server.hpp"
#include "pgwire/temp_file.hpp"
#include "pgwire/uri.hpp"

namespace hyleon {

namespace {

std::string DescribeParseError(const std::string& path, const toml::parse_error& error) {
  return duckdb::StringUtil::Format("%s:%u:%u: %s", path, error.source().begin.line,
                                    error.source().begin.column, std::string(error.description()));
}

std::string Name(std::string_view value) {
  return std::string(value);
}

std::string KeyLabel(std::string_view section, std::string_view key) {
  return Name(section) + "." + Name(key);
}

pgwire::AuthMethod ParseAuthMethod(std::string_view value, const std::string& path) {
  if (value == config_value::kTrust) {
    return pgwire::AuthMethod::Trust;
  }
  if (value == config_value::kScramSha256) {
    return pgwire::AuthMethod::SCRAM;
  }
  throw std::runtime_error(duckdb::StringUtil::Format(
      "%s: %s must be one of %s, %s", path, KeyLabel(config_key::kAuth, config_key::kAuthMethod),
      Name(config_value::kTrust), Name(config_value::kScramSha256)));
}

const char* AuthMethodName(pgwire::AuthMethod method) {
  switch (method) {
    case pgwire::AuthMethod::SCRAM:
      return config_value::kScramSha256.data();
    case pgwire::AuthMethod::Trust:
    default:
      return config_value::kTrust.data();
  }
}

template <class T>
const char* TypeLabel() {
  if constexpr (std::is_same_v<T, std::string>) {
    return "a string";
  } else if constexpr (std::is_same_v<T, bool>) {
    return "a boolean";
  } else {
    return "an integer";
  }
}

template <class T>
void Assign(const toml::table& table, std::string_view section, std::string_view key, T& target,
            const std::string& path) {
  const toml::node* const node = table[key].node();
  if (node == nullptr) {
    return;
  }
  if (auto value = node->value_exact<T>()) {
    target = *value;
    return;
  }
  throw std::runtime_error(duckdb::StringUtil::Format("%s: %s must be %s", path,
                                                      KeyLabel(section, key), TypeLabel<T>()));
}

std::optional<int64_t> IntegerValue(const toml::table& table, std::string_view section,
                                    std::string_view key, const std::string& path) {
  const toml::node* const node = table[key].node();
  if (node == nullptr) {
    return std::nullopt;
  }
  const auto* value = node->as_integer();
  if (value == nullptr) {
    throw std::runtime_error(
        duckdb::StringUtil::Format("%s: %s must be an integer", path, KeyLabel(section, key)));
  }
  return value->get();
}

template <class T>
void AssignInRange(const toml::table& table, std::string_view section, std::string_view key,
                   T& target, int64_t minimum, int64_t maximum, const std::string& path) {
  const auto value = IntegerValue(table, section, key, path);
  if (!value) {
    return;
  }
  if (*value < minimum || *value > maximum) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: %s must be between %s and %s", path, KeyLabel(section, key),
        std::to_string(minimum).c_str(), std::to_string(maximum).c_str()));
  }
  target = static_cast<T>(*value);
}

template <class T>
void AssignAtLeast(const toml::table& table, std::string_view section, std::string_view key,
                   T& target, int64_t minimum, std::string_view requirement,
                   const std::string& path) {
  const auto value = IntegerValue(table, section, key, path);
  if (!value) {
    return;
  }
  if (*value < minimum) {
    throw std::runtime_error(duckdb::StringUtil::Format("%s: %s %s", path, KeyLabel(section, key),
                                                        std::string(requirement)));
  }
  constexpr auto kMaximum = static_cast<int64_t>(std::numeric_limits<T>::max());
  if (*value > kMaximum) {
    throw std::runtime_error(duckdb::StringUtil::Format("%s: %s must be at most %lld", path,
                                                        KeyLabel(section, key), kMaximum));
  }
  target = static_cast<T>(*value);
}

template <class T>
void AssignPositive(const toml::table& table, std::string_view section, std::string_view key,
                    T& target, const std::string& path) {
  AssignAtLeast(table, section, key, target, 1, "must be positive", path);
}

template <class T>
void AssignNonNegative(const toml::table& table, std::string_view section, std::string_view key,
                       T& target, const std::string& path) {
  AssignAtLeast(table, section, key, target, 0, "must not be negative", path);
}

constexpr int64_t kMaximumEngineThreads = 4096;

std::string ThreadCountMessage(std::string_view key, const std::string& path) {
  return duckdb::StringUtil::Format("%s: %s must be a quoted positive integer between 1 and %d",
                                    path, KeyLabel(config_key::kEngine, key),
                                    static_cast<int>(kMaximumEngineThreads));
}

std::string AssignThreadCount(const toml::table& table, std::string_view key, int64_t& count,
                              const std::string& path) {
  const toml::node* const node = table[key].node();
  if (node == nullptr) {
    return {};
  }
  const auto* text = node->as_string();
  if (text == nullptr) {
    throw std::runtime_error(ThreadCountMessage(key, path));
  }
  const std::string& value = text->get();
  if (value.empty()) {
    return value;
  }
  int32_t parsed = 0;
  if (!pgwire::ParseDecimalInteger(value, parsed) || parsed <= 0 ||
      parsed > kMaximumEngineThreads) {
    throw std::runtime_error(ThreadCountMessage(key, path));
  }
  count = parsed;
  return value;
}

std::string KeyList(std::span<const std::string_view> keys) {
  std::string out;
  for (size_t index = 0; index < keys.size(); index++) {
    out += index == 0 ? "" : ", ";
    out += std::string(keys[index]);
  }
  return out;
}

void RejectUnknownKeys(const toml::table& table, std::string_view section,
                       std::span<const std::string_view> known, const std::string& path) {
  for (const auto& [key, value] : table) {
    (void)value;
    const std::string_view name = key.str();
    if (std::find(known.begin(), known.end(), name) != known.end()) {
      continue;
    }
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: unknown key %s%s%s (expected one of: %s)", path, Name(section),
        section.empty() ? "" : ".", Name(name), KeyList(known)));
  }
}

const toml::table* Section(const toml::table& root, std::string_view name,
                           const std::string& path) {
  const toml::node* const node = root[name].node();
  if (node == nullptr) {
    return nullptr;
  }
  const auto* table = node->as_table();
  if (table == nullptr) {
    throw std::runtime_error(
        duckdb::StringUtil::Format("%s: %s has to be a table", path, Name(name)));
  }
  return table;
}

const toml::table* SubSection(const toml::table& root, std::string_view parent,
                              std::string_view name, const std::string& path) {
  const toml::node* const node = root[name].node();
  if (node == nullptr) {
    return nullptr;
  }
  const auto* table = node->as_table();
  if (table == nullptr) {
    throw std::runtime_error(
        duckdb::StringUtil::Format("%s: %s.%s has to be a table", path, Name(parent), Name(name)));
  }
  return table;
}

void ReadServer(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kServer, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kServer, config_key::kServerKeys, path);
  Assign(*table, config_key::kServer, config_key::kServerHost, config.wire.host, path);
  Assign(*table, config_key::kServer, config_key::kServerDefaultCatalog, config.default_catalog,
         path);
  Assign(*table, config_key::kServer, config_key::kServerDefaultStorageLocation,
         config.default_storage_location, path);
  AssignInRange(*table, config_key::kServer, config_key::kServerPort, config.wire.port, 0, 65535,
                path);
  AssignPositive(*table, config_key::kServer, config_key::kServerMaxConnections,
                 config.wire.max_connections, path);
  AssignInRange(*table, config_key::kServer, config_key::kServerMaxMessageSize,
                config.wire.max_message_size, static_cast<int64_t>(pgwire::kMinimumMaxMessageSize),
                static_cast<int64_t>(pgwire::kMaximumMaxMessageSize), path);
  AssignPositive(*table, config_key::kServer, config_key::kServerShutdownTimeoutMs,
                 config.wire.shutdown_timeout_ms, path);
  AssignPositive(*table, config_key::kServer, config_key::kServerConnectTimeoutMs,
                 config.wire.connect_timeout_ms, path);
  AssignNonNegative(*table, config_key::kServer, config_key::kServerIdleTimeoutMs,
                    config.wire.idle_timeout_ms, path);
  AssignNonNegative(*table, config_key::kServer, config_key::kServerWriteTimeoutMs,
                    config.wire.write_timeout_ms, path);
}

void ReadAuth(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kAuth, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kAuth, config_key::kAuthKeys, path);
  Assign(*table, config_key::kAuth, config_key::kBootstrapRole, config.bootstrap_role, path);
  Assign(*table, config_key::kAuth, config_key::kBootstrapPasswordFile,
         config.bootstrap_password_file, path);
  Assign(*table, config_key::kAuth, config_key::kAuthUser, config.legacy_auth_user, path);
  Assign(*table, config_key::kAuth, config_key::kAuthPassword, config.legacy_auth_password, path);
  std::string method = std::string(config_value::kTrust);
  Assign(*table, config_key::kAuth, config_key::kAuthMethod, method, path);
  config.wire.auth = ParseAuthMethod(method, path);
}

void ReadMetadata(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kMetadata, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kMetadata, config_key::kMetadataKeys, path);
  std::string backend = std::string(metadata::NameOf(config.metadata.backend));
  Assign(*table, config_key::kMetadata, config_key::kMetadataBackend, backend, path);
  const auto parsed = metadata::ParseMetadataBackend(backend);
  if (!parsed) {
    throw std::runtime_error(
        duckdb::StringUtil::Format("%s: unknown metadata backend: %s (expected %s)", path, backend,
                                   metadata::AcceptableNames(config.metadata.backend)));
  }
  config.metadata.backend = *parsed;
  Assign(*table, config_key::kMetadata, config_key::kMetadataPath, config.metadata.path, path);
  Assign(*table, config_key::kMetadata, config_key::kMetadataDsn, config.metadata.dsn, path);
  AssignInRange(*table, config_key::kMetadata, config_key::kMetadataPoolSize,
                config.metadata.pool_size, 1, 255, path);
}

void ReadSession(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kSession, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kSession, config_key::kSessionKeys, path);
  Assign(*table, config_key::kSession, config_key::kSessionServerVersion,
         config.wire.server_version, path);
  Assign(*table, config_key::kSession, config_key::kSessionTimezone, config.wire.timezone, path);
}

void ReadTransaction(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kTransaction, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kTransaction, config_key::kTransactionKeys, path);
  AssignPositive(*table, config_key::kTransaction, config_key::kTransactionTimeoutSeconds,
                 config.transaction.transaction_timeout_seconds, path);
  AssignNonNegative(*table, config_key::kTransaction,
                    config_key::kTransactionSnapshotRetentionSeconds,
                    config.transaction.snapshot_retention_seconds, path);
  AssignPositive(*table, config_key::kTransaction, config_key::kTransactionGcTaskClaimSeconds,
                 config.transaction.gc_task_claim_seconds, path);
}

void ReadCache(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kCache, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kCache, config_key::kCacheKeys, path);
  Assign(*table, config_key::kCache, config_key::kCacheWriterCacheEnabled,
         config.cache.writer_cache_enabled, path);
  AssignPositive(*table, config_key::kCache, config_key::kCacheWriterCacheMaxEntries,
                 config.cache.writer_cache_max_entries, path);
}

void ReadObjectStorage(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kObjectStorage, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kObjectStorage, config_key::kObjectStorageKeys, path);
  Assign(*table, config_key::kObjectStorage, config_key::kObjectStorageEndpointUrl,
         config.object_storage.endpoint_url, path);
  Assign(*table, config_key::kObjectStorage, config_key::kObjectStorageRegion,
         config.object_storage.region, path);
  Assign(*table, config_key::kObjectStorage, config_key::kObjectStorageAccessKeyId,
         config.object_storage.access_key_id, path);
  Assign(*table, config_key::kObjectStorage, config_key::kObjectStorageSecretAccessKey,
         config.object_storage.secret_access_key, path);
  Assign(*table, config_key::kObjectStorage, config_key::kObjectStorageSessionToken,
         config.object_storage.session_token, path);
  Assign(*table, config_key::kObjectStorage, config_key::kObjectStoragePathStyleAccess,
         config.object_storage.path_style_access, path);
  Assign(*table, config_key::kObjectStorage, config_key::kObjectStorageAllowHttp,
         config.object_storage.allow_http, path);
}

void ReadServerless(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kServerless, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kServerless, config_key::kServerlessKeys, path);
  Assign(*table, config_key::kServerless, config_key::kServerlessEnabled, config.serverless.enabled,
         path);
  if (const auto* kubernetes =
          SubSection(*table, config_key::kServerless, config_key::kServerlessKubernetes, path)) {
    const std::string section = "serverless.kubernetes";
    RejectUnknownKeys(*kubernetes, section, config_key::kKubernetesKeys, path);
    Assign(*kubernetes, section, config_key::kKubernetesKubeconfig,
           config.serverless.coordinator.kubeconfig, path);
    Assign(*kubernetes, section, config_key::kKubernetesApiServer,
           config.serverless.coordinator.api_server, path);
    Assign(*kubernetes, section, config_key::kKubernetesNamespace,
           config.serverless.coordinator.worker_namespace, path);
  }
  if (const auto* coordinator =
          SubSection(*table, config_key::kServerless, config_key::kServerlessCoordinator, path)) {
    const std::string section = "serverless.coordinator";
    RejectUnknownKeys(*coordinator, section, config_key::kCoordinatorKeys, path);
    Assign(*coordinator, section, config_key::kCoordinatorWorkerPodTemplateFile,
           config.serverless.coordinator.worker_pod_template_file, path);
    AssignPositive(*coordinator, section, config_key::kCoordinatorMaxWorkerPods,
                   config.serverless.coordinator.max_worker_pods, path);
    AssignPositive(*coordinator, section, config_key::kCoordinatorBatchSize,
                   config.serverless.coordinator.batch_size, path);
    AssignPositive(*coordinator, section, config_key::kCoordinatorReconcileIntervalMs,
                   config.serverless.coordinator.reconcile_interval_ms, path);
    AssignPositive(*coordinator, section, config_key::kCoordinatorPlanTimeoutMs,
                   config.serverless.coordinator.plan_timeout_ms, path);
  }
  if (const auto* worker =
          SubSection(*table, config_key::kServerless, config_key::kServerlessWorker, path)) {
    const std::string section = "serverless.worker";
    RejectUnknownKeys(*worker, section, config_key::kWorkerKeys, path);
    Assign(*worker, section, config_key::kWorkerPodName, config.serverless.worker.pod_name, path);
    AssignPositive(*worker, section, config_key::kWorkerBatchSize,
                   config.serverless.worker.batch_size, path);
    AssignPositive(*worker, section, config_key::kWorkerTaskTimeoutMs,
                   config.serverless.worker.task_timeout_ms, path);
    AssignPositive(*worker, section, config_key::kWorkerIdleTimeoutMs,
                   config.serverless.worker.idle_timeout_ms, path);
  }
}

void ReadCatalogs(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* node = root.get(config_key::kCatalog);
  if (node == nullptr) {
    return;
  }
  const auto* entries = node->as_array();
  if (entries == nullptr) {
    throw std::runtime_error(
        duckdb::StringUtil::Format("%s: %s has to be a list of tables, written as [[%s]]", path,
                                   Name(config_key::kCatalog), Name(config_key::kCatalog)));
  }
  for (const auto& entry : *entries) {
    const auto* table = entry.as_table();
    if (table == nullptr) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: every [[%s]] entry has to be a table with %s", path, Name(config_key::kCatalog),
          KeyList(config_key::kCatalogKeys)));
    }
    RejectUnknownKeys(*table, config_key::kCatalog, config_key::kCatalogKeys, path);
    CatalogConfig catalog;
    Assign(*table, config_key::kCatalog, config_key::kCatalogName, catalog.name, path);
    Assign(*table, config_key::kCatalog, config_key::kCatalogLocation, catalog.location, path);
    std::string storage_name;
    std::string ownership_name;
    Assign(*table, config_key::kCatalog, config_key::kCatalogStorage, storage_name, path);
    Assign(*table, config_key::kCatalog, config_key::kCatalogOwnership, ownership_name, path);
    Assign(*table, config_key::kCatalog, config_key::kCatalogEndpoint, catalog.endpoint, path);
    if (!storage_name.empty()) {
      const auto parsed_storage = hyleon::metadata::ParseCatalogStorage(storage_name);
      if (!parsed_storage) {
        throw std::runtime_error(duckdb::StringUtil::Format(
            "%s: [[%s]] %s of catalog %s must be %s", path, Name(config_key::kCatalog),
            Name(config_key::kCatalogStorage), catalog.name,
            hyleon::metadata::AcceptableNames(catalog.storage)));
      }
      catalog.storage = *parsed_storage;
    }
    if (!ownership_name.empty()) {
      const auto parsed_ownership = hyleon::metadata::ParseCatalogOwnership(ownership_name);
      if (!parsed_ownership) {
        throw std::runtime_error(duckdb::StringUtil::Format(
            "%s: [[%s]] %s of catalog %s must be %s", path, Name(config_key::kCatalog),
            Name(config_key::kCatalogOwnership), catalog.name,
            hyleon::metadata::AcceptableNames(catalog.ownership)));
      }
      catalog.ownership = *parsed_ownership;
    }
    if (catalog.storage == hyleon::metadata::CatalogStorage::Remote && catalog.endpoint.empty()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: [[%s]] %s of catalog %s declares storage = \"remote\" and needs %s", path,
          Name(config_key::kCatalog), Name(config_key::kCatalogName), catalog.name,
          Name(config_key::kCatalogEndpoint)));
    }
    if (catalog.storage == hyleon::metadata::CatalogStorage::Local && !catalog.endpoint.empty()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: [[%s]] %s of catalog %s is only for storage = \"remote\"", path,
          Name(config_key::kCatalog), Name(config_key::kCatalogEndpoint), catalog.name));
    }
    if (catalog.storage == hyleon::metadata::CatalogStorage::Local &&
        catalog.ownership == hyleon::metadata::CatalogOwnership::ReadWrite) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: [[%s]] %s of catalog %s cannot be \"read-write\" with storage = \"local\": the "
          "deployment either owns its registry (\"managed\") or reads somebody else's data as a "
          "read-only catalog (\"read-only\")",
          path, Name(config_key::kCatalog), Name(config_key::kCatalogOwnership), catalog.name));
    }
    if (catalog.name.empty() || catalog.location.empty()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: a [[%s]] entry needs both %s and %s", path, Name(config_key::kCatalog),
          Name(config_key::kCatalogName), Name(config_key::kCatalogLocation)));
    }
    for (const auto& declared : config.catalogs) {
      if (declared.name == catalog.name) {
        throw std::runtime_error(
            duckdb::StringUtil::Format("%s: [[%s]] declares the catalog %s twice", path,
                                       Name(config_key::kCatalog), catalog.name));
      }
    }
    config.catalogs.push_back(std::move(catalog));
  }
}

void ReadEngine(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config_key::kEngine, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config_key::kEngine, config_key::kEngineKeys, path);
  Assign(*table, config_key::kEngine, config_key::kEngineMemoryLimit, config.engine.memory_limit,
         path);
  config.engine.threads =
      AssignThreadCount(*table, config_key::kEngineThreads, config.engine.threads_count, path);
  config.engine.async_threads = AssignThreadCount(*table, config_key::kEngineAsyncThreads,
                                                  config.engine.async_threads_count, path);
  Assign(*table, config_key::kEngine, config_key::kEngineTempDirectory,
         config.engine.temp_directory, path);
  Assign(*table, config_key::kEngine, config_key::kEngineMaxTempDirectorySize,
         config.engine.max_temp_directory_size, path);
  Assign(*table, config_key::kEngine, config_key::kEngineMaxStreamingBufferSize,
         config.engine.max_streaming_buffer_size, path);
  Assign(*table, config_key::kEngine, config_key::kEngineDynamicLibraryPath,
         config.engine.dynamic_library_path, path);
  Assign(*table, config_key::kEngine, config_key::kEngineAiSecret, config.engine.ai_secret, path);
  Assign(*table, config_key::kEngine, config_key::kEngineAiModel, config.engine.ai_model, path);
  Assign(*table, config_key::kEngine, config_key::kEngineSecretDirectory,
         config.engine.secret_directory, path);
  Assign(*table, config_key::kEngine, config_key::kEngineRequireLibrarySignature,
         config.engine.require_library_signature, path);
}

std::string LocationIdentity(const std::string& uri) {
  std::error_code error;
  const auto canonical = std::filesystem::weakly_canonical(uri, error);
  const std::string location = error ? uri : canonical.string();
  return hyleon::pgwire::FoldAscii(location);
}

void RejectDuplicateLocations(const ServerConfig& config, const std::string& path) {
  std::vector<std::pair<std::string, std::string>> served_locations;
  for (const auto& catalog : config.catalogs) {
    if (hyleon::pgwire::UriHasScheme(catalog.location)) {
      continue;
    }
    const std::string location = LocationIdentity(catalog.location);
    for (const auto& served : served_locations) {
      if (served.first != location) {
        continue;
      }
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: [[%s]] %s of catalogs %s and %s name one location (%s, compared with its case "
          "folded and its symbolic links resolved); one location cannot be the identity of two "
          "catalogs",
          path, Name(config_key::kCatalog), Name(config_key::kCatalogLocation), served.second,
          catalog.name, location));
    }
    served_locations.emplace_back(location, catalog.name);
  }
}

bool IsLoopbackIpv4(std::string_view host) {
  if (!host.starts_with("127.")) {
    return false;
  }
  size_t position = 0;
  int octets = 0;
  while (position <= host.size()) {
    const size_t dot = host.find('.', position);
    const std::string_view part = host.substr(
        position, dot == std::string_view::npos ? std::string_view::npos : dot - position);
    if (part.empty() || part.size() > 3) {
      return false;
    }
    int value = 0;
    for (const char character : part) {
      if (character < '0' || character > '9') {
        return false;
      }
      value = value * 10 + (character - '0');
    }
    if (value > 255) {
      return false;
    }
    octets++;
    if (dot == std::string_view::npos) {
      break;
    }
    position = dot + 1;
  }
  return octets == 4;
}

bool IsLoopbackHost(std::string_view host) {
  return host == "localhost" || host == "::1" || host == "[::1]" || IsLoopbackIpv4(host);
}

void Validate(const ServerConfig& config, const std::string& path) {
  if (config.wire.auth == pgwire::AuthMethod::Trust && !IsLoopbackHost(config.wire.host)) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: %s = \"%s\" is only allowed with a loopback %s; use %s for a shared deployment", path,
        KeyLabel(config_key::kAuth, config_key::kAuthMethod), std::string(config_value::kTrust),
        KeyLabel(config_key::kServer, config_key::kServerHost),
        std::string(config_value::kScramSha256)));
  }
  if (config.metadata.backend == metadata::MetadataBackend::Postgres &&
      config.metadata.dsn.empty()) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: the %s metadata backend needs %s", path,
        std::string(metadata::NameOf(metadata::MetadataBackend::Postgres)),
        KeyLabel(config_key::kMetadata, config_key::kMetadataDsn)));
  }
  if (config.metadata.backend == metadata::MetadataBackend::Duckdb) {
    if (config.metadata.path.empty()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: the duckdb metadata backend needs an absolute %s; there is no default, because a "
          "default registry file lands in the working directory of whichever process opens it "
          "first",
          path, KeyLabel(config_key::kMetadata, config_key::kMetadataPath)));
    }
    if (!std::filesystem::path(config.metadata.path).is_absolute()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: %s must be an absolute path; a relative path resolves against the working "
          "directory of the process",
          path, KeyLabel(config_key::kMetadata, config_key::kMetadataPath)));
    }
  }
  for (const auto& catalog : config.catalogs) {
    if (hyleon::pgwire::UriHasScheme(catalog.location) ||
        std::filesystem::path(catalog.location).is_absolute()) {
      continue;
    }
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: [[%s]] %s of catalog %s must be an absolute path; a relative path resolves against "
        "the working directory of the process",
        path, std::string(config_key::kCatalog), std::string(config_key::kCatalogLocation),
        catalog.name));
  }
  if (config.engine.async_threads_count > 0 && config.engine.threads_count == 0) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: %s requires %s; the engine has no thread count of its own to derive from", path,
        KeyLabel(config_key::kEngine, config_key::kEngineAsyncThreads),
        KeyLabel(config_key::kEngine, config_key::kEngineThreads)));
  }
  if (config.serverless.enabled && config.metadata.backend != metadata::MetadataBackend::Postgres) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: [%s] %s requires [%s] %s = \"%s\"", path, Name(config_key::kServerless),
        Name(config_key::kServerlessEnabled), Name(config_key::kMetadata),
        Name(config_key::kMetadataBackend),
        std::string(metadata::NameOf(metadata::MetadataBackend::Postgres))));
  }
  RejectDuplicateLocations(config, path);
}

void SettleTempDirectory(ServerConfig& config, const std::string& path) {
  if (!config.engine.dynamic_library_path.empty() &&
      !std::filesystem::path(config.engine.dynamic_library_path).is_absolute()) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: %s must be an absolute path", path,
        KeyLabel(config_key::kEngine, config_key::kEngineDynamicLibraryPath)));
  }
  std::filesystem::path base;
  if (!config.metadata.path.empty()) {
    base = std::filesystem::path(config.metadata.path).parent_path();
  }
  if (base.empty()) {
    std::string standard;
    if (hyleon::pgwire::StandardTempDirectory(standard)) {
      base = std::filesystem::current_path();
    } else {
      base = std::filesystem::path(standard);
    }
  }
  if (!config.engine.temp_directory.empty()) {
    if (!std::filesystem::path(config.engine.temp_directory).is_absolute()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: %s must be an absolute path; the engine's own default is the relative '.tmp', "
          "which is exactly what a service must not use",
          path, KeyLabel(config_key::kEngine, config_key::kEngineTempDirectory)));
    }
  } else {
    config.engine.temp_directory = (base / "hyleon-tmp").string();
  }
  if (!config.engine.secret_directory.empty()) {
    if (!std::filesystem::path(config.engine.secret_directory).is_absolute()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: %s must be an absolute path", path,
          KeyLabel(config_key::kEngine, config_key::kEngineSecretDirectory)));
    }
  } else {
    config.engine.secret_directory = (base / "secrets").string();
  }
}

toml::table RenderDocument(const ServerConfig& config) {
  toml::table document;
  document.insert_or_assign(
      std::string(config_key::kServer),
      toml::table{{std::string(config_key::kServerHost), config.wire.host},
                  {std::string(config_key::kServerPort), static_cast<int64_t>(config.wire.port)},
                  {std::string(config_key::kServerMaxConnections),
                   static_cast<int64_t>(config.wire.max_connections)},
                  {std::string(config_key::kServerMaxMessageSize),
                   static_cast<int64_t>(config.wire.max_message_size)},
                  {std::string(config_key::kServerConnectTimeoutMs),
                   static_cast<int64_t>(config.wire.connect_timeout_ms)},
                  {std::string(config_key::kServerIdleTimeoutMs),
                   static_cast<int64_t>(config.wire.idle_timeout_ms)},
                  {std::string(config_key::kServerWriteTimeoutMs),
                   static_cast<int64_t>(config.wire.write_timeout_ms)},
                  {std::string(config_key::kServerShutdownTimeoutMs),
                   static_cast<int64_t>(config.wire.shutdown_timeout_ms)},
                  {std::string(config_key::kServerDefaultCatalog), config.default_catalog},
                  {std::string(config_key::kServerDefaultStorageLocation),
                   config.default_storage_location}});
  document.insert_or_assign(
      std::string(config_key::kAuth),
      toml::table{
          {std::string(config_key::kAuthMethod), std::string(AuthMethodName(config.wire.auth))},
          {std::string(config_key::kBootstrapRole), config.bootstrap_role},
          {std::string(config_key::kBootstrapPasswordFile), config.bootstrap_password_file}});
  document.insert_or_assign(
      std::string(config_key::kMetadata),
      toml::table{{std::string(config_key::kMetadataBackend),
                   std::string(metadata::NameOf(config.metadata.backend))},
                  {std::string(config_key::kMetadataPath), config.metadata.path},
                  {std::string(config_key::kMetadataDsn),
                   config.metadata.dsn.empty() ? std::string() : std::string("***")},
                  {std::string(config_key::kMetadataPoolSize), config.metadata.pool_size}});
  document.insert_or_assign(
      std::string(config_key::kObjectStorage),
      toml::table{
          {std::string(config_key::kObjectStorageEndpointUrl),
           config.object_storage.endpoint_url},
          {std::string(config_key::kObjectStorageRegion), config.object_storage.region},
          {std::string(config_key::kObjectStorageAccessKeyId),
           config.object_storage.access_key_id},
          {std::string(config_key::kObjectStorageSecretAccessKey),
           config.object_storage.secret_access_key.empty() ? std::string() : std::string("***")},
          {std::string(config_key::kObjectStorageSessionToken),
           config.object_storage.session_token.empty() ? std::string() : std::string("***")},
          {std::string(config_key::kObjectStoragePathStyleAccess),
           config.object_storage.path_style_access},
          {std::string(config_key::kObjectStorageAllowHttp),
           config.object_storage.allow_http}});
  toml::array catalogs;
  for (const auto& catalog : config.catalogs) {
    catalogs.push_back(toml::table{
        {std::string(config_key::kCatalogName), catalog.name},
        {std::string(config_key::kCatalogLocation), catalog.location},
        {std::string(config_key::kCatalogStorage), hyleon::metadata::NameOf(catalog.storage)},
        {std::string(config_key::kCatalogEndpoint), catalog.endpoint},
        {std::string(config_key::kCatalogOwnership), hyleon::metadata::NameOf(catalog.ownership)}});
  }
  document.insert_or_assign(std::string(config_key::kCatalog), std::move(catalogs));
  document.insert_or_assign(
      std::string(config_key::kEngine),
      toml::table{
          {std::string(config_key::kEngineMemoryLimit), config.engine.memory_limit},
          {std::string(config_key::kEngineThreads), config.engine.threads},
          {std::string(config_key::kEngineAsyncThreads), config.engine.async_threads},
          {std::string(config_key::kEngineTempDirectory), config.engine.temp_directory},
          {std::string(config_key::kEngineMaxTempDirectorySize),
           config.engine.max_temp_directory_size},
          {std::string(config_key::kEngineMaxStreamingBufferSize),
           config.engine.max_streaming_buffer_size},
          {std::string(config_key::kEngineDynamicLibraryPath), config.engine.dynamic_library_path},
          {std::string(config_key::kEngineRequireLibrarySignature),
           config.engine.require_library_signature},
          {std::string(config_key::kEngineSecretDirectory), config.engine.secret_directory},
          {std::string(config_key::kEngineAiModel), config.engine.ai_model},
          {std::string(config_key::kEngineAiSecret), config.engine.ai_secret}});
  document.insert_or_assign(
      std::string(config_key::kSession),
      toml::table{{std::string(config_key::kSessionServerVersion), config.wire.server_version},
                  {std::string(config_key::kSessionTimezone), config.wire.timezone}});
  document.insert_or_assign(
      std::string(config_key::kTransaction),
      toml::table{{std::string(config_key::kTransactionTimeoutSeconds),
                   config.transaction.transaction_timeout_seconds},
                  {std::string(config_key::kTransactionSnapshotRetentionSeconds),
                   config.transaction.snapshot_retention_seconds},
                  {std::string(config_key::kTransactionGcTaskClaimSeconds),
                   config.transaction.gc_task_claim_seconds}});
  document.insert_or_assign(
      std::string(config_key::kCache),
      toml::table{{
          {std::string(config_key::kCacheWriterCacheEnabled), config.cache.writer_cache_enabled},
          {std::string(config_key::kCacheWriterCacheMaxEntries),
           config.cache.writer_cache_max_entries},
      }});
  document.insert_or_assign(
      std::string(config_key::kServerless),
      toml::table{
          {std::string(config_key::kServerlessEnabled), config.serverless.enabled},
          {std::string(config_key::kServerlessKubernetes),
           toml::table{{std::string(config_key::kKubernetesKubeconfig),
                        config.serverless.coordinator.kubeconfig},
                       {std::string(config_key::kKubernetesApiServer),
                        config.serverless.coordinator.api_server},
                       {std::string(config_key::kKubernetesNamespace),
                        config.serverless.coordinator.worker_namespace}}},
          {std::string(config_key::kServerlessCoordinator),
           toml::table{{std::string(config_key::kCoordinatorWorkerPodTemplateFile),
                        config.serverless.coordinator.worker_pod_template_file},
                       {std::string(config_key::kCoordinatorMaxWorkerPods),
                        config.serverless.coordinator.max_worker_pods},
                       {std::string(config_key::kCoordinatorBatchSize),
                        config.serverless.coordinator.batch_size},
                       {std::string(config_key::kCoordinatorReconcileIntervalMs),
                        config.serverless.coordinator.reconcile_interval_ms},
                       {std::string(config_key::kCoordinatorPlanTimeoutMs),
                        config.serverless.coordinator.plan_timeout_ms}}},
          {std::string(config_key::kServerlessWorker),
           toml::table{
               {std::string(config_key::kWorkerPodName), config.serverless.worker.pod_name},
               {std::string(config_key::kWorkerBatchSize), config.serverless.worker.batch_size},
               {std::string(config_key::kWorkerTaskTimeoutMs),
                config.serverless.worker.task_timeout_ms},
               {std::string(config_key::kWorkerIdleTimeoutMs),
                config.serverless.worker.idle_timeout_ms}}},
      });
  return document;
}

}

ServerConfig LoadConfigFile(const std::string& path) {
  toml::table root;
  try {
    root = toml::parse_file(path);
  } catch (const toml::parse_error& error) {
    throw std::runtime_error(DescribeParseError(path, error));
  } catch (const std::exception& error) {
    throw std::runtime_error(path + ": " + error.what());
  } catch (...) {
    throw std::runtime_error(
        path + ": " + hyleon::pgwire::DescribeCaughtException("the parser gave no reason").message);
  }

  ServerConfig config;
  RejectUnknownKeys(root, std::string_view(), config_key::kSections, path);
  ReadServer(root, config, path);
  ReadAuth(root, config, path);
  ReadMetadata(root, config, path);
  ReadObjectStorage(root, config, path);
  ReadCatalogs(root, config, path);
  ReadEngine(root, config, path);
  ReadSession(root, config, path);
  ReadTransaction(root, config, path);
  ReadCache(root, config, path);
  ReadServerless(root, config, path);
  config.serverless.worker.metadata_dsn = config.metadata.dsn;
  Validate(config, path);
  SettleTempDirectory(config, path);
  return config;
}

std::string RenderConfig(const ServerConfig& config) {
  std::ostringstream out;
  out << toml::toml_formatter{RenderDocument(config)};
  return out.str();
}

}
