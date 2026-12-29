#include "hyleon_server/config.hpp"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <toml++/toml.hpp>
#include <vector>

#include "catch.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/server.hpp"

namespace {

namespace key = hyleon::config_key;

std::filesystem::path ScratchDirectory() {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-config-test";
  std::filesystem::create_directories(directory);
  return directory;
}

std::string Write(const std::filesystem::path& name, std::string_view text) {
  const auto path = ScratchDirectory() / name;
  std::ofstream file(path);
  file << text;
  file.close();
  return path.string();
}

bool Refused(const std::string& text, std::string& message) {
  try {
    hyleon::LoadConfigFile(Write("refused.toml", text));
    return false;
  } catch (const std::exception& error) {
    message = error.what();
    return true;
  }
}

void RequireEveryKeyAuth(const hyleon::ServerConfig& config) {
  REQUIRE((config.wire.auth == hyleon::pgwire::AuthMethod::SCRAM));
  REQUIRE((config.bootstrap_role == "reader"));
  REQUIRE((config.bootstrap_password_file == "/srv/hyleon-password"));
  REQUIRE((config.legacy_auth_user == "oldreader"));
  REQUIRE((config.legacy_auth_password == "oldsecret"));
  REQUIRE((config.wire.server_version == "15.3"));
  REQUIRE((config.wire.timezone == "Asia/Shanghai"));
}

void RequireEveryKeyServerDetailed(const hyleon::ServerConfig& config) {
  REQUIRE((config.wire.port == 6543));
  REQUIRE((config.wire.max_connections == 7));
  REQUIRE((config.wire.shutdown_timeout_ms == 700));
  REQUIRE((config.default_catalog == "lake"));
  REQUIRE((config.default_storage_location == "/srv/storage"));
}

void RequireEveryKeyServer(const hyleon::ServerConfig& config) {
  REQUIRE((config.wire.host == "0.0.0.0"));
  RequireEveryKeyServerDetailed(config);
  RequireEveryKeyAuth(config);
  REQUIRE((config.metadata.backend == hyleon::metadata::MetadataBackend::Postgres));
  REQUIRE((config.metadata.dsn == "postgresql://control"));
  REQUIRE((config.metadata.pool_size == 12));
  REQUIRE((config.transaction.transaction_timeout_seconds == 120));
  REQUIRE((config.transaction.snapshot_retention_seconds == 3600));
  REQUIRE((config.transaction.gc_task_claim_seconds == 45));
}

void RequireEveryKeyObjectStorage(const hyleon::ServerConfig& config) {
  REQUIRE((config.object_storage.endpoint_url == "https://tos-s3.example.invalid"));
  REQUIRE((config.object_storage.region == "cn-beijing"));
  REQUIRE((config.object_storage.access_key_id == "AKEXAMPLE"));
  REQUIRE((config.object_storage.secret_access_key == "SKEXAMPLE"));
  REQUIRE((config.object_storage.session_token == "TOKENEXAMPLE"));
  REQUIRE(config.object_storage.path_style_access);
  REQUIRE(config.object_storage.allow_http);
}

void RequireDefaultMetadata(const hyleon::ServerConfig& config,
                            const std::filesystem::path& state) {
  REQUIRE(config.default_catalog.empty());
  REQUIRE(config.default_storage_location.empty());
  REQUIRE((config.metadata.backend == hyleon::metadata::MetadataBackend::Duckdb));
  REQUIRE((config.metadata.path == (state / "metadata.duckdb").string()));
  REQUIRE((config.metadata.pool_size == 8));
  REQUIRE((config.transaction.transaction_timeout_seconds == 86400));
  REQUIRE((config.transaction.snapshot_retention_seconds == 2592000));
  REQUIRE((config.transaction.gc_task_claim_seconds == 3600));
  REQUIRE(config.catalogs.empty());
}

void RequireDefaultWireEndpoints(const hyleon::ServerConfig& config) {
  REQUIRE((config.wire.host == "127.0.0.1"));
  REQUIRE((config.wire.port == 5432));
  REQUIRE((config.wire.max_connections == 128));
  REQUIRE((config.wire.shutdown_timeout_ms == 5000));
  REQUIRE((config.wire.connect_timeout_ms == 10000));
  REQUIRE((config.wire.idle_timeout_ms == 0));
  REQUIRE((config.wire.write_timeout_ms == 30000));
}

void RequireDefaultWireAuth(const hyleon::ServerConfig& config) {
  REQUIRE((config.wire.auth == hyleon::pgwire::AuthMethod::Trust));
  REQUIRE_FALSE(static_cast<bool>(config.wire.role_lookup));
  REQUIRE(config.bootstrap_role.empty());
  REQUIRE(config.bootstrap_password_file.empty());
  REQUIRE(config.legacy_auth_user.empty());
  REQUIRE(config.legacy_auth_password.empty());
  REQUIRE((config.wire.server_version == "16.0"));
  REQUIRE((config.wire.timezone == "UTC"));
}

void RequireDefaultWire(const hyleon::ServerConfig& config) {
  RequireDefaultWireEndpoints(config);
  RequireDefaultWireAuth(config);
}

void RequireDefaultServerless(const hyleon::ServerConfig& config) {
  REQUIRE_FALSE(config.serverless.enabled);
  REQUIRE(config.serverless.coordinator.kubeconfig.empty());
  REQUIRE((config.serverless.coordinator.api_server == "https://kubernetes.default.svc"));
  REQUIRE((config.serverless.coordinator.worker_namespace == "hyleon-workers"));
  REQUIRE(config.serverless.coordinator.worker_pod_template_file.empty());
  REQUIRE((config.serverless.coordinator.max_worker_pods == 8));
  REQUIRE((config.serverless.coordinator.batch_size == 16));
  REQUIRE((config.serverless.coordinator.reconcile_interval_ms == 1000));
  REQUIRE((config.serverless.coordinator.plan_timeout_ms == 3600000));
  REQUIRE(config.serverless.worker.pod_name.empty());
  REQUIRE((config.serverless.worker.batch_size == 16));
  REQUIRE((config.serverless.worker.task_timeout_ms == 3600000));
  REQUIRE((config.serverless.worker.idle_timeout_ms == 300000));
}

void RequireDefaultEngine(const hyleon::ServerConfig& config, const std::filesystem::path& state) {
  REQUIRE(config.engine.memory_limit.empty());
  REQUIRE(config.engine.threads.empty());
  REQUIRE((config.engine.threads_count == 0));
  REQUIRE((config.engine.async_threads_count == 0));
  REQUIRE(config.engine.max_temp_directory_size.empty());
  REQUIRE(config.engine.max_streaming_buffer_size.empty());
  REQUIRE((config.engine.temp_directory == (state / "hyleon-tmp").string()));
  REQUIRE((config.engine.secret_directory == (state / "secrets").string()));
}

void RequireEveryKeyEngine(const hyleon::ServerConfig& config, const std::string& temp_directory) {
  REQUIRE((config.engine.memory_limit == "2GB"));
  REQUIRE((config.engine.threads == "4"));
  REQUIRE((config.engine.threads_count == 4));
  REQUIRE((config.engine.async_threads == "2"));
  REQUIRE((config.engine.async_threads_count == 2));
  REQUIRE((config.engine.temp_directory == temp_directory));
  REQUIRE((config.engine.secret_directory ==
           (std::filesystem::temp_directory_path() / "secrets").string()));
  REQUIRE((config.engine.max_temp_directory_size == "1GB"));
  REQUIRE((config.engine.max_streaming_buffer_size == "4MB"));
}

struct RefusalCase {
  std::string text;
  std::vector<std::string> fragments;
};

void RequireRefusals(const std::vector<RefusalCase>& cases) {
  std::string message;
  for (const auto& entry : cases) {
    INFO(entry.text);
    REQUIRE(Refused(entry.text, message));
    for (const auto& fragment : entry.fragments) {
      REQUIRE((message.find(fragment) != std::string::npos));
    }
  }
}

std::string ScratchMetadata(std::string_view name) {
  return "[metadata_store]\npath = \"" + (ScratchDirectory() / name).string() + "\"\n";
}

std::vector<RefusalCase> EngineRefusalCases(const std::string& metadata, const std::string& spill,
                                            const std::string& async_only,
                                            const std::string& catalogs) {
  return {
      {"[engine]\nmemory_limt = \"1GB\"\n", {"memory_limt", "memory_limit"}},
      {metadata + "[engine]\ntemp_directory = \".tmp\"\n", {"absolute", "temp_directory"}},
      {metadata + "[engine]\nsecret_directory = \"secrets\"\n", {"absolute", "secret_directory"}},
      {metadata + "[engine]\ntemp_directory = \"" + spill + "\"\nsecret_directory = \"secrets\"\n",
       {"absolute", "secret_directory"}},
      {"[engine]\nthreads = \"many\"\n", {"engine.threads", "positive integer"}},
      {"[engine]\nthreads = \"-4\"\n", {"engine.threads"}},
      {"[engine]\nthreads = \"0\"\n", {"engine.threads"}},
      {"[engine]\nthreads = \"4097\"\n", {"4096"}},
      {"[engine]\nthreads = \"99999999999999999999\"\n", {"engine.threads"}},
      {"[engine]\nthreads = \"4 \"\n", {"engine.threads"}},
      {"[engine]\nthreads = 4\n", {"engine.threads"}},
      {async_only + "[engine]\nasync_threads = \"8\"\n",
       {"engine.async_threads", "engine.threads"}},
      {"[engine]\nthreads = \"4\"\nasync_threads = \"many\"\n", {"engine.async_threads"}},
      {catalogs + "[[catalog]]\nname = \"lake\"\nlocation = \"lake\"\n", {"absolute"}},
      {catalogs + "[[catalog]]\nname = \"lake\"\nlocation = \"/srv/data/lake\"\n"
                  "[[catalog]]\nname = \"other\"\nlocation = \"/srv/data/Lake\"\n",
       {"one location"}},
  };
}

std::vector<RefusalCase> ServerRefusalCases(const std::string& metadata) {
  return {
      {"[auth]\nmethod = \"md5\"\n", {"auth.method", "scram-sha-256"}},
      {"[auth]\nmethod = \"password\"\n", {"auth.method", "scram-sha-256"}},
      {metadata + "[server]\nhost = \"0.0.0.0\"\n[auth]\nmethod = \"trust\"\n",
       {"trust", "loopback"}},
      {"[metadata_store]\ntype = \"postgres\"\n", {"dsn"}},
      {"[metadata_store]\ntype = \"sqlite\"\n", {"sqlite"}},
      {"[metadata_store]\ntype = \"duckdb\"\n", {"metadata_store.path", "absolute"}},
      {"[metadata_store]\npath = \"hyleon_metadata.duckdb\"\n", {"absolute"}},
      {"[metadata_store]\npath = \"state/metadata.duckdb\"\n", {"absolute"}},
      {metadata + "[server]\nport = 70000\n", {"65535"}},
      {"[server]\nport = 70000\n", {"65535"}},
      {"[server]\nmax_connections = 0\n", {"positive"}},
      {"[server]\nshutdown_timeout_ms = 0\n", {"positive"}},
      {"[server]\nconnect_timeout_ms = 0\n", {"positive"}},
      {"[server]\nconnect_timeout_ms = -1\n", {"positive"}},
      {"[server]\nidle_timeout_ms = -1\n", {"not be negative"}},
      {"[server]\nwrite_timeout_ms = -1\n", {"not be negative"}},
      {"[[catalog]]\nname = \"lake\"\n", {"location"}},
      {"[[catalog]]\nlocation = \"/srv/lake\"\n", {"name"}},
      {"[[catalog]]\nname = \"lake\"\nlocation = \"/srv/lake\"\npaths = \"x\"\n", {"paths"}},
      {"[[catalog]]\nname = \"lake\"\nlocation = \"ns\"\ntype = \"remote\"\n", {"endpoint"}},
      {"[[catalog]]\nname = \"lake\"\nlocation = \"/srv/lake\"\nendpoint_url = \"https://ns\"\n",
       {"remote"}},
      {"[[catalog]]\nname = \"lake\"\nlocation = \"/srv/lake\"\nownership = \"read-write\"\n",
       {"managed"}},
      {"[[catalog]]\nname = \"lake\"\nlocation = \"/srv/lake\"\nownership = \"owner\"\n",
       {"managed"}},
      {"[[catalog]]\nname = \"lake\"\nlocation = \"/srv/a\"\n"
       "[[catalog]]\nname = \"lake\"\nlocation = \"/srv/b\"\n",
       {"twice"}},
      {"[catalog]\nname = \"lake\"\nlocation = \"/srv/lake\"\n", {"[[catalog]]"}},
      {"[[catalogs]]\nname = \"lake\"\nlocation = \"/srv/lake\"\n", {"catalogs", "catalog"}},
  };
}

}

