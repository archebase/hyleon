#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "hyleon_server/serverless_config.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/server.hpp"

namespace hyleon {

struct EngineConfig {
  std::string memory_limit;
  std::string threads;
  std::string async_threads;
  int64_t threads_count = 0;
  int64_t async_threads_count = 0;
  std::string temp_directory;
  std::string max_temp_directory_size;
  std::string max_streaming_buffer_size;
  std::string dynamic_library_path;
  bool require_library_signature = true;
  std::string ai_secret;
  std::string ai_model;
  std::string secret_directory;
};

struct TransactionConfig {
  int64_t transaction_timeout_seconds = 86400;
  int64_t snapshot_retention_seconds = 2592000;
  int64_t gc_task_claim_seconds = 3600;
};

struct CacheConfig {
  bool writer_cache_enabled = true;
  int64_t writer_cache_max_entries = 16;
};

struct ObjectStorageConfig {
  std::string endpoint_url;
  std::string region;
  std::string access_key_id;
  std::string secret_access_key;
  std::string session_token;
  bool path_style_access = false;
  bool allow_http = false;
};

struct CatalogConfig {
  std::string name;
  std::string location;
  hyleon::metadata::CatalogStorage storage = hyleon::metadata::CatalogStorage::Local;
  hyleon::metadata::CatalogOwnership ownership = hyleon::metadata::CatalogOwnership::Managed;
  std::string endpoint;

