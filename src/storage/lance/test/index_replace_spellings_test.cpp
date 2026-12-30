#include "duckdb.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "lance_test_support.hpp"

#include <string>
#include <string_view>
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::Execute;
using ::hyleon::testing::PlanFixture;

std::string CreateReplaceIndex(const std::string& spelling) {
  return "CREATE INDEX replace_idx ON li.public.events USING BTREE (id) WITH (replace = " +
         spelling + ")";
}

void CreateEventsCatalog(PlanFixture& fixture) {
  fixture.CreateCatalog("li", "CREATE TABLE li.public.events (id BIGINT, label VARCHAR)");
  Execute(fixture.Db(), "INSERT INTO li.public.events VALUES (1, 'only')");
}

}

TEST_CASE("CREATE INDEX replaces an index for every affirmative replace spelling",
          "[lance_write]") {
  for (const char* const spelling : {"true", "'yes'", "'on'", "'t'", "1", "'TRUE'"}) {
    INFO("replace: " << spelling);
    PlanFixture fixture(std::string("replace_") + spelling);
    CreateEventsCatalog(fixture);
    auto& db = fixture.Db();
    Execute(db, "CREATE INDEX replace_idx ON li.public.events USING BTREE (id)");
    Execute(db, CreateReplaceIndex(spelling));
    REQUIRE((ScalarCount(db, "SELECT count(*) FROM li.public.events") == 1));
  }
}

TEST_CASE("CREATE INDEX keeps an existing index for every negative replace spelling",
          "[lance_write]") {
  for (const char* const spelling : {"false", "'no'", "'off'", "'f'", "0", "'FALSE'"}) {
    INFO("replace: " << spelling);
    PlanFixture fixture(std::string("no_replace_") + spelling);
    CreateEventsCatalog(fixture);
    auto& db = fixture.Db();
    Execute(db, "CREATE INDEX replace_idx ON li.public.events USING BTREE (id)");
    RequireRefused(db, CreateReplaceIndex(spelling), "already exists");
  }
}

TEST_CASE("CREATE INDEX rejects a replace value outside the boolean spellings", "[lance_write]") {
  for (const char* const spelling : {"'abc'", "'maybe'", "'2'", "''"}) {
    INFO("replace: " << spelling);
    PlanFixture fixture(std::string("bad_replace_") + spelling);
    CreateEventsCatalog(fixture);
    RequireRefused(fixture.Db(), CreateReplaceIndex(spelling), "must be a boolean");
  }
}
