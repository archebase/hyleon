#pragma once

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "hyleon/server/serverless_config.hpp"
#include "hyleon/server/worker_pod_template.hpp"

namespace hyleon::server {

class PodClientError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

struct KubernetesAccess {
  std::string server;
  std::string token;
  std::string ca_cert;
  std::string client_cert;
  std::string client_key;
  bool insecure_skip_tls_verify = false;
};

KubernetesAccess LoadKubernetesAccess(const CoordinatorConfig& config);

struct WorkerPodInfo {
  std::string name;
  std::string phase;
};

class ServerlessPodClient {
public:
  ServerlessPodClient() = default;
  virtual ~ServerlessPodClient() = default;
  ServerlessPodClient(const ServerlessPodClient&) = delete;
  ServerlessPodClient& operator=(const ServerlessPodClient&) = delete;
  ServerlessPodClient(ServerlessPodClient&&) = delete;
  ServerlessPodClient& operator=(ServerlessPodClient&&) = delete;
  virtual std::vector<WorkerPodInfo> ListWorkerPods() = 0;
  virtual void CreateWorkerPod(const std::string& pod_name,
                               const ServerlessWorkerPodTemplate& pod_template) = 0;
  virtual void DeleteWorkerPod(const std::string& pod_name) = 0;
};

class ServerlessKubernetesPodClient final : public ServerlessPodClient {
public:
  explicit ServerlessKubernetesPodClient(const CoordinatorConfig& config);
  ~ServerlessKubernetesPodClient() override;
  ServerlessKubernetesPodClient(const ServerlessKubernetesPodClient&) = delete;
  ServerlessKubernetesPodClient& operator=(const ServerlessKubernetesPodClient&) = delete;
  ServerlessKubernetesPodClient(ServerlessKubernetesPodClient&&) = delete;
  ServerlessKubernetesPodClient& operator=(ServerlessKubernetesPodClient&&) = delete;

  std::vector<WorkerPodInfo> ListWorkerPods() override;
  void CreateWorkerPod(const std::string& pod_name,
                       const ServerlessWorkerPodTemplate& pod_template) override;
  void DeleteWorkerPod(const std::string& pod_name) override;

private:
  KubernetesAccess access_;
  std::string namespace_;
  void* curl_ = nullptr;
};

std::unique_ptr<ServerlessPodClient> MakeKubernetesPodClient(const CoordinatorConfig& config);

}