TEST_CASE("the defaults of an empty file", "[server_config]") {
  const auto state = ScratchDirectory() / "state";
  const std::string text = "[metadata_store]\npath = \"" + (state / "metadata.duckdb").string() + "\"\n";
  const hyleon::ServerConfig config = hyleon::LoadConfigFile(Write("defaults.toml", text));

  RequireDefaultWire(config);
  RequireDefaultMetadata(config, state);
  RequireDefaultEngine(config, state);
  RequireDefaultServerless(config);
}

TEST_CASE("every key a deployment can set", "[server_config]") {
  const std::string temp_directory = (ScratchDirectory() / "spill").string();
  const std::string text =
      "[server]\nhost = \"0.0.0.0\"\nport = 6543\nmax_connections = 7\n"
      "shutdown_timeout_ms = 700\n"
      "default_catalog = \"lake\"\n"
      "default_catalog_location = \"/srv/storage\"\n"
      "[auth]\nmethod = \"scram-sha-256\"\nbootstrap_role = \"reader\"\n"
      "bootstrap_password_file = \"/srv/hyleon-password\"\n"
      "user = \"oldreader\"\npassword = \"oldsecret\"\n"
      "[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\npool_size = 12\n"
      "[session]\nserver_version = \"15.3\"\ntimezone = \"Asia/Shanghai\"\n"
      "[engine]\nmemory_limit = \"2GB\"\nthreads = \"4\"\nasync_threads = \"2\"\n"
      "temp_directory = \"" +
      temp_directory +
      "\"\nmax_temp_directory_size = \"1GB\"\n"
      "max_streaming_buffer_size = \"4MB\"\n"
      "[transaction]\ntimeout_seconds = 120\n"
      "snapshot_retention_seconds = 3600\n"
      "gc_task_claim_seconds = 45\n"
      "[serverless]\nenabled = true\n"
      "[serverless.kubernetes]\nkubeconfig = \"/tmp/kubeconfig\"\n"
      "api_server = \"https://kube.example\"\nnamespace = \"hyleon-workers\"\n"
      "[serverless.coordinator]\n"
      "worker_pod_template_file = \"/etc/hyleon/worker-pod.json\"\n"
      "max_worker_pods = 4\nbatch_size = 8\nreconcile_interval_ms = 500\n"
      "plan_timeout_ms = 120000\n"
      "[serverless.worker]\npod_name = \"hyleon-worker-0\"\n"
      "batch_size = 8\ntask_timeout_ms = 1500\nidle_timeout_ms = 5000\n";
  const hyleon::ServerConfig config = hyleon::LoadConfigFile(Write("every.toml", text));

  RequireEveryKeyServer(config);
  RequireEveryKeyEngine(config, temp_directory);
  REQUIRE((config.object_storage.endpoint_url.empty()));
  REQUIRE(config.serverless.enabled);
  REQUIRE((config.serverless.coordinator.kubeconfig == "/tmp/kubeconfig"));
  REQUIRE((config.serverless.coordinator.api_server == "https://kube.example"));
  REQUIRE((config.serverless.coordinator.worker_namespace == "hyleon-workers"));
  REQUIRE(
      (config.serverless.coordinator.worker_pod_template_file == "/etc/hyleon/worker-pod.json"));
  REQUIRE((config.serverless.coordinator.max_worker_pods == 4));
  REQUIRE((config.serverless.coordinator.batch_size == 8));
  REQUIRE((config.serverless.coordinator.reconcile_interval_ms == 500));
  REQUIRE((config.serverless.coordinator.plan_timeout_ms == 120000));
  REQUIRE((config.serverless.worker.pod_name == "hyleon-worker-0"));
  REQUIRE((config.serverless.worker.batch_size == 8));
  REQUIRE((config.serverless.worker.task_timeout_ms == 1500));
  REQUIRE((config.serverless.worker.idle_timeout_ms == 5000));
}

