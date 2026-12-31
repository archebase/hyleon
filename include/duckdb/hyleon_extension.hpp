#pragma once

#include "duckdb.hpp"

namespace duckdb {

class HyleonExtension : public Extension {
public:
  void Load(ExtensionLoader& loader) override;
  std::string Name() override;
  [[nodiscard]] std::string Version() const override;
};

}
