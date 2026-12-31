#include "hyleon/server/arguments.hpp"

#if defined(__APPLE__)
#include <crt_externs.h>
#else
#include <unistd.h>
#endif
#include <array>
#include <sstream>
#include <string>
#include <vector>

#include "catch.hpp"

using namespace ::hyleon::server;

namespace {

char**& MutableEnvironment() {
#if defined(__APPLE__)
  return *_NSGetEnviron();
#else
  return ::environ;
#endif
}

bool Parse(const std::vector<std::string>& raw, ::hyleon::server::Arguments& arguments,
           ::hyleon::server::ArgumentAction& action, std::string& out, std::string& err) {
  std::vector<char*> argv;
  argv.reserve(raw.size());
  for (const std::string& item : raw) {
    argv.push_back(const_cast<char*>(item.c_str()));
  }
  std::ostringstream out_stream;
  std::ostringstream err_stream;
  action = ::hyleon::server::ParseArguments(static_cast<int>(argv.size()), argv.data(), arguments,
                                            "test-version", out_stream, err_stream);
  out = out_stream.str();
  err = err_stream.str();
  return action == ::hyleon::server::ArgumentAction::Run;
}

}

TEST_CASE("the server defaults to the coordinator role", "[server_arguments]") {
  ::hyleon::server::Arguments arguments;
  ::hyleon::server::ArgumentAction action = ::hyleon::server::ArgumentAction::ExitUsage;
  std::string out;
  std::string err;
  REQUIRE(Parse({"hyleon-server"}, arguments, action, out, err));
  REQUIRE((arguments.role == ::hyleon::server::ServerRole::Coordinator));
  REQUIRE((arguments.config_path == "hyleon.toml"));
  REQUIRE_FALSE(arguments.print_config);
  REQUIRE(out.empty());
  REQUIRE(err.empty());
}

TEST_CASE("the role option selects the worker role", "[server_arguments]") {
  ::hyleon::server::Arguments arguments;
  ::hyleon::server::ArgumentAction action = ::hyleon::server::ArgumentAction::ExitUsage;
  std::string out;
  std::string err;
  REQUIRE(Parse({"hyleon-server", "--role", "worker", "--config", "/etc/hyleon.toml"}, arguments,
                action, out, err));
  REQUIRE((arguments.role == ::hyleon::server::ServerRole::Worker));
  REQUIRE((arguments.config_path == "/etc/hyleon.toml"));
  REQUIRE((::hyleon::server::RoleName(arguments.role) == "worker"));

  ::hyleon::server::Arguments inline_role;
  REQUIRE(Parse({"hyleon-server", "--role=coordinator"}, inline_role, action, out, err));
  REQUIRE((inline_role.role == ::hyleon::server::ServerRole::Coordinator));
  REQUIRE((::hyleon::server::RoleName(inline_role.role) == "coordinator"));
}

TEST_CASE("the role option rejects unknown and missing roles", "[server_arguments]") {
  ::hyleon::server::Arguments arguments;
  ::hyleon::server::ArgumentAction action = ::hyleon::server::ArgumentAction::ExitUsage;
  std::string out;
  std::string err;
  REQUIRE_FALSE(Parse({"hyleon-server", "--role", "planner"}, arguments, action, out, err));
  REQUIRE((action == ::hyleon::server::ArgumentAction::ExitUsage));
  REQUIRE((err.find("unknown role: planner") != std::string::npos));
  REQUIRE((err.find("--role") != std::string::npos));

  REQUIRE_FALSE(Parse({"hyleon-server", "--role"}, arguments, action, out, err));
  REQUIRE((action == ::hyleon::server::ArgumentAction::ExitUsage));
  REQUIRE((err.find("missing value for --role") != std::string::npos));
}

TEST_CASE("the server ignores environment configuration", "[server_arguments]") {
  std::string configuration_entry = "HYLEON_SERVER_CONFIG=/tmp/from-env.toml";
  std::array<char*, 2> override_environment{configuration_entry.data(), nullptr};
  char** const previous_environment = MutableEnvironment();
  MutableEnvironment() = override_environment.data();
  ::hyleon::server::Arguments arguments;
  ::hyleon::server::ArgumentAction action = ::hyleon::server::ArgumentAction::ExitUsage;
  std::string out;
  std::string err;
  const bool parsed = Parse({"hyleon-server"}, arguments, action, out, err);
  MutableEnvironment() = previous_environment;
  REQUIRE(parsed);
  REQUIRE((arguments.config_path == "hyleon.toml"));
}

TEST_CASE("the informational options work", "[server_arguments]") {
  ::hyleon::server::Arguments arguments;
  ::hyleon::server::ArgumentAction action = ::hyleon::server::ArgumentAction::ExitUsage;
  std::string out;
  std::string err;
  REQUIRE(Parse({"hyleon-server", "--print-config"}, arguments, action, out, err));
  REQUIRE(arguments.print_config);
  REQUIRE((arguments.config_path == "hyleon.toml"));

  REQUIRE_FALSE(Parse({"hyleon-server", "--version"}, arguments, action, out, err));
  REQUIRE((action == ::hyleon::server::ArgumentAction::ExitOk));
  REQUIRE((out == "hyleon-server test-version\n"));

  REQUIRE_FALSE(Parse({"hyleon-server", "--help"}, arguments, action, out, err));
  REQUIRE((action == ::hyleon::server::ArgumentAction::ExitOk));
  REQUIRE((out.find("--role ROLE") != std::string::npos));
  REQUIRE((out.find("coordinator") != std::string::npos));
  REQUIRE((out.find("worker") != std::string::npos));
}

TEST_CASE("an unknown argument is refused with usage", "[server_arguments]") {
  ::hyleon::server::Arguments arguments;
  ::hyleon::server::ArgumentAction action = ::hyleon::server::ArgumentAction::ExitUsage;
  std::string out;
  std::string err;
  REQUIRE_FALSE(Parse({"hyleon-server", "--bogus"}, arguments, action, out, err));
  REQUIRE((action == ::hyleon::server::ArgumentAction::ExitUsage));
  REQUIRE((err.find("unknown argument: --bogus") != std::string::npos));
}
