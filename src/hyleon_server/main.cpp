#include <unistd.h>
#include <csignal>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include "hyleon_server/arguments.hpp"
#include "hyleon_server/config.hpp"
#include "hyleon_server/coordinator.hpp"
#include "hyleon_server/engine.hpp"
#include "hyleon_server/maintenance_controller.hpp"
#include "hyleon_server/maintenance_extension.hpp"
#include "hyleon_server/maintenance_task_handler.hpp"
#include "hyleon_server/pod_client.hpp"
#include "hyleon_server/task_store.hpp"
#include "hyleon_server/worker.hpp"
#include "hyleon_server/worker_pod_template.hpp"
#include "pgwire/errors.hpp"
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

void ReportStartupFailure(std::string_view stage) {
  hyleon::pgwire::LogServerDiagnostic(
      stage, ": ", hyleon::pgwire::DescribeCaughtException("the operation gave no reason").message);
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
                           const hyleon::server::EngineRuntime& runtime) {
  std::cout << "hyleon-server: role=coordinator listening on " << config.wire.host << ":"
            << server.BoundPort()
            << " metadata=" << hyleon::metadata::NameOf(config.metadata.backend)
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

int RunCoordinator(hyleon::ServerConfig& config) {
  hyleon::server::EngineRuntime runtime;
  try {
    runtime = hyleon::server::StartEngine(config, true);
  } catch (const std::exception& error) {
    hyleon::pgwire::LogServerDiagnostic(error.what());
    return 1;
  }

  std::unique_ptr<hyleon::coordinator::TaskStore> task_store;
  std::unique_ptr<hyleon::coordinator::PodClient> pod_client;
  std::unique_ptr<hyleon::coordinator::Coordinator> coordinator;
  if (config.serverless.enabled) {
    if (config.serverless.coordinator.worker_pod_template_file.empty()) {
      hyleon::pgwire::LogServerDiagnostic(
          "serverless is enabled but [serverless.coordinator] worker_pod_template_file is empty");
      return 1;
    }
    try {
      hyleon::coordinator::WorkerPodTemplate pod_template =
          hyleon::coordinator::WorkerPodTemplate::Load(
              config.serverless.coordinator.worker_pod_template_file);
      task_store = std::make_unique<hyleon::coordinator::TaskStore>(config.metadata.dsn);
      pod_client = hyleon::coordinator::MakeKubernetesPodClient(config.serverless.coordinator);
      coordinator = std::make_unique<hyleon::coordinator::Coordinator>(
          config.serverless.coordinator, *task_store, *pod_client, std::move(pod_template));
      coordinator->Start();
    } catch (const std::exception& error) {
      hyleon::pgwire::LogServerDiagnostic("could not start the serverless coordinator: ",
                                          error.what());
      return 1;
    }
  }

  std::unique_ptr<hyleon::maintenance::MaintenanceController> maintenance;
  try {
    maintenance = std::make_unique<hyleon::maintenance::MaintenanceController>(
        config, runtime, task_store.get(), coordinator.get(),
        config.serverless.coordinator.plan_timeout_ms);
  } catch (const std::exception& error) {
    hyleon::pgwire::LogServerDiagnostic("could not create the maintenance controller: ",
                                        error.what());
    return 1;
  }
  if (maintenance->Enabled()) {
    try {
      hyleon::maintenance::RegisterMaintenanceParserExtension(*runtime.database, *maintenance);
    } catch (const std::exception& error) {
      hyleon::pgwire::LogServerDiagnostic("could not start the serverless maintenance extension: ",
                                          error.what());
      return 1;
    }
  }

  hyleon::pgwire::Server server(runtime.database, config.wire);
  if (StartServer(server) != 0) {
    return 1;
  }
  PrintListeningSummary(config, server, runtime);
  return ServeUntilStopped(server);
}

std::string WorkerPodName(const hyleon::ServerConfig& config) {
  if (!config.serverless.worker.pod_name.empty()) {
    return config.serverless.worker.pod_name;
  }
  std::ifstream hostname("/etc/hostname");
  std::string name;
  std::getline(hostname, name);
  return name.empty() ? "hyleon-worker" : name;
}

int RunWorker(hyleon::ServerConfig& config) {
  if (!config.serverless.enabled) {
    hyleon::pgwire::LogServerDiagnostic("worker role requires [serverless] enabled = true");
    return 2;
  }
  if (config.metadata.backend != hyleon::metadata::MetadataBackend::Postgres) {
    hyleon::pgwire::LogServerDiagnostic("worker role requires [metadata] backend = \"postgres\"");
    return 2;
  }
  hyleon::server::EngineRuntime runtime;
  try {
    runtime = hyleon::server::StartEngine(config, false);
  } catch (const std::exception& error) {
    hyleon::pgwire::LogServerDiagnostic(error.what());
    return 1;
  }
  try {
    auto handler = std::make_unique<hyleon::server::MaintenanceTaskHandler>(config, runtime);
    hyleon::worker::Worker worker(config.metadata.dsn, config.serverless.worker,
                                  WorkerPodName(config), std::move(handler));
    std::cout << "hyleon-server: role=worker pod=" << WorkerPodName(config)
              << " metadata=" << hyleon::metadata::NameOf(config.metadata.backend)
              << " batch_size=" << config.serverless.worker.batch_size << '\n'
              << std::flush;
    worker.Run();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "hyleon-server: worker error: " << error.what() << '\n';
    return 1;
  }
}

}

int main(int argc, char** argv) {
  hyleon::Arguments arguments;
  const hyleon::ArgumentAction action =
      hyleon::ParseArguments(argc, argv, arguments, HYLEON_SERVER_VERSION, std::cout, std::cerr);
  if (action == hyleon::ArgumentAction::kExitOk) {
    return 0;
  }
  if (action == hyleon::ArgumentAction::kExitUsage) {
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
  if (arguments.role == hyleon::ServerRole::Worker) {
    return RunWorker(config);
  }
  return RunCoordinator(config);
}