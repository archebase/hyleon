#pragma once

#include <string>
#include <string_view>
#include <utility>

namespace hyleon::coordinator {

std::string WorkerPodName(int slot);

class WorkerPodTemplate {
public:
  static WorkerPodTemplate Load(const std::string& path);

  [[nodiscard]] const std::string& Raw() const {
    return raw_;
  }
  [[nodiscard]] std::string Render(const std::string& pod_name) const;

private:
  explicit WorkerPodTemplate(std::string raw) : raw_(std::move(raw)) {}

  std::string raw_;
};

}
