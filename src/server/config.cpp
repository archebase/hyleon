#include "hyleon/server/config.hpp"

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
#include <toml++/toml.hpp>
#include <type_traits>

#include "duckdb/common/string_util.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/server.hpp"
#include "hyleon/pgwire/temp_file.hpp"
using namespace ::hyleon::common::failure;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;

namespace hyleon::server {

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

::hyleon::pgwire::AuthMethod ParseAuthMethod(std::string_view value, const std::string& path) {
  if (value == config::kTrust) {
    return ::hyleon::pgwire::AuthMethod::Trust;
  }
  if (value == config::kScramSha256) {
    return ::hyleon::pgwire::AuthMethod::SCRAM;
  }
  throw std::runtime_error(duckdb::StringUtil::Format(
      "%s: %s must be one of %s, %s", path, KeyLabel(config::kAuth, config::kAuthMethod),
      Name(config::kTrust), Name(config::kScramSha256)));
}

const char* AuthMethodName(::hyleon::pgwire::AuthMethod method) {
  switch (method) {
    case ::hyleon::pgwire::AuthMethod::SCRAM:
      return config::kScramSha256.data();
    case ::hyleon::pgwire::AuthMethod::Trust:
    default:
      return config::kTrust.data();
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
                                    path, KeyLabel(config::kEngine, key),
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
  if (!::hyleon::common::text::ParseDecimalInteger(value, parsed) || parsed <= 0 ||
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
  const auto* table = Section(root, config::kServer, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kServer, config::kServerKeys, path);
  Assign(*table, config::kServer, config::kServerHost, config.wire.host, path);
  Assign(*table, config::kServer, config::kServerDefaultCatalog, config.default_catalog, path);
  Assign(*table, config::kServer, config::kServerDefaultStorageLocation,
         config.default_storage_location, path);
  AssignInRange(*table, config::kServer, config::kServerPort, config.wire.port, 0, 65535, path);
  AssignPositive(*table, config::kServer, config::kServerMaxConnections,
                 config.wire.max_connections, path);
  AssignInRange(*table, config::kServer, config::kServerMaxMessageSize,
                config.wire.max_message_size,
                static_cast<int64_t>(::hyleon::pgwire::kMinimumMaxMessageSize),
                static_cast<int64_t>(::hyleon::pgwire::kMaximumMaxMessageSize), path);
  AssignPositive(*table, config::kServer, config::kServerShutdownTimeoutMs,
                 config.wire.shutdown_timeout_ms, path);
  AssignPositive(*table, config::kServer, config::kServerConnectTimeoutMs,
                 config.wire.connect_timeout_ms, path);
  AssignNonNegative(*table, config::kServer, config::kServerIdleTimeoutMs,
                    config.wire.idle_timeout_ms, path);
  AssignNonNegative(*table, config::kServer, config::kServerWriteTimeoutMs,
                    config.wire.write_timeout_ms, path);
}

void ReadAuth(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config::kAuth, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kAuth, config::kAuthKeys, path);
  Assign(*table, config::kAuth, config::kBootstrapRole, config.bootstrap_role, path);
  Assign(*table, config::kAuth, config::kBootstrapPasswordFile, config.bootstrap_password_file,
         path);
  Assign(*table, config::kAuth, config::kAuthUser, config.legacy_auth_user, path);
  Assign(*table, config::kAuth, config::kAuthPassword, config.legacy_auth_password, path);
  std::string method = std::string(config::kTrust);
  Assign(*table, config::kAuth, config::kAuthMethod, method, path);
  config.wire.auth = ParseAuthMethod(method, path);
}

void ReadMetadata(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config::kMetadata, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kMetadata, config::kMetadataKeys, path);
  std::string backend = std::string(metadata::NameOf(config.metadata.backend));
  Assign(*table, config::kMetadata, config::kMetadataBackend, backend, path);
  const auto parsed = metadata::ParseMetadataBackend(backend);
  if (!parsed) {
    throw std::runtime_error(
        duckdb::StringUtil::Format("%s: unknown metadata backend: %s (expected %s)", path, backend,
                                   metadata::AcceptableNames(config.metadata.backend)));
  }
  config.metadata.backend = *parsed;
  Assign(*table, config::kMetadata, config::kMetadataPath, config.metadata.path, path);
  Assign(*table, config::kMetadata, config::kMetadataDsn, config.metadata.dsn, path);
  AssignInRange(*table, config::kMetadata, config::kMetadataPoolSize, config.metadata.pool_size, 1,
                255, path);
}

void ReadSession(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config::kSession, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kSession, config::kSessionKeys, path);
  Assign(*table, config::kSession, config::kSessionServerVersion, config.wire.server_version, path);
  Assign(*table, config::kSession, config::kSessionTimezone, config.wire.timezone, path);
}

