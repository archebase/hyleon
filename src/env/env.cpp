#include "hyleon/env.hpp"

#include <optional>
#include <string>
#include <string_view>

#include "duckdb/common/file_system.hpp"

namespace hyleon::env {

std::optional<std::string> Read(std::string_view name) {
  auto value = duckdb::FileSystem::GetEnvVariable(std::string(name));
  if (value.empty()) {
    return std::nullopt;
  }
  return value;
}

bool IsSet(std::string_view name) {
  return Read(name).has_value();
}

}