TEST_CASE("every object storage key a deployment can set", "[server_config]") {
  const std::string text =
      "[metadata_store]\npath = \"" + (ScratchDirectory() / "object-storage.duckdb").string() +
      "\"\n[object_store]\nendpoint_url = \"https://tos-s3.example.invalid\"\n"
      "region = \"cn-beijing\"\naccess_key_id = \"AKEXAMPLE\"\n"
      "secret_access_key = \"SKEXAMPLE\"\nsession_token = \"TOKENEXAMPLE\"\n"
      "path_style_access = true\nallow_http = true\n";
  const hyleon::ServerConfig config =
      hyleon::LoadConfigFile(Write("object-storage.toml", text));
  RequireEveryKeyObjectStorage(config);
  const std::string rendered = hyleon::RenderConfig(config);
  REQUIRE((rendered.find("AKEXAMPLE") != std::string::npos));
  REQUIRE((rendered.find("SKEXAMPLE") == std::string::npos));
  REQUIRE((rendered.find("TOKENEXAMPLE") == std::string::npos));
}

TEST_CASE("the server bounds a deployment can set", "[server_config]") {
  const std::string text =
      "[server]\nmax_connections = 2147483647\nshutdown_timeout_ms = 2147483647\n"
      "[metadata_store]\npath = \"" +
      (ScratchDirectory() / "bounds.duckdb").string() + "\"\n";
  const hyleon::ServerConfig config = hyleon::LoadConfigFile(Write("bounds.toml", text));

  REQUIRE((config.wire.max_connections == std::numeric_limits<int>::max()));
  REQUIRE((config.wire.shutdown_timeout_ms == std::numeric_limits<int>::max()));
}

