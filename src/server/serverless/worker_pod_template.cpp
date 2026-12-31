#include "hyleon/server/worker_pod_template.hpp"

#include <cstddef>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace hyleon::server {

namespace {

void ReplaceAll(std::string& text, std::string_view from, std::string_view to) {
  if (from.empty()) {
    return;
  }
  std::size_t position = 0;
  while ((position = text.find(from, position)) != std::string::npos) {
    text.replace(position, from.size(), to);
    position += to.size();
  }
}

std::string ReadFile(const std::string& path) {
  const std::ifstream input(path);
  if (!input) {
    throw std::runtime_error("cannot open worker pod template " + path);
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

}

std::string WorkerPodName(int slot) {
  return "hyleon-worker-" + std::to_string(slot);
}

ServerlessWorkerPodTemplate ServerlessWorkerPodTemplate::Load(const std::string& path) {
  return ServerlessWorkerPodTemplate(ReadFile(path));
}

std::string ServerlessWorkerPodTemplate::Render(const std::string& pod_name) const {
  std::string rendered = raw_;
  ReplaceAll(rendered, "{{WORKER_POD_NAME}}", pod_name);
  return rendered;
}

}
