#pragma once

#include <string>
#include <string_view>
#include <utility>

namespace hyleon::server {

std::string WorkerPodName(int slot);

class ServerlessWorkerPodTemplate {
public:
  static ServerlessWorkerPodTemplate Load(const std::string& path);

  [[nodiscard]] const std::string& Raw() const {
    return raw_;
  }
  [[nodiscard]] std::string Render(const std::string& pod_name) const;

private:
  explicit ServerlessWorkerPodTemplate(std::string raw) : raw_(std::move(raw)) {}

  std::string raw_;
};

}