TEST_CASE("the message size a deployment sets and the default it inherits", "[server_config]") {
  const hyleon::ServerConfig defaults = hyleon::LoadConfigFile(
      Write("message-default.toml", ScratchMetadata("message-default.duckdb")));
  REQUIRE((defaults.wire.max_message_size == hyleon::pgwire::kMaximumMaxMessageSize));

  const std::string text =
      "[server]\nmax_message_size = " + std::to_string(hyleon::pgwire::kMinimumMaxMessageSize) +
      "\n" + ScratchMetadata("message-min.duckdb");
  const hyleon::ServerConfig minimum = hyleon::LoadConfigFile(Write("message-min.toml", text));
  REQUIRE((minimum.wire.max_message_size == hyleon::pgwire::kMinimumMaxMessageSize));
}

TEST_CASE("a parse error names the line and column it stopped at", "[server_config]") {
  const std::string text = "[server]\nport = = 5432\n";
  std::string message;
  REQUIRE(Refused(text, message));
  REQUIRE((message.find(":2:") != std::string::npos));
}

TEST_CASE("an unreadable config file names the path it could not read", "[server_config]") {
  const auto absent = (ScratchDirectory() / "absent.toml").string();
  std::filesystem::remove(absent);
  std::string message;
  try {
    hyleon::LoadConfigFile(absent);
    FAIL("a missing config file was accepted");
  } catch (const std::exception& error) {
    message = error.what();
  }
  REQUIRE((message.find(absent) != std::string::npos));
  REQUIRE((message.find("could not be opened") != std::string::npos));
}

