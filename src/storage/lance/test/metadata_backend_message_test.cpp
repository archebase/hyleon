
#include <string>

#include "catch.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;

constexpr const char* kUnknownBackendMessage =
    "Unknown metadata backend 'sqlite': expected duckdb, postgres, postgresql, pg";

}

TEST_CASE("a metadata backend option rejects a name no backend answers to",
          "[metadata_backend_message]") {
  PlanFixture fixture("metadata_backend_message");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_backend = 'sqlite'");
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("metadata.duckdb")));
  ExecuteExpectErrorContaining(db,
                               "CREATE DATABASE rw LOCATION " + SqlLiteral(fixture.Path("lake")),
                               kUnknownBackendMessage);
}

TEST_CASE("a metadata backend option opened with the store rejects a name no backend answers to",
          "[metadata_backend_message]") {
  PlanFixture fixture("metadata_backend_message_open");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("metadata.duckdb")));
  Execute(db, "CREATE DATABASE rw LOCATION " + SqlLiteral(fixture.Path("lake")));
  ExecuteExpectErrorContaining(db, "SET hyleon_metadata_backend = 'sqlite'",
                               kUnknownBackendMessage);
}
