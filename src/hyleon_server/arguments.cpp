#include "hyleon_server/arguments.hpp"

#include <iostream>
#include <span>
#include <string>

#include "hyleon/env.hpp"
#include "pgwire/ascii_case.hpp"

namespace hyleon {

namespace {

void PrintUsage(std::string_view program, std::ostream& out) {
  out << "usage: " << program
      << " [--config PATH] [--role coordinator|worker] [--print-config] [--version]\n"
      << "\n"
      << "  --config PATH   TOML configuration file (default: $HYLEON_SERVER_CONFIG or"
         " hyleon.toml)\n"
      << "  --role ROLE     process role: coordinator (default) or worker\n"
      << "  --print-config  print the effective configuration and exit\n"
      << "  --version       print the Hyleon version and exit\n";
}

bool ParseRole(std::string_view value, ServerRole& role) {
  if (pgwire::EqualFold(value, "coordinator")) {
    role = ServerRole::Coordinator;
    return true;
  }
  if (pgwire::EqualFold(value, "worker")) {
    role = ServerRole::Worker;
    return true;
  }
  return false;
}

}

std::string_view RoleName(ServerRole role) {
  switch (role) {
    case ServerRole::Worker:
      return "worker";
    case ServerRole::Coordinator:
    default:
      return "coordinator";
  }
}

ArgumentAction ParseArguments(int argc, char** argv, Arguments& arguments,
                              std::string_view version, std::ostream& out, std::ostream& err) {
  const auto args = std::span(argv, static_cast<size_t>(argc));
  const auto fail_usage = [&](const std::string& message) {
    err << "hyleon-server: " << message << "\n";
    PrintUsage(args[0], err);
    return ArgumentAction::kExitUsage;
  };
  for (int index = 1; index < argc; index++) {
    const std::string argument = args[static_cast<size_t>(index)];
    if (argument == "--config") {
      if (index + 1 >= argc) {
        return fail_usage("missing value for --config");
      }
      arguments.config_path = args[static_cast<size_t>(++index)];
    } else if (argument.starts_with("--config=")) {
      arguments.config_path = argument.substr(std::string("--config=").size());
    } else if (argument == "--role") {
      if (index + 1 >= argc) {
        return fail_usage("missing value for --role");
      }
      const std::string value = args[static_cast<size_t>(++index)];
      if (!ParseRole(value, arguments.role)) {
        return fail_usage("unknown role: " + value + " (expected coordinator or worker)");
      }
    } else if (argument.starts_with("--role=")) {
      const std::string value = argument.substr(std::string("--role=").size());
      if (!ParseRole(value, arguments.role)) {
        return fail_usage("unknown role: " + value + " (expected coordinator or worker)");
      }
    } else if (argument == "--print-config") {
      arguments.print_config = true;
    } else if (argument == "--version") {
      out << "hyleon-server " << version << "\n";
      return ArgumentAction::kExitOk;
    } else if (argument == "--help" || argument == "-h") {
      PrintUsage(args[0], out);
      return ArgumentAction::kExitOk;
    } else {
      return fail_usage("unknown argument: " + argument);
    }
  }
  if (arguments.config_path.empty()) {
    arguments.config_path = env::Read("HYLEON_SERVER_CONFIG").value_or("hyleon.toml");
  }
  return ArgumentAction::kRun;
}

}
