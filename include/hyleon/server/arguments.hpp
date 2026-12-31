#pragma once

#include <cstdint>
#include <iosfwd>
#include <string>
#include <string_view>

namespace hyleon::server {

enum class ServerRole : std::uint8_t {
  Coordinator = 1,
  Worker = 2,
};

struct Arguments {
  std::string config_path;
  ServerRole role = ServerRole::Coordinator;
  bool print_config = false;
};

enum class ArgumentAction : std::uint8_t { Run, ExitOk, ExitUsage };

std::string_view RoleName(ServerRole role);

ArgumentAction ParseArguments(int argc, char** argv, Arguments& arguments, std::string_view version,
                              std::ostream& out, std::ostream& err);

}