void ReadTransaction(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config::kTransaction, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kTransaction, config::kTransactionKeys, path);
  AssignPositive(*table, config::kTransaction, config::kTransactionTimeoutSeconds,
                 config.transaction.transaction_timeout_seconds, path);
  AssignNonNegative(*table, config::kTransaction, config::kTransactionSnapshotRetentionSeconds,
                    config.transaction.snapshot_retention_seconds, path);
  AssignPositive(*table, config::kTransaction, config::kTransactionGcTaskClaimSeconds,
                 config.transaction.gc_task_claim_seconds, path);
}

void ReadCache(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config::kCache, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kCache, config::kCacheKeys, path);
  Assign(*table, config::kCache, config::kCacheWriterCacheEnabled,
         config.cache.writer_cache_enabled, path);
  AssignPositive(*table, config::kCache, config::kCacheWriterCacheMaxEntries,
                 config.cache.writer_cache_max_entries, path);
}

void ReadObjectStorage(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config::kObjectStorage, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kObjectStorage, config::kObjectStorageKeys, path);
  Assign(*table, config::kObjectStorage, config::kObjectStorageEndpointUrl,
         config.object_storage.endpoint_url, path);
  Assign(*table, config::kObjectStorage, config::kObjectStorageRegion, config.object_storage.region,
         path);
  Assign(*table, config::kObjectStorage, config::kObjectStorageAccessKeyId,
         config.object_storage.access_key_id, path);
  Assign(*table, config::kObjectStorage, config::kObjectStorageSecretAccessKey,
         config.object_storage.secret_access_key, path);
  Assign(*table, config::kObjectStorage, config::kObjectStorageSessionToken,
         config.object_storage.session_token, path);
  Assign(*table, config::kObjectStorage, config::kObjectStoragePathStyleAccess,
         config.object_storage.path_style_access, path);
  Assign(*table, config::kObjectStorage, config::kObjectStorageAllowHttp,
         config.object_storage.allow_http, path);
}

void ReadServerless(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config::kServerless, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kServerless, config::kServerlessKeys, path);
  Assign(*table, config::kServerless, config::kServerlessEnabled, config.serverless.enabled, path);
  if (const auto* kubernetes =
          SubSection(*table, config::kServerless, config::kServerlessKubernetes, path)) {
    const std::string section = "serverless.kubernetes";
    RejectUnknownKeys(*kubernetes, section, config::kKubernetesKeys, path);
    Assign(*kubernetes, section, config::kKubernetesKubeconfig,
           config.serverless.coordinator.kubeconfig, path);
    Assign(*kubernetes, section, config::kKubernetesApiServer,
           config.serverless.coordinator.api_server, path);
    Assign(*kubernetes, section, config::kKubernetesNamespace,
           config.serverless.coordinator.worker_namespace, path);
  }
  if (const auto* coordinator =
          SubSection(*table, config::kServerless, config::kServerlessCoordinator, path)) {
    const std::string section = "serverless.coordinator";
    RejectUnknownKeys(*coordinator, section, config::kCoordinatorKeys, path);
    Assign(*coordinator, section, config::kCoordinatorWorkerPodTemplateFile,
           config.serverless.coordinator.worker_pod_template_file, path);
    AssignPositive(*coordinator, section, config::kCoordinatorMaxWorkerPods,
                   config.serverless.coordinator.max_worker_pods, path);
    AssignPositive(*coordinator, section, config::kCoordinatorBatchSize,
                   config.serverless.coordinator.batch_size, path);
    AssignPositive(*coordinator, section, config::kCoordinatorReconcileIntervalMs,
                   config.serverless.coordinator.reconcile_interval_ms, path);
    AssignPositive(*coordinator, section, config::kCoordinatorPlanTimeoutMs,
                   config.serverless.coordinator.plan_timeout_ms, path);
  }
  if (const auto* worker =
          SubSection(*table, config::kServerless, config::kServerlessWorker, path)) {
    const std::string section = "serverless.worker";
    RejectUnknownKeys(*worker, section, config::kWorkerKeys, path);
    Assign(*worker, section, config::kWorkerPodName, config.serverless.worker.pod_name, path);
    AssignPositive(*worker, section, config::kWorkerBatchSize, config.serverless.worker.batch_size,
                   path);
    AssignPositive(*worker, section, config::kWorkerTaskTimeoutMs,
                   config.serverless.worker.task_timeout_ms, path);
    AssignPositive(*worker, section, config::kWorkerIdleTimeoutMs,
                   config.serverless.worker.idle_timeout_ms, path);
  }
}

