#include "hyleon/dag/submit.hpp"

#include <mutex>
#include <utility>

namespace hyleon::dag {
namespace {

std::mutex& SubmitterMutex() {
  static std::mutex mutex;
  return mutex;
}

PlanSubmitter& SubmitterStorage() {
  static PlanSubmitter submitter;
  return submitter;
}

}

void SetPlanSubmitter(PlanSubmitter submitter) {
  const std::lock_guard lock(SubmitterMutex());
  SubmitterStorage() = std::move(submitter);
}

bool HasPlanSubmitter() {
  const std::lock_guard lock(SubmitterMutex());
  return static_cast<bool>(SubmitterStorage());
}

PlanSubmitResult SubmitPlan(const PlanSubmitRequest& request) {
  PlanSubmitter submitter;
  {
    const std::lock_guard lock(SubmitterMutex());
    submitter = SubmitterStorage();
  }
  if (!submitter) {
    PlanSubmitResult result;
    result.error_sqlstate = "XX000";
    result.error_message = "serverless distributed plan submitter is not configured";
    return result;
  }
  return submitter(request);
}

}  // namespace hyleon::dag