TEST_CASE("the engine thread counts a deployment sets", "[server_config]") {
  const std::string text = "[metadata_store]\npath = \"" +
                           (ScratchDirectory() / "threads.duckdb").string() +
                           "\"\n[engine]\nthreads = \"4096\"\nasync_threads = \"2\"\n";
  const hyleon::ServerConfig config = hyleon::LoadConfigFile(Write("threads.toml", text));

  REQUIRE((config.engine.threads == "4096"));
  REQUIRE((config.engine.threads_count == 4096));
  REQUIRE((config.engine.async_threads == "2"));
  REQUIRE((config.engine.async_threads_count == 2));
}

TEST_CASE("the engine secret directory a deployment configures", "[server_config]") {
  const auto state = ScratchDirectory() / "secrets-state";
  const std::string metadata =
      "[metadata_store]\npath = \"" + (state / "metadata.duckdb").string() + "\"\n";
  const std::string temp_directory = (ScratchDirectory() / "secrets-spill").string();
  const std::string secret_directory = (ScratchDirectory() / "stored-secrets").string();

  const hyleon::ServerConfig defaults =
      hyleon::LoadConfigFile(Write("secrets_none.toml", metadata));
  REQUIRE((defaults.engine.temp_directory == (state / "hyleon-tmp").string()));
  REQUIRE((defaults.engine.secret_directory == (state / "secrets").string()));

  const std::string temp_only_text =
      metadata + "[engine]\ntemp_directory = \"" + temp_directory + "\"\n";
  const hyleon::ServerConfig temp_only =
      hyleon::LoadConfigFile(Write("secrets_temp_only.toml", temp_only_text));
  REQUIRE((temp_only.engine.temp_directory == temp_directory));
  REQUIRE((temp_only.engine.secret_directory == (state / "secrets").string()));

  const std::string secret_only_text =
      metadata + "[engine]\nsecret_directory = \"" + secret_directory + "\"\n";
  const hyleon::ServerConfig secret_only =
      hyleon::LoadConfigFile(Write("secrets_only.toml", secret_only_text));
  REQUIRE((secret_only.engine.temp_directory == (state / "hyleon-tmp").string()));
  REQUIRE((secret_only.engine.secret_directory == secret_directory));

  const std::string both_text = metadata + "[engine]\ntemp_directory = \"" + temp_directory +
                                "\"\nsecret_directory = \"" + secret_directory + "\"\n";
  const hyleon::ServerConfig both = hyleon::LoadConfigFile(Write("secrets_both.toml", both_text));
  REQUIRE((both.engine.temp_directory == temp_directory));
  REQUIRE((both.engine.secret_directory == secret_directory));

  const hyleon::ServerConfig reloaded = hyleon::LoadConfigFile(
      Write("secrets_temp_only_again.toml", hyleon::RenderConfig(temp_only)));
  REQUIRE((reloaded.engine.temp_directory == temp_directory));
  REQUIRE((reloaded.engine.secret_directory == temp_only.engine.secret_directory));
  REQUIRE((reloaded.engine.secret_directory == (state / "secrets").string()));
}

