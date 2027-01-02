#include <signal.h>  // NOLINT(modernize-deprecated-headers)
#include <unistd.h>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include "hyleon/common/failure/errors.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/server.hpp"
#include "hyleon/pgwire/server_diagnostics.hpp"
#include "hyleon/server/arguments.hpp"
#include "hyleon/server/config.hpp"
#include "hyleon/server/dag_coordinator.hpp"
#include "hyleon/server/dag_store.hpp"
#include "hyleon/server/dag_worker.hpp"
#include "hyleon/server/engine.hpp"
#include "hyleon/dag/submit.hpp"
#include "hyleon/dag/observation.hpp"

using namespace ::hyleon::common;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;
using namespace ::hyleon::server;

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

void ReportStartupFailure(std::string_view stage) {
  ::hyleon::pgwire::LogServerDiagnostic(
      stage, ": ",
      ::hyleon::common::DescribeCaughtException("the operation gave no reason").message);
}

int StartServer(::hyleon::pgwire::PgWireServer& server) {
  std::string listen_error;
  if (!server.Start(listen_error)) {
    ::hyleon::pgwire::LogServerDiagnostic(listen_error);
    return 1;
  }
  WakeFd() = server.WakeFd();
  if (std::signal(SIGINT, HandleStopSignal) == SIG_ERR ||
      std::signal(SIGTERM, HandleStopSignal) == SIG_ERR ||
      std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    ::hyleon::pgwire::LogServerDiagnostic("could not install the signal handlers");
    return 1;
  }
  return 0;
}

void PrintListeningSummary(const ::hyleon::server::ServerConfig& config,
                           const ::hyleon::pgwire::PgWireServer& server,
                           const ::hyleon::server::EngineRuntime& runtime) {
  std::cout << "hyleon-server: role=coordinator listening on " << config.wire.host << ":"
            << server.BoundPort()
            << " metadata=" << ::hyleon::metadata::NameOf(config.metadata.backend)
            << " default_catalog=" << config.default_catalog << " catalogs=";
  for (size_t index = 0; index < runtime.attached.size(); index++) {
    if (index > 0) {
      std::cout << ",";
    }
    std::cout << runtime.attached[index].name << "=" << runtime.attached[index].location
              << (runtime.attached[index].ReadOnly() ? "(read only)" : "");
  }
  std::cout << " functions=" << runtime.functions.restored
            << " functions_disabled=" << runtime.functions.disabled
            << " functions_changed=" << runtime.functions.changed
            << " functions_skipped=" << runtime.functions.skipped
            << " serverless=" << (config.serverless.enabled ? "true" : "false")
            << " catalogs_skipped=";
  for (size_t index = 0; index < runtime.unserved.size(); index++) {
    if (index > 0) {
      std::cout << ",";
    }
    std::cout << runtime.unserved[index];
  }
  std::cout << '\n' << std::flush;
}

