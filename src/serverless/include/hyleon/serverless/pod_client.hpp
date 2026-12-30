#pragma once

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "hyleon/serverless/serverless_config.hpp"
#include "hyleon/serverless/worker_pod_template.hpp"

namespace hyleon::serverless {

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

class PodClient {
public:
  PodClient() = default;
  virtual ~PodClient() = default;
  PodClient(const PodClient&) = delete;
  PodClient& operator=(const PodClient&) = delete;
  PodClient(PodClient&&) = delete;
  PodClient& operator=(PodClient&&) = delete;
  virtual std::vector<WorkerPodInfo> ListWorkerPods() = 0;
  virtual void CreateWorkerPod(const std::string& pod_name,
                               const WorkerPodTemplate& pod_template) = 0;
  virtual void DeleteWorkerPod(const std::string& pod_name) = 0;
};

class KubernetesPodClient final : public PodClient {
public:
  explicit KubernetesPodClient(const CoordinatorConfig& config);
  ~KubernetesPodClient() override;
  KubernetesPodClient(const KubernetesPodClient&) = delete;
  KubernetesPodClient& operator=(const KubernetesPodClient&) = delete;
  KubernetesPodClient(KubernetesPodClient&&) = delete;
  KubernetesPodClient& operator=(KubernetesPodClient&&) = delete;

  std::vector<WorkerPodInfo> ListWorkerPods() override;
  void CreateWorkerPod(const std::string& pod_name, const WorkerPodTemplate& pod_template) override;
  void DeleteWorkerPod(const std::string& pod_name) override;

private:
  KubernetesAccess access_;
  std::string namespace_;
  void* curl_ = nullptr;
};

std::unique_ptr<PodClient> MakeKubernetesPodClient(const CoordinatorConfig& config);

}
