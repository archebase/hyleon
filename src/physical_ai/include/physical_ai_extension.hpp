#pragma once

#include "duckdb.hpp"

namespace duckdb {

class PhysicalAiExtension : public Extension {
public:
  void Load(ExtensionLoader& loader) override;
  std::string Name() override;
  [[nodiscard]] std::string Version() const override;
};

}