int ServeUntilStopped(::hyleon::pgwire::PgWireServer& server) {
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

int RunCoordinator(::hyleon::server::ServerConfig& config) {
  ::hyleon::server::EngineRuntime runtime;
  try {
    runtime = ::hyleon::server::StartEngine(config);
  } catch (const std::exception& error) {
    ::hyleon::pgwire::LogServerDiagnostic(error.what());
    return 1;
  }

  std::unique_ptr<::hyleon::server::DagStore> dag_store;
  std::unique_ptr<::hyleon::server::DagStoreObservationSource> dag_observation;
  std::unique_ptr<::hyleon::server::ServerlessPodClient> pod_client;
  std::unique_ptr<::hyleon::server::DagCoordinator> dag_coordinator;
  if (config.serverless.enabled) {
    if (config.metadata.backend != ::hyleon::metadata::MetadataBackend::Postgres) {
      ::hyleon::pgwire::LogServerDiagnostic(
          "serverless execution requires [metadata_store] type = \"postgres\"");
      return 2;
    }
    try {
      dag_store = std::make_unique<::hyleon::server::DagStore>(config.metadata.dsn);
      dag_store->Initialize();
      dag_observation =
          std::make_unique<::hyleon::server::DagStoreObservationSource>(*dag_store);
      ::hyleon::dag::SetDagObservationSource(dag_observation.get());
      pod_client = ::hyleon::server::MakeKubernetesPodClient(config.serverless.coordinator);
      auto pod_template = ::hyleon::server::ServerlessWorkerPodTemplate::Load(
          config.serverless.coordinator.worker_pod_template_file);
      dag_coordinator = std::make_unique<::hyleon::server::DagCoordinator>(
          config.serverless.coordinator, *dag_store, *pod_client, std::move(pod_template));
      ::hyleon::dag::SetPlanSubmitter(
          [coordinator = dag_coordinator.get()](const ::hyleon::dag::PlanSubmitRequest& request) {
            return coordinator->Submit(request);
          });
      dag_coordinator->Start();
    } catch (const std::exception& error) {
      ::hyleon::pgwire::LogServerDiagnostic("could not start serverless DAG coordinator: ",
                                            error.what());
      return 1;
    }
  }

  ::hyleon::pgwire::PgWireServer server(runtime.database, config.wire);
  if (StartServer(server) != 0) {
    ::hyleon::dag::SetPlanSubmitter({});
    ::hyleon::dag::SetDagObservationSource(nullptr);
    return 1;
  }
  PrintListeningSummary(config, server, runtime);
  const int result = ServeUntilStopped(server);
  ::hyleon::dag::SetPlanSubmitter({});
  ::hyleon::dag::SetDagObservationSource(nullptr);
  if (dag_coordinator) dag_coordinator->Stop();
  return result;
}

int RunWorker(::hyleon::server::ServerConfig& config) {
  if (!config.serverless.enabled) {
    ::hyleon::pgwire::LogServerDiagnostic("worker role requires [serverless] enabled = true");
    return 2;
  }
  if (config.metadata.backend != ::hyleon::metadata::MetadataBackend::Postgres) {
    ::hyleon::pgwire::LogServerDiagnostic(
        "worker role requires [metadata_store] type = \"postgres\"");
    return 2;
  }
  ::hyleon::server::EngineRuntime runtime;
  try {
    runtime = ::hyleon::server::StartEngine(config);
  } catch (const std::exception& error) {
    ::hyleon::pgwire::LogServerDiagnostic(error.what());
    return 1;
  }
  ::hyleon::server::WorkerConfig worker = config.serverless.worker;
  worker.metadata_dsn = config.metadata.dsn;
  std::string pod_name = worker.pod_name;
  if (pod_name.empty()) {
    if (const char* env = std::getenv("POD_NAME"); env != nullptr && env[0] != '\0') {
      pod_name = env;
    } else if (const char* env = std::getenv("HOSTNAME"); env != nullptr && env[0] != '\0') {
      pod_name = env;
    } else {
      pod_name = "hyleon-worker-local";
    }
  }
  std::string pod_ip = "127.0.0.1";
  if (const char* env = std::getenv("POD_IP"); env != nullptr && env[0] != '\0') {
    pod_ip = env;
  }
  ::hyleon::server::DagWorker dag_worker(
      worker, pod_name, pod_ip,
      [&runtime, &config]() { return ::hyleon::server::OpenSessionConnection(runtime, config); });
  dag_worker.Run();
  return 0;
}

}

int main(int argc, char** argv) {
  try {
    ::hyleon::server::Arguments arguments;
    const ::hyleon::server::ArgumentAction action = ::hyleon::server::ParseArguments(
        argc, argv, arguments, HYLEON_SERVER_VERSION, std::cout, std::cerr);
    if (action == ::hyleon::server::ArgumentAction::ExitOk) {
      return 0;
    }
    if (action == ::hyleon::server::ArgumentAction::ExitUsage) {
      return 2;
    }
    ::hyleon::server::ServerConfig config;
    try {
      config = ::hyleon::server::LoadConfigFile(arguments.config_path);
    } catch (...) {
      ReportStartupFailure("could not load the configuration");
      return 2;
    }
    if (arguments.print_config) {
      std::cout << ::hyleon::server::RenderConfig(config);
      return 0;
    }
    if (arguments.role == ::hyleon::server::ServerRole::Worker) {
      return RunWorker(config);
    }
    return RunCoordinator(config);
  } catch (const std::exception& error) {
    try {
      ::hyleon::pgwire::LogServerDiagnostic(error.what());
    } catch (...) {
      (void)0;
    }
    return 1;
  } catch (...) {
    try {
      ::hyleon::pgwire::LogServerDiagnostic("the server failed with an unknown exception");
    } catch (...) {
      (void)0;
    }
    return 1;
  }
}