  [[nodiscard]] bool ReadOnly() const {
    return ownership == hyleon::metadata::CatalogOwnership::ReadOnly;
  }
};

struct ServerlessConfig {
  bool enabled = false;
  coordinator::CoordinatorConfig coordinator;
  worker::WorkerConfig worker;
};

struct ServerConfig {
  pgwire::ServerConfig wire;
  metadata::MetadataConfig metadata;
  std::string bootstrap_role;
  std::string bootstrap_password_file;
  std::string legacy_auth_user;
  std::string legacy_auth_password;
  std::vector<CatalogConfig> catalogs;
  std::string default_catalog;
  std::string default_storage_location;
  EngineConfig engine;
  TransactionConfig transaction;
  CacheConfig cache;
  ObjectStorageConfig object_storage;
  ServerlessConfig serverless;
};

namespace config_key {
inline constexpr std::string_view kServer = "server";
inline constexpr std::string_view kAuth = "auth";
inline constexpr std::string_view kMetadata = "metadata";
inline constexpr std::string_view kSession = "session";
inline constexpr std::string_view kEngine = "engine";
inline constexpr std::string_view kTransaction = "transaction";
inline constexpr std::string_view kCache = "cache";
inline constexpr std::string_view kServerless = "serverless";
inline constexpr std::string_view kObjectStorage = "object_storage";

inline constexpr std::string_view kServerHost = "host";
inline constexpr std::string_view kServerPort = "port";
inline constexpr std::string_view kServerMaxConnections = "max_connections";
inline constexpr std::string_view kServerMaxMessageSize = "max_message_size";
inline constexpr std::string_view kServerShutdownTimeoutMs = "shutdown_timeout_ms";
inline constexpr std::string_view kServerConnectTimeoutMs = "connect_timeout_ms";
inline constexpr std::string_view kServerIdleTimeoutMs = "idle_timeout_ms";
inline constexpr std::string_view kServerWriteTimeoutMs = "write_timeout_ms";
inline constexpr std::string_view kServerDefaultCatalog = "default_catalog";
inline constexpr std::string_view kServerDefaultStorageLocation = "default_storage_location";
constexpr std::array<std::string_view, 10> kServerKeys = {
    {kServerHost, kServerPort, kServerMaxConnections, kServerMaxMessageSize,
     kServerShutdownTimeoutMs, kServerConnectTimeoutMs, kServerIdleTimeoutMs, kServerWriteTimeoutMs,
     kServerDefaultCatalog, kServerDefaultStorageLocation}};

inline constexpr std::string_view kAuthMethod = "method";
inline constexpr std::string_view kBootstrapRole = "bootstrap_role";
inline constexpr std::string_view kBootstrapPasswordFile = "bootstrap_password_file";
inline constexpr std::string_view kAuthUser = "user";
inline constexpr std::string_view kAuthPassword = "password";
constexpr std::array<std::string_view, 5> kAuthKeys = {
    {kAuthMethod, kBootstrapRole, kBootstrapPasswordFile, kAuthUser, kAuthPassword}};

inline constexpr std::string_view kCatalog = "catalog";
inline constexpr std::string_view kCatalogName = "name";
inline constexpr std::string_view kCatalogLocation = "location";
inline constexpr std::string_view kCatalogStorage = "storage";
inline constexpr std::string_view kCatalogEndpoint = "endpoint";
inline constexpr std::string_view kCatalogOwnership = "ownership";
constexpr std::array<std::string_view, 5> kCatalogKeys = {
    {kCatalogName, kCatalogLocation, kCatalogStorage, kCatalogOwnership, kCatalogEndpoint}};

inline constexpr std::string_view kMetadataBackend = "backend";
inline constexpr std::string_view kMetadataPath = "path";
inline constexpr std::string_view kMetadataDsn = "dsn";
inline constexpr std::string_view kMetadataPoolSize = "pool_size";
constexpr std::array<std::string_view, 4> kMetadataKeys = {
    {kMetadataBackend, kMetadataPath, kMetadataDsn, kMetadataPoolSize}};

inline constexpr std::string_view kSessionServerVersion = "server_version";
inline constexpr std::string_view kSessionTimezone = "timezone";
constexpr std::array<std::string_view, 2> kSessionKeys = {
    {kSessionServerVersion, kSessionTimezone}};

constexpr std::array<std::string_view, 10> kSections = {
    {kServer, kAuth, kMetadata, kCatalog, kSession, kEngine, kTransaction, kCache, kServerless,
     kObjectStorage}};

inline constexpr std::string_view kObjectStorageEndpointUrl = "endpoint_url";
inline constexpr std::string_view kObjectStorageRegion = "region";
inline constexpr std::string_view kObjectStorageAccessKeyId = "access_key_id";
inline constexpr std::string_view kObjectStorageSecretAccessKey = "secret_access_key";
inline constexpr std::string_view kObjectStorageSessionToken = "session_token";
inline constexpr std::string_view kObjectStoragePathStyleAccess = "path_style_access";
inline constexpr std::string_view kObjectStorageAllowHttp = "allow_http";
constexpr std::array<std::string_view, 7> kObjectStorageKeys = {
    {kObjectStorageEndpointUrl, kObjectStorageRegion, kObjectStorageAccessKeyId,
     kObjectStorageSecretAccessKey, kObjectStorageSessionToken, kObjectStoragePathStyleAccess,
     kObjectStorageAllowHttp}};

inline constexpr std::string_view kServerlessEnabled = "enabled";
inline constexpr std::string_view kServerlessKubernetes = "kubernetes";
inline constexpr std::string_view kServerlessCoordinator = "coordinator";
inline constexpr std::string_view kServerlessWorker = "worker";
constexpr std::array<std::string_view, 4> kServerlessKeys = {
    {kServerlessEnabled, kServerlessKubernetes, kServerlessCoordinator, kServerlessWorker}};

inline constexpr std::string_view kKubernetesKubeconfig = "kubeconfig";
inline constexpr std::string_view kKubernetesApiServer = "api_server";
inline constexpr std::string_view kKubernetesNamespace = "namespace";
constexpr std::array<std::string_view, 3> kKubernetesKeys = {
    {kKubernetesKubeconfig, kKubernetesApiServer, kKubernetesNamespace}};

inline constexpr std::string_view kCoordinatorWorkerPodTemplateFile = "worker_pod_template_file";
inline constexpr std::string_view kCoordinatorMaxWorkerPods = "max_worker_pods";
inline constexpr std::string_view kCoordinatorBatchSize = "batch_size";
inline constexpr std::string_view kCoordinatorReconcileIntervalMs = "reconcile_interval_ms";
inline constexpr std::string_view kCoordinatorPlanTimeoutMs = "plan_timeout_ms";
constexpr std::array<std::string_view, 5> kCoordinatorKeys = {
    {kCoordinatorWorkerPodTemplateFile, kCoordinatorMaxWorkerPods, kCoordinatorBatchSize,
     kCoordinatorReconcileIntervalMs, kCoordinatorPlanTimeoutMs}};

inline constexpr std::string_view kWorkerPodName = "pod_name";
inline constexpr std::string_view kWorkerBatchSize = "batch_size";
inline constexpr std::string_view kWorkerTaskTimeoutMs = "task_timeout_ms";
inline constexpr std::string_view kWorkerIdleTimeoutMs = "idle_timeout_ms";
constexpr std::array<std::string_view, 4> kWorkerKeys = {
    {kWorkerPodName, kWorkerBatchSize, kWorkerTaskTimeoutMs, kWorkerIdleTimeoutMs}};

inline constexpr std::string_view kCacheWriterCacheEnabled = "writer_cache_enabled";
inline constexpr std::string_view kCacheWriterCacheMaxEntries = "writer_cache_max_entries";
constexpr std::array<std::string_view, 2> kCacheKeys = {
    {kCacheWriterCacheEnabled, kCacheWriterCacheMaxEntries}};

inline constexpr std::string_view kTransactionTimeoutSeconds = "transaction_timeout_seconds";
inline constexpr std::string_view kTransactionSnapshotRetentionSeconds =
    "snapshot_retention_seconds";
inline constexpr std::string_view kTransactionGcTaskClaimSeconds = "gc_task_claim_seconds";
constexpr std::array<std::string_view, 3> kTransactionKeys = {{kTransactionTimeoutSeconds,
                                                               kTransactionSnapshotRetentionSeconds,
                                                               kTransactionGcTaskClaimSeconds}};

inline constexpr std::string_view kEngineMemoryLimit = "memory_limit";
inline constexpr std::string_view kEngineThreads = "threads";
inline constexpr std::string_view kEngineAsyncThreads = "async_threads";
inline constexpr std::string_view kEngineTempDirectory = "temp_directory";
inline constexpr std::string_view kEngineMaxTempDirectorySize = "max_temp_directory_size";
inline constexpr std::string_view kEngineMaxStreamingBufferSize = "max_streaming_buffer_size";
inline constexpr std::string_view kEngineDynamicLibraryPath = "dynamic_library_path";
inline constexpr std::string_view kEngineRequireLibrarySignature = "require_library_signature";
inline constexpr std::string_view kEngineAiSecret = "ai_secret";
inline constexpr std::string_view kEngineAiModel = "ai_model";
inline constexpr std::string_view kEngineSecretDirectory = "secret_directory";
constexpr std::array<std::string_view, 11> kEngineKeys = {
    {kEngineMemoryLimit, kEngineThreads, kEngineAsyncThreads, kEngineTempDirectory,
     kEngineMaxTempDirectorySize, kEngineMaxStreamingBufferSize, kEngineDynamicLibraryPath,
     kEngineRequireLibrarySignature, kEngineAiSecret, kEngineAiModel, kEngineSecretDirectory}};
}

namespace config_value {
inline constexpr std::string_view kTrust = "trust";
inline constexpr std::string_view kScramSha256 = "scram-sha-256";
}

ServerConfig LoadConfigFile(const std::string& path);

std::string RenderConfig(const ServerConfig& config);

}