void ReadEngine(const toml::table& root, ServerConfig& config, const std::string& path) {
  const auto* table = Section(root, config::kEngine, path);
  if (table == nullptr) {
    return;
  }
  RejectUnknownKeys(*table, config::kEngine, config::kEngineKeys, path);
  Assign(*table, config::kEngine, config::kEngineMemoryLimit, config.engine.memory_limit, path);
  config.engine.threads =
      AssignThreadCount(*table, config::kEngineThreads, config.engine.threads_count, path);
  config.engine.async_threads = AssignThreadCount(*table, config::kEngineAsyncThreads,
                                                  config.engine.async_threads_count, path);
  Assign(*table, config::kEngine, config::kEngineTempDirectory, config.engine.temp_directory, path);
  Assign(*table, config::kEngine, config::kEngineMaxTempDirectorySize,
         config.engine.max_temp_directory_size, path);
  Assign(*table, config::kEngine, config::kEngineMaxStreamingBufferSize,
         config.engine.max_streaming_buffer_size, path);
  Assign(*table, config::kEngine, config::kEngineDynamicLibraryPath,
         config.engine.dynamic_library_path, path);
  Assign(*table, config::kEngine, config::kEngineAiSecret, config.engine.ai_secret, path);
  Assign(*table, config::kEngine, config::kEngineAiModel, config.engine.ai_model, path);
  Assign(*table, config::kEngine, config::kEngineSecretDirectory, config.engine.secret_directory,
         path);
  Assign(*table, config::kEngine, config::kEngineRequireLibrarySignature,
         config.engine.require_library_signature, path);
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
  if (config.wire.auth == ::hyleon::pgwire::AuthMethod::Trust &&
      !IsLoopbackHost(config.wire.host)) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: %s = \"%s\" is only allowed with a loopback %s; use %s for a shared deployment", path,
        KeyLabel(config::kAuth, config::kAuthMethod), std::string(config::kTrust),
        KeyLabel(config::kServer, config::kServerHost), std::string(config::kScramSha256)));
  }
  if (config.metadata.backend == metadata::MetadataBackend::Postgres &&
      config.metadata.dsn.empty()) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: the %s metadata backend needs %s", path,
        std::string(metadata::NameOf(metadata::MetadataBackend::Postgres)),
        KeyLabel(config::kMetadata, config::kMetadataDsn)));
  }
  if (config.metadata.backend == metadata::MetadataBackend::Duckdb) {
    if (config.metadata.path.empty()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: the duckdb metadata backend needs an absolute %s; there is no default, because a "
          "default registry file lands in the working directory of whichever process opens it "
          "first",
          path, KeyLabel(config::kMetadata, config::kMetadataPath)));
    }
    if (!std::filesystem::path(config.metadata.path).is_absolute()) {
      throw std::runtime_error(duckdb::StringUtil::Format(
          "%s: %s must be an absolute path; a relative path resolves against the working "
          "directory of the process",
          path, KeyLabel(config::kMetadata, config::kMetadataPath)));
    }
  }
  if (config.engine.async_threads_count > 0 && config.engine.threads_count == 0) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: %s requires %s; the engine has no thread count of its own to derive from", path,
        KeyLabel(config::kEngine, config::kEngineAsyncThreads),
        KeyLabel(config::kEngine, config::kEngineThreads)));
  }
  if (config.serverless.enabled && config.metadata.backend != metadata::MetadataBackend::Postgres) {
    throw std::runtime_error(duckdb::StringUtil::Format(
        "%s: [%s] %s requires [%s] %s = \"%s\"", path, Name(config::kServerless),
        Name(config::kServerlessEnabled), Name(config::kMetadata), Name(config::kMetadataBackend),
        std::string(metadata::NameOf(metadata::MetadataBackend::Postgres))));
  }
}