TEST_CASE("the catalogs a deployment declares", "[server_config]") {
  const std::string text = "[metadata_store]\npath = \"" +
                           (ScratchDirectory() / "catalogs.duckdb").string() +
                           "\"\n"
                           "[[catalog]]\nname = \"lake\"\nlocation = \"/srv/lake\"\n"
                           "[[catalog]]\nname = \"archive\"\nlocation = "
                           "\"oss://bucket/archive\"\nownership = \"read-only\"\n";
  const hyleon::ServerConfig config = hyleon::LoadConfigFile(Write("catalogs.toml", text));

  REQUIRE((config.catalogs.size() == 2));
  REQUIRE((config.catalogs[0].name == "lake"));
  REQUIRE((config.catalogs[0].location == "/srv/lake"));
  REQUIRE((config.catalogs[0].ownership == hyleon::metadata::CatalogOwnership::Managed));
  REQUIRE((config.catalogs[0].storage == hyleon::metadata::CatalogStorage::Local));
  REQUIRE((config.catalogs[1].name == "archive"));
  REQUIRE((config.catalogs[1].location == "oss://bucket/archive"));
  REQUIRE((config.catalogs[1].ownership == hyleon::metadata::CatalogOwnership::ReadOnly));
  REQUIRE(config.catalogs[1].ReadOnly());

  const std::string rendered = hyleon::RenderConfig(config);
  const std::string again =
      hyleon::RenderConfig(hyleon::LoadConfigFile(Write("catalogs_again.toml", rendered)));
  REQUIRE((rendered == again));
  REQUIRE((again.find("/srv/lake") != std::string::npos));
  REQUIRE((again.find("oss://bucket/archive") != std::string::npos));
}

