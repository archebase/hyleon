#include <iostream>
#include <sstream>
#include <streambuf>
#include <string>

#include "catch.hpp"
#include "hyleon/pgwire/server_diagnostics.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::pgwire::EmitServerDiagnostic;

std::string CapturedStderr(const std::string& message) {
  const std::ostringstream captured;
  std::streambuf* const previous = std::cerr.rdbuf(captured.rdbuf());
  try {
    EmitServerDiagnostic(message);
  } catch (...) {
    std::cerr.rdbuf(previous);
    throw;
  }
  std::cerr.rdbuf(previous);
  return captured.str();
}

}

TEST_CASE("every server diagnostic carries the hyleon-server prefix on one line",
          "[pgwire_server_diagnostics]") {
  REQUIRE((CapturedStderr("the metadata store is unavailable") ==
           "hyleon-server: the metadata store is unavailable\n"));
  REQUIRE((CapturedStderr("") == "hyleon-server: \n"));
}

TEST_CASE("a diagnostic joins its parts into one line", "[pgwire_server_diagnostics]") {
  const std::ostringstream captured;
  std::streambuf* const previous = std::cerr.rdbuf(captured.rdbuf());
  try {
    LogServerDiagnostic("could not adopt catalog ", std::string("hyleon"), " at ",
                        "/data/warehouse", ": ", 7);
  } catch (...) {
    std::cerr.rdbuf(previous);
    throw;
  }
  std::cerr.rdbuf(previous);
  REQUIRE(
      (captured.str() == "hyleon-server: could not adopt catalog hyleon at /data/warehouse: 7\n"));
}