void SettleTempDirectory(ServerConfig& config, const std::string& path) {
  if (!config.engine.dynamic_library_path.empty() &&
      !std::filesystem::path(config.engine.dynamic_library_path).is_absolute()) {
    throw std::runtime_error(
        duckdb::StringUtil::Format("%s: %s must be an absolute path", path,
                                   KeyLabel(config::kEngine, config::kEngineDynamicLibraryPath)));
  }
  std::filesystem::path base;
  if (!config.metadata.path.empty()) {
    base = std::filesystem::path(config.metadata.path).parent_path();
  }
  if (base.empty()) {
    std::string standard;
    if (::hyleon::pgwire::StandardTempDirectory(standard)) {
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
          path, KeyLabel(config::kEngine, config::kEngineTempDirectory)));
    }
  } else {
    config.engine.temp_directory = (base / "hyleon-tmp").string();
  }
  if (!config.engine.secret_directory.empty()) {
    if (!std::filesystem::path(config.engine.secret_directory).is_absolute()) {
      throw std::runtime_error(
          duckdb::StringUtil::Format("%s: %s must be an absolute path", path,
                                     KeyLabel(config::kEngine, config::kEngineSecretDirectory)));
    }
  } else {
    config.engine.secret_directory = (base / "secrets").string();
  }
}