TEST_CASE("rendering a configuration round trips", "[server_config]") {
  const std::string text =
      "[server]\nport = 6543\n[auth]\nmethod = \"scram-sha-256\"\n"
      "bootstrap_role = \"reader\"\nbootstrap_password_file = \"/srv/password\"\n"
      "password = \"secret\"\n[metadata_store]\npath = \"" +
      (ScratchDirectory() / "roundtrip.duckdb").string() + "\"\n[engine]\nthreads = \"8\"\n";
  const hyleon::ServerConfig config = hyleon::LoadConfigFile(Write("roundtrip.toml", text));
  const std::string rendered = hyleon::RenderConfig(config);

  const std::string again =
      hyleon::RenderConfig(hyleon::LoadConfigFile(Write("again.toml", rendered)));
  REQUIRE((rendered == again));
  REQUIRE((rendered.find("\"secret\"") == std::string::npos));

  const auto document = toml::parse_file(Write("parsed.toml", rendered));
  REQUIRE((document[key::kServer][key::kServerPort].value<int64_t>() == 6543));
  REQUIRE((document[key::kAuth][key::kAuthMethod].value<std::string>() == "scram-sha-256"));
  REQUIRE((document[key::kAuth][key::kBootstrapRole].value<std::string>() == "reader"));
  REQUIRE(
      (document[key::kAuth][key::kBootstrapPasswordFile].value<std::string>() == "/srv/password"));
  REQUIRE((document[key::kEngine][key::kEngineThreads].value<std::string>() == "8"));
  REQUIRE((document[key::kEngine][key::kEngineTempDirectory].value<std::string>() ==
           config.engine.temp_directory));
  REQUIRE((document[key::kServerless][key::kServerlessEnabled].value<bool>() == false));
  REQUIRE((document[key::kServerless][key::kServerlessCoordinator][key::kCoordinatorBatchSize]
               .value<int64_t>() == 16));
  REQUIRE((config.engine.threads_count == 8));
  REQUIRE((config.engine.async_threads_count == 0));
}

TEST_CASE("the files a deployment refuses", "[server_config]") {
  const std::string state = ScratchMetadata("refused-state.duckdb");
  const std::string async_only = ScratchMetadata("async_only.duckdb");
  const std::string catalogs = ScratchMetadata("catalogs.duckdb");
  const std::string spill = (ScratchDirectory() / "refused-spill").string();

  RequireRefusals(ServerRefusalCases(state));
  RequireRefusals(EngineRefusalCases(state, spill, async_only, catalogs));
}

TEST_CASE("the transaction bounds a deployment exceeds", "[server_config]") {
  RequireRefusals({
      {"[transaction]\ntimeout_seconds = 0\n",
       {"transaction.timeout_seconds", "must be positive"}},
      {"[transaction]\ngc_task_claim_seconds = 0\n",
       {"transaction.gc_task_claim_seconds", "must be positive"}},
      {"[transaction]\nsnapshot_retention_seconds = -1\n",
       {"transaction.snapshot_retention_seconds", "must not be negative"}},
  });
}

TEST_CASE("the server bounds a deployment exceeds", "[server_config]") {
  RequireRefusals({
      {"[server]\nmax_connections = 2147483648\n", {"server.max_connections", "2147483647"}},
      {"[server]\nmax_connections = 4294967297\n", {"server.max_connections"}},
      {"[server]\nshutdown_timeout_ms = 2147483648\n",
       {"server.shutdown_timeout_ms", "2147483647"}},
      {"[server]\nshutdown_timeout_ms = 4294967296\n", {"server.shutdown_timeout_ms"}},
      {"[server]\nmax_message_size = " +
           std::to_string(hyleon::pgwire::kMinimumMaxMessageSize - 1) + "\n",
       {"server.max_message_size", std::to_string(hyleon::pgwire::kMinimumMaxMessageSize)}},
      {"[server]\nmax_message_size = " +
           std::to_string(hyleon::pgwire::kMaximumMaxMessageSize + 1) + "\n",
       {"server.max_message_size", std::to_string(hyleon::pgwire::kMaximumMaxMessageSize)}},
  });
}

