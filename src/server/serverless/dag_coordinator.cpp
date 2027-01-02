#include "hyleon/server/dag_coordinator.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "hyleon/dag/v1/plan.pb.h"
#include "hyleon/server/worker_pod_template.hpp"

namespace hyleon::server {
namespace {

bool IsLivePod(const std::string& phase) {
  return phase == "Pending" || phase == "Running";
}

std::string ErrorState(const DagTaskRecord& task) {
  return task.error_sqlstate.empty() ? "XX000" : task.error_sqlstate;
}

}

DagCoordinator::DagCoordinator(CoordinatorConfig config, DagStore& store,
                               ServerlessPodClient& pod_client,
                               ServerlessWorkerPodTemplate pod_template)
    : config_(std::move(config)),
      store_(store),
      pod_client_(pod_client),
      pod_template_(std::move(pod_template)) {}

DagCoordinator::~DagCoordinator() {
  Stop();
}

void DagCoordinator::Start() {
  if (thread_.joinable()) return;
  stopped_.store(false);
  thread_ = std::thread([this]() { RunLoop(); });
}

void DagCoordinator::Stop() {
  stopped_.store(true);
  wake_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void DagCoordinator::RunLoop() {
  while (!stopped_.load()) {
    try {
      Reconcile();
    } catch (const std::exception& error) {
      std::cerr << "hyleon-dag: reconcile error: " << error.what() << '\n';
    }
    std::unique_lock lock(wake_mutex_);
    wake_.wait_for(lock, std::chrono::milliseconds(config_.reconcile_interval_ms),
                   [this]() { return stopped_.load(); });
  }
}

void DagCoordinator::ReconcilePods() {
  const std::vector<WorkerPodInfo> pods = pod_client_.ListWorkerPods();
  std::set<std::string> live;
  std::set<std::string> all_names;
  std::vector<std::string> dead;
  for (const auto& pod : pods) {
    all_names.insert(pod.name);
    if (IsLivePod(pod.phase)) {
      live.insert(pod.name);
    } else {
      dead.push_back(pod.name);
    }
  }
  for (const auto& task : store_.ListRunningTasks()) {
    if (task.worker_pod.empty() || live.find(task.worker_pod) != live.end()) continue;
    try {
      (void)store_.RequeueTask(task.task_id, task.attempt, task.worker_pod);
    } catch (const std::exception& error) {
      std::cerr << "hyleon-dag: requeue query=" << task.query_id << " plan=" << task.plan_id
                << " stage=" << task.stage_id << " task=" << task.task_id << ": "
                << error.what() << '\n';
    }
  }
  for (const auto& name : dead) {
    try {
      pod_client_.DeleteWorkerPod(name);
    } catch (const std::exception& error) {
      std::cerr << "hyleon-dag: delete dead worker pod " << name << ": " << error.what() << '\n';
    }
  }
  const int64_t queued = store_.CountQueuedTasks();
  if (queued <= 0) return;
  const int64_t desired = std::min<int64_t>(
      config_.max_worker_pods, (queued + config_.batch_size - 1) / std::max<int64_t>(1, config_.batch_size));
  int64_t live_count = static_cast<int64_t>(live.size());
  for (int64_t slot = 0; slot < config_.max_worker_pods && live_count < desired; ++slot) {
    const std::string name = WorkerPodName(static_cast<int>(slot));
    if (all_names.find(name) != all_names.end()) continue;
    try {
      pod_client_.CreateWorkerPod(name, pod_template_);
      all_names.insert(name);
      ++live_count;
    } catch (const std::exception& error) {
      std::cerr << "hyleon-dag: create worker pod " << name << ": " << error.what() << '\n';
    }
  }
}

void DagCoordinator::SchedulePlan(const DagPlanRecord& plan_record) {
  hyleon::dag::v1::DistributedPlan plan;
  if (!plan.ParseFromString(plan_record.plan_proto)) {
    throw DagStoreError("running plan has invalid plan_proto");
  }
  auto stages = store_.ListStages(plan_record.plan_id);
  auto tasks = store_.ListTasks(plan_record.plan_id);
  auto exchanges = store_.ListExchanges(plan_record.plan_id);
  auto endpoints = store_.ListEndpoints(plan_record.plan_id);

  std::map<std::string, DagStageRecord> stage_by_id;
  for (const auto& stage : stages) stage_by_id[stage.stage_id] = stage;
  std::map<std::string, DagTaskRecord> task_by_id;
  for (const auto& task : tasks) task_by_id[task.task_id] = task;
  std::map<std::string, DagExchangeRecord> exchange_by_id;
  for (const auto& exchange : exchanges) exchange_by_id[exchange.exchange_id] = exchange;
  std::map<std::string, std::vector<DagEndpointRecord>> endpoints_by_exchange;
  for (const auto& endpoint : endpoints) endpoints_by_exchange[endpoint.exchange_id].push_back(endpoint);

  std::map<std::string, std::vector<DagTaskRecord>> stage_tasks;
  for (const auto& task : tasks) stage_tasks[task.stage_id].push_back(task);

  // Evaluate exchanges bottom-up after every reconcile pass so the next stage
  // can observe WRITER_READY in the same scheduling cycle.
  auto refresh_exchanges = [&]() {
    for (const auto& exchange : exchanges) {
      auto current = exchange_by_id[exchange.exchange_id];
      if (current.state == "CONSUMED" || current.state == "FAILED") continue;
      bool all_writers_succeeded = !current.writer_tasks.empty();
      bool all_endpoints_present = !current.writer_tasks.empty();
      for (const auto& writer_task_id : current.writer_tasks) {
        auto it = task_by_id.find(writer_task_id);
        if (it == task_by_id.end() || it->second.state != "SUCCEEDED") {
          all_writers_succeeded = false;
          continue;
        }
        auto& eps = endpoints_by_exchange[current.exchange_id];
        bool found = false;
        for (const auto& ep : eps) {
          if (ep.writer_task_id == writer_task_id) {
            found = true;
            break;
          }
        }
        if (!found) all_endpoints_present = false;
      }
      if (current.state == "PENDING" && all_writers_succeeded && all_endpoints_present) {
        store_.UpdateExchangeState(plan_record.plan_id, current.exchange_id, "WRITER_READY");
        current.state = "WRITER_READY";
        exchange_by_id[current.exchange_id] = current;
      }
      auto to = stage_by_id.find(current.to_stage);
      if (current.state == "WRITER_READY" && to != stage_by_id.end() && to->second.state == "SUCCEEDED") {
        store_.UpdateExchangeState(plan_record.plan_id, current.exchange_id, "CONSUMED");
        current.state = "CONSUMED";
        exchange_by_id[current.exchange_id] = current;
      }
    }
  };

  refresh_exchanges();

  bool plan_failed = false;
  std::string failure_sqlstate;
  std::string failure_message;

  for (const auto& fragment : plan.stages()) {
    auto stage_iter = stage_by_id.find(fragment.stage_id());
    if (stage_iter == stage_by_id.end()) continue;
    auto& stage = stage_iter->second;
    if (stage.state == "SUCCEEDED" || stage.state == "FAILED" || stage.state == "CANCELLED") continue;
    auto& stage_task_list = stage_tasks[fragment.stage_id()];

    if (stage.state == "PENDING") {
      // Stage barrier: the Coordinator's StageScheduler advances a stage only
      // after every stage dependency is SUCCEEDED and every non-LOCAL input
      // exchange is WRITER_READY. Workers never decide barrier passage.
      bool deps_ready = true;
      for (const auto& dep : stage.depends_on_stage_ids) {
        auto it = stage_by_id.find(dep);
        if (it == stage_by_id.end() || it->second.state != "SUCCEEDED") {
          deps_ready = false;
          break;
        }
      }
      if (!deps_ready) continue;
      bool inputs_ready = true;
      for (const auto& input : fragment.inputs()) {
        if (input.kind() == hyleon::dag::v1::EXCHANGE_KIND_LOCAL) continue;
        auto ex_it = exchange_by_id.find(input.exchange_id());
        if (ex_it == exchange_by_id.end()) {
          inputs_ready = false;
          break;
        }
        if (ex_it->second.state != "WRITER_READY") {
          inputs_ready = false;
          break;
        }
      }
      if (!inputs_ready) continue;
      store_.UpdateStageState(plan_record.plan_id, stage.stage_id, "READY");
      stage.state = "READY";
      for (const auto& task : stage_task_list) {
        hyleon::dag::v1::TaskPayload payload;
        if (!payload.ParseFromString(task.payload_proto)) {
          throw DagStoreError("task has invalid payload_proto");
        }
        payload.set_attempt(0);
        payload.clear_input_endpoints();
        for (const auto& input : fragment.inputs()) {
          if (input.kind() == hyleon::dag::v1::EXCHANGE_KIND_LOCAL) continue;
          for (const auto& ep : endpoints_by_exchange[input.exchange_id()]) {
            hyleon::dag::v1::ExchangeEndpoint* proto_ep = payload.add_input_endpoints();
            proto_ep->set_exchange_id(ep.exchange_id);
            proto_ep->set_writer_task_id(ep.writer_task_id);
            proto_ep->set_host(ep.host);
            proto_ep->set_port(ep.port);
            proto_ep->set_attempt(static_cast<uint32_t>(ep.attempt));
            proto_ep->set_lease_epoch(static_cast<uint64_t>(ep.lease_epoch));
            proto_ep->set_arrow_schema_ipc(ep.arrow_schema_ipc);
            if (!proto_ep->mutable_ticket()->ParseFromString(ep.ticket_proto)) {
              throw DagStoreError("stored exchange ticket is invalid");
            }
          }
        }
        std::string payload_bytes;
        payload.SerializeToString(&payload_bytes);
        store_.QueueTask(task.task_id, payload_bytes);
        task_by_id[task.task_id].state = "QUEUED";
      }
    }

    bool any_running = false;
    bool all_succeeded = true;
    bool any_failed = false;
    DagTaskRecord failed_task;
    for (const auto& task : stage_tasks[fragment.stage_id()]) {
      auto it = task_by_id.find(task.task_id);
      if (it == task_by_id.end()) continue;
      const auto& current = it->second;
      if (current.state == "RUNNING") any_running = true;
      if (current.state != "SUCCEEDED") all_succeeded = false;
      if (current.state == "FAILED" || current.state == "CANCELLED") {
        any_failed = true;
        failed_task = current;
      }
    }
    if (any_running && stage.state == "READY") {
      store_.UpdateStageState(plan_record.plan_id, stage.stage_id, "RUNNING");
      stage.state = "RUNNING";
    }
    if (any_failed) {
      if (failed_task.state == "FAILED" && failed_task.attempt < 2) {
        store_.RequeueFailedTask(failed_task.task_id);
        task_by_id[failed_task.task_id].state = "QUEUED";
        continue;
      }
      store_.UpdateStageState(plan_record.plan_id, stage.stage_id, "FAILED");
      stage.state = "FAILED";
      store_.FailStageTasks(plan_record.plan_id, stage.stage_id);
      plan_failed = true;
      failure_sqlstate = ErrorState(failed_task);
      failure_message = failed_task.error_message.empty() ? "task failed" : failed_task.error_message;
      break;
    }
    if (all_succeeded && !stage_task_list.empty()) {
      store_.UpdateStageState(plan_record.plan_id, stage.stage_id, "SUCCEEDED");
      stage.state = "SUCCEEDED";
    }
    refresh_exchanges();
  }

  int succeeded_tasks = 0;
  for (const auto& task : tasks) {
    auto it = task_by_id.find(task.task_id);
    if (it != task_by_id.end() && it->second.state == "SUCCEEDED") ++succeeded_tasks;
  }

  if (plan_failed) {
    store_.UpdatePlanState(plan_record.plan_id, "FAILED", "");
    store_.UpdateQueryState(plan_record.query_id, "FAILED", "", succeeded_tasks, "",
                            failure_sqlstate, failure_message);
    return;
  }

  bool all_stages_succeeded = !stages.empty();
  std::string current_stage;
  std::string final_metrics;
  for (const auto& fragment : plan.stages()) {
    auto it = stage_by_id.find(fragment.stage_id());
    if (it == stage_by_id.end()) continue;
    if (it->second.state != "SUCCEEDED") all_stages_succeeded = false;
    if (current_stage.empty() && (it->second.state == "RUNNING" || it->second.state == "READY")) {
      current_stage = it->second.name;
    }
    for (const auto& task : stage_tasks[fragment.stage_id()]) {
      auto task_it = task_by_id.find(task.task_id);
      if (task_it != task_by_id.end() && !task_it->second.metrics_json.empty()) {
        final_metrics = task_it->second.metrics_json;
      }
    }
  }
  if (all_stages_succeeded) {
    for (auto& exchange : exchange_by_id) {
      auto to = stage_by_id.find(exchange.second.to_stage);
      if (to != stage_by_id.end() && to->second.state == "SUCCEEDED" &&
          exchange.second.state == "WRITER_READY") {
        store_.UpdateExchangeState(plan_record.plan_id, exchange.first, "CONSUMED");
      }
    }
    store_.UpdatePlanState(plan_record.plan_id, "SUCCEEDED", final_metrics);
    store_.UpdateQueryState(plan_record.query_id, "SUCCEEDED", "", succeeded_tasks, final_metrics,
                            "", "");
  } else {
    store_.UpdateQueryState(plan_record.query_id, "RUNNING", current_stage, succeeded_tasks, "",
                            "", "");
  }
}

void DagCoordinator::Reconcile() {
  ReconcilePods();
  for (const auto& plan_record : store_.ListRunningPlans()) {
    try {
      SchedulePlan(plan_record);
    } catch (const std::exception& error) {
      std::cerr << "hyleon-dag: schedule query=" << plan_record.query_id
                << " plan=" << plan_record.plan_id << ": " << error.what() << '\n';
      try {
        store_.UpdatePlanState(plan_record.plan_id, "FAILED", "");
        store_.UpdateQueryState(plan_record.query_id, "FAILED", "", 0, "", "XX000", error.what());
      } catch (...) {}
    }
  }
}

hyleon::dag::PlanSubmitResult DagCoordinator::Submit(const hyleon::dag::PlanSubmitRequest& request) {
  hyleon::dag::PlanSubmitResult result;
  std::string query_id;
  try {
    query_id = store_.CreatePlan(request, request.plan_proto);
    result.query_id = query_id;
  } catch (const std::exception& error) {
    result.error_sqlstate = "XX000";
    result.error_message = error.what();
    return result;
  }
  wake_.notify_all();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.plan_timeout_ms);
  while (true) {
    try {
      auto status = store_.GetQueryStatus(query_id);
      if (!status.has_value()) {
        result.error_sqlstate = "XX000";
        result.error_message = "query disappeared from metadata store";
        return result;
      }
      result.plan_id = status->plan_id;
      if (status->state == "SUCCEEDED") {
        result.ok = true;
        result.metrics_json = status->metrics_json;
        try {
          result.runtime_rows = store_.ExplainAnalyzeRows(result.plan_id);
        } catch (...) {
          result.runtime_rows.clear();
        }
        return result;
      }
      if (status->state == "FAILED" || status->state == "CANCELLED") {
        result.error_sqlstate = status->error_sqlstate.empty() ? "XX000" : status->error_sqlstate;
        result.error_message = status->error_message.empty() ? "distributed plan failed" : status->error_message;
        return result;
      }
    } catch (const std::exception& error) {
      result.error_sqlstate = "XX000";
      result.error_message = error.what();
      return result;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      try {
        store_.UpdatePlanState(result.plan_id, "FAILED", "");
        store_.UpdateQueryState(query_id, "FAILED", "", 0, "", "57014", "distributed plan timeout");
      } catch (...) {}
      result.error_sqlstate = "57014";
      result.error_message = "distributed plan timeout";
      return result;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

}  // namespace hyleon::server