toml::table RenderDocument(const ServerConfig& config) {
  toml::table document;
  document.insert_or_assign(
      std::string(config::kServer),
      toml::table{
          {std::string(config::kServerHost), config.wire.host},
          {std::string(config::kServerPort), static_cast<int64_t>(config.wire.port)},
          {std::string(config::kServerMaxConnections),
           static_cast<int64_t>(config.wire.max_connections)},
          {std::string(config::kServerMaxMessageSize),
           static_cast<int64_t>(config.wire.max_message_size)},
          {std::string(config::kServerConnectTimeoutMs),
           static_cast<int64_t>(config.wire.connect_timeout_ms)},
          {std::string(config::kServerIdleTimeoutMs),
           static_cast<int64_t>(config.wire.idle_timeout_ms)},
          {std::string(config::kServerWriteTimeoutMs),
           static_cast<int64_t>(config.wire.write_timeout_ms)},
          {std::string(config::kServerShutdownTimeoutMs),
           static_cast<int64_t>(config.wire.shutdown_timeout_ms)},
          {std::string(config::kServerDefaultCatalog), config.default_catalog},
          {std::string(config::kServerDefaultStorageLocation), config.default_storage_location}});
  document.insert_or_assign(
      std::string(config::kAuth),
      toml::table{{std::string(config::kAuthMethod), std::string(AuthMethodName(config.wire.auth))},
                  {std::string(config::kBootstrapRole), config.bootstrap_role},
                  {std::string(config::kBootstrapPasswordFile), config.bootstrap_password_file}});
  document.insert_or_assign(
      std::string(config::kMetadata),
      toml::table{{std::string(config::kMetadataBackend),
                   std::string(metadata::NameOf(config.metadata.backend))},
                  {std::string(config::kMetadataPath), config.metadata.path},
                  {std::string(config::kMetadataDsn),
                   config.metadata.dsn.empty() ? std::string() : std::string("***")},
                  {std::string(config::kMetadataPoolSize), config.metadata.pool_size}});
  document.insert_or_assign(
      std::string(config::kObjectStorage),
      toml::table{
          {std::string(config::kObjectStorageEndpointUrl), config.object_storage.endpoint_url},
          {std::string(config::kObjectStorageRegion), config.object_storage.region},
          {std::string(config::kObjectStorageAccessKeyId), config.object_storage.access_key_id},
          {std::string(config::kObjectStorageSecretAccessKey),
           config.object_storage.secret_access_key.empty() ? std::string() : std::string("***")},
          {std::string(config::kObjectStorageSessionToken),
           config.object_storage.session_token.empty() ? std::string() : std::string("***")},
          {std::string(config::kObjectStoragePathStyleAccess),
           config.object_storage.path_style_access},
          {std::string(config::kObjectStorageAllowHttp), config.object_storage.allow_http}});
  document.insert_or_assign(
      std::string(config::kEngine),
      toml::table{
          {std::string(config::kEngineMemoryLimit), config.engine.memory_limit},
          {std::string(config::kEngineThreads), config.engine.threads},
          {std::string(config::kEngineAsyncThreads), config.engine.async_threads},
          {std::string(config::kEngineTempDirectory), config.engine.temp_directory},
          {std::string(config::kEngineMaxTempDirectorySize), config.engine.max_temp_directory_size},
          {std::string(config::kEngineMaxStreamingBufferSize),
           config.engine.max_streaming_buffer_size},
          {std::string(config::kEngineDynamicLibraryPath), config.engine.dynamic_library_path},
          {std::string(config::kEngineRequireLibrarySignature),
           config.engine.require_library_signature},
          {std::string(config::kEngineSecretDirectory), config.engine.secret_directory},
          {std::string(config::kEngineAiModel), config.engine.ai_model},
          {std::string(config::kEngineAiSecret), config.engine.ai_secret}});
  document.insert_or_assign(
      std::string(config::kSession),
      toml::table{{std::string(config::kSessionServerVersion), config.wire.server_version},
                  {std::string(config::kSessionTimezone), config.wire.timezone}});
  document.insert_or_assign(std::string(config::kTransaction),
                            toml::table{{std::string(config::kTransactionTimeoutSeconds),
                                         config.transaction.transaction_timeout_seconds},
                                        {std::string(config::kTransactionSnapshotRetentionSeconds),
                                         config.transaction.snapshot_retention_seconds},
                                        {std::string(config::kTransactionGcTaskClaimSeconds),
                                         config.transaction.gc_task_claim_seconds}});
  document.insert_or_assign(
      std::string(config::kCache),
      toml::table{{
          {std::string(config::kCacheWriterCacheEnabled), config.cache.writer_cache_enabled},
          {std::string(config::kCacheWriterCacheMaxEntries), config.cache.writer_cache_max_entries},
      }});
  document.insert_or_assign(
      std::string(config::kServerless),
      toml::table{
          {std::string(config::kServerlessEnabled), config.serverless.enabled},
          {std::string(config::kServerlessKubernetes),
           toml::table{{std::string(config::kKubernetesKubeconfig),
                        config.serverless.coordinator.kubeconfig},
                       {std::string(config::kKubernetesApiServer),
                        config.serverless.coordinator.api_server},
                       {std::string(config::kKubernetesNamespace),
                        config.serverless.coordinator.worker_namespace}}},
          {std::string(config::kServerlessCoordinator),
           toml::table{{std::string(config::kCoordinatorWorkerPodTemplateFile),
                        config.serverless.coordinator.worker_pod_template_file},
                       {std::string(config::kCoordinatorMaxWorkerPods),
                        config.serverless.coordinator.max_worker_pods},
                       {std::string(config::kCoordinatorBatchSize),
                        config.serverless.coordinator.batch_size},
                       {std::string(config::kCoordinatorReconcileIntervalMs),
                        config.serverless.coordinator.reconcile_interval_ms},
                       {std::string(config::kCoordinatorPlanTimeoutMs),
                        config.serverless.coordinator.plan_timeout_ms}}},
          {std::string(config::kServerlessWorker),
           toml::table{{std::string(config::kWorkerPodName), config.serverless.worker.pod_name},
                       {std::string(config::kWorkerBatchSize), config.serverless.worker.batch_size},
                       {std::string(config::kWorkerTaskTimeoutMs),
                        config.serverless.worker.task_timeout_ms},
                       {std::string(config::kWorkerIdleTimeoutMs),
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
        path + ": " +
        ::hyleon::common::failure::DescribeCaughtException("the parser gave no reason").message);
  }

  ServerConfig config;
  RejectUnknownKeys(root, std::string_view(), config::kSections, path);
  ReadServer(root, config, path);
  ReadAuth(root, config, path);
  ReadMetadata(root, config, path);
  ReadObjectStorage(root, config, path);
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
