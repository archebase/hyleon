#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace hyleon::env {

std::optional<std::string> Read(std::string_view name);

bool IsSet(std::string_view name);

}
