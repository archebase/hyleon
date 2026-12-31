#include "hyleon/pgwire/session.hpp"

#include "duckdb.hpp"

#include <string>
#include <utility>

#include "catch.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::CatalogDeployment;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::SessionOptionsFor;
using ::hyleon::testing::StartSession;

TEST_CASE("a local setting the engine rejects reports the engine error",
          "[pgwire_session_setting_failure]") {
  const CatalogDeployment deployment;
  RecordingSink handshake;
  const auto session_owner =
      StartSession(deployment.database,
                   SessionOptionsFor(deployment.default_catalog, deployment.default_catalog),
                   "hyleon_setting_failure_test", handshake);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());

  RecordingSink rejected;
  session.SimpleQuery("SET LOCAL hyleon_missing_setting = 1", rejected);
  REQUIRE_FALSE(rejected.ErrorSqlState().empty());
  REQUIRE(
      (rejected.ErrorMessage().find("unrecognized configuration parameter") != std::string::npos));

  RecordingSink rolled_back;
  session.SimpleQuery("ROLLBACK", rolled_back);
  REQUIRE(rolled_back.ErrorSqlState().empty());
}

TEST_CASE("a session without a startup timezone reports a reset it cannot apply",
          "[pgwire_session_setting_failure]") {
  const CatalogDeployment deployment;
  ::hyleon::pgwire::SessionOptions options;
  options.catalog = deployment.default_catalog;
  options.requested_catalog = deployment.default_catalog;
  options.user = "hyleon";
  options.timezone.clear();

  RecordingSink handshake;
  const auto session_owner = StartSession(deployment.database, std::move(options),
                                          "hyleon_reset_timezone_test", handshake);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  RecordingSink set_sink;
  session.SimpleQuery("SET TimeZone = 'UTC'", set_sink);
  REQUIRE(set_sink.ErrorSqlState().empty());

  RecordingSink reset_sink;
  session.SimpleQuery("RESET TimeZone", reset_sink);
  REQUIRE_FALSE(reset_sink.ErrorSqlState().empty());
  REQUIRE((reset_sink.ErrorMessage().find("time zone") != std::string::npos));
}

}
