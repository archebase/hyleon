#pragma once

#include <cstdint>
#include <string>

namespace hyleon::worker {

struct WorkerConfig {
  std::string pod_name;
  int64_t batch_size = 16;
  int64_t task_timeout_ms = 3600000;
  int64_t idle_timeout_ms = 300000;
};

}