TEST_CASE("the serverless settings a deployment refuses", "[server_config]") {
  const auto state = ScratchDirectory() / "serverless-state";
  const std::string metadata =
      "[metadata_store]\npath = \"" + (state / "metadata.duckdb").string() + "\"\n";
  RequireRefusals({
      {metadata + "[serverless]\nenabled = true\n", {"serverless", "postgres"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless]\nenabled = \"yes\"\n",
       {"serverless.enabled", "a boolean"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless]\nbogus = 1\n",
       {"unknown key serverless.bogus", "enabled, kubernetes, coordinator, worker"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.kubernetes]\nbogus = 1\n",
       {"unknown key serverless.kubernetes.bogus", "kubeconfig, api_server, namespace"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.kubernetes]\nkubeconfig = 1\n",
       {"serverless.kubernetes.kubeconfig", "a string"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.coordinator]\nmax_worker_pods = 0\n",
       {"serverless.coordinator.max_worker_pods", "positive"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.coordinator]\nbatch_size = 0\n",
       {"serverless.coordinator.batch_size", "positive"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.coordinator]\nreconcile_interval_ms = 0\n",
       {"serverless.coordinator.reconcile_interval_ms", "positive"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.coordinator]\nplan_timeout_ms = 0\n",
       {"serverless.coordinator.plan_timeout_ms", "positive"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.coordinator]\nbogus = 1\n",
       {"unknown key serverless.coordinator.bogus",
        "worker_pod_template_file, max_worker_pods, batch_size, reconcile_interval_ms, "
        "plan_timeout_ms"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.worker]\nbatch_size = 0\n",
       {"serverless.worker.batch_size", "positive"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.worker]\ntask_timeout_ms = 0\n",
       {"serverless.worker.task_timeout_ms", "positive"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.worker]\nidle_timeout_ms = 0\n",
       {"serverless.worker.idle_timeout_ms", "positive"}},
      {"[metadata_store]\ntype = \"postgres\"\ndsn = \"postgresql://control\"\n"
       "[serverless.worker]\nbogus = 1\n",
       {"unknown key serverless.worker.bogus",
        "pod_name, batch_size, task_timeout_ms, idle_timeout_ms"}},
      {"[serverless]\nbogus = 1\n", {"unknown key serverless.bogus"}},
      {"[serverless]\nkubernetes = 1\n", {"serverless.kubernetes", "table"}},
      {"[serverless.kubernetes]\napi_server = 1\n",
       {"serverless.kubernetes.api_server", "a string"}},
  });
}

TEST_CASE("the value types a deployment refuses", "[server_config]") {
  RequireRefusals({
      {"[server]\nport = \"5433\"\n", {"refused.toml", "server.port", "an integer"}},
      {"[server]\nmax_connections = 3.5\n", {"server.max_connections", "an integer"}},
      {"[server]\nmax_connections = \"128\"\n", {"server.max_connections", "an integer"}},
      {"[server]\nshutdown_timeout_ms = true\n", {"server.shutdown_timeout_ms", "an integer"}},
      {"[server]\nmax_message_size = \"1MB\"\n", {"server.max_message_size", "an integer"}},
      {"[server]\nhost = 42\n", {"server.host", "a string"}},
      {"[auth]\nmethod = 1\n", {"auth.method", "a string"}},
      {"[metadata_store]\ntype = true\n", {"metadata_store.type", "a string"}},
      {"[session]\ntimezone = 8\n", {"session.timezone", "a string"}},
      {"[engine]\nmemory_limit = 2147483648\n", {"engine.memory_limit", "a string"}},
      {"[engine]\nrequire_library_signature = \"yes\"\n",
       {"engine.require_library_signature", "a boolean"}},
      {"[[catalog]]\nname = 1\nlocation = \"/srv/lake\"\n", {"catalog.name", "a string"}},
      {"server = 1\n", {"refused.toml", "server", "table"}},
      {"auth = \"trust\"\n", {"auth", "table"}},
      {"engine = 4\n", {"engine", "table"}},
  });
}
