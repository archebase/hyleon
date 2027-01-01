#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include "hyleon/server/dag_store.hpp"
#include "hyleon/server/pod_client.hpp"
#include "hyleon/server/serverless_config.hpp"
#include "hyleon/server/worker_pod_template.hpp"

namespace hyleon::server {

class DagCoordinator {
public:
  DagCoordinator(CoordinatorConfig config, DagStore& store, ServerlessPodClient& pod_client,
                 ServerlessWorkerPodTemplate pod_template);
  ~DagCoordinator();
  DagCoordinator(const DagCoordinator&) = delete;
  DagCoordinator& operator=(const DagCoordinator&) = delete;

  void Start();
  void Stop();
  hyleon::dag::PlanSubmitResult Submit(const hyleon::dag::PlanSubmitRequest& request);

private:
  void RunLoop();
  void Reconcile();
  void ReconcilePods();
  void SchedulePlan(const DagPlanRecord& plan_record);

  CoordinatorConfig config_;
  DagStore& store_;
  ServerlessPodClient& pod_client_;
  ServerlessWorkerPodTemplate pod_template_;
  std::atomic<bool> stopped_{false};
  std::mutex wake_mutex_;
  std::condition_variable wake_;
  std::thread thread_;
};

}  // namespace hyleon::server
