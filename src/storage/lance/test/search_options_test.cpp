#include "hyleon/testing/lance_search_test_support.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <array>
#include <string>
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

std::string RequireInvalidInput(duckdb::Connection& connection, const std::string& sql) {
  const auto error = ExecuteExpectError(connection, sql);
  INFO("statement: " << sql);
  INFO("error: " << error);
  REQUIRE((error.rfind("Invalid Input Error", 0) == 0));
  return error;
}

struct RefusedNamedParameter {
  std::string sql;
  std::string parameter;
};

std::string RequireBinderRefusal(duckdb::Connection& connection,
                                 const RefusedNamedParameter& refused) {
  const auto error = ExecuteExpectError(connection, refused.sql);
  INFO("statement: " << refused.sql);
  INFO("error: " << error);
  REQUIRE((error.find("Invalid named parameter") != std::string::npos));
  REQUIRE((error.find(refused.parameter) != std::string::npos));
  return error;
}

}

TEST_CASE("a search rejects the option values it cannot honour", "[lance_search_options]") {
  PlanFixture fixture("lance_search_options_rejected");
  auto& db = fixture.Db();

  for (const auto& rejected_option : RejectedSearchOptions()) {
    const auto error = RequireInvalidInput(db, rejected_option.sql);
    REQUIRE((error.find(rejected_option.message) != std::string::npos));
  }
}

TEST_CASE("a search honours the option boundary values it accepts", "[lance_search_options]") {
  PlanFixture fixture("lance_search_options_accepted");
  auto& db = fixture.Db();

  const std::string dataset = "'" + LanceTestData("search_test_data.lance") + "'";
  const std::string vector_prefix =
      "SELECT * FROM lance_vector_search(" + dataset + ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4]";
  const std::string hybrid_prefix = "SELECT * FROM lance_hybrid_search(" + dataset +
                                    ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy'";

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (" + vector_prefix + ", k = 1))") == 1));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (" + vector_prefix +
                               ", k = 3, nprobes = 1, refine_factor = 1))") == 3));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (" + hybrid_prefix +
                               ", k = 3, alpha = 0.0, oversample_factor = 1))") == 3));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (" + hybrid_prefix +
                               ", k = 3, alpha = 1.0, oversample_factor = 8))") == 3));

  const auto plan = ExplainPlan(db, PlanKind::Physical,
                                hybrid_prefix + ", k = 3, alpha = 0.75, oversample_factor = 1)");
  RequireFieldFragment(db, plan, "Lance Alpha", "0.75");
  RequireField(db, plan, "Lance Oversample Factor", "1");
}

TEST_CASE("the search entries register the keyword parameters they document",
          "[lance_search_options]") {
  PlanFixture fixture("lance_search_options_registered");
  auto& db = fixture.Db();

  const std::string dataset = "'" + LanceTestData("search_test_data.lance") + "'";
  const std::string vector_prefix =
      "SELECT * FROM lance_vector_search(" + dataset + ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4]";
  const std::string fts_prefix = "SELECT * FROM lance_fts(" + dataset + ", 'text', 'puppy'";
  const std::string hybrid_prefix = "SELECT * FROM lance_hybrid_search(" + dataset +
                                    ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy'";

  const std::array<RefusedNamedParameter, 7> refused = {{
      {vector_prefix + ", alpha = 0.5)", "alpha"},
      {vector_prefix + ", oversample_factor = 4)", "oversample_factor"},
      {fts_prefix + ", alpha = 0.5)", "alpha"},
      {fts_prefix + ", use_index = true)", "use_index"},
      {fts_prefix + ", nprobes = 1)", "nprobes"},
      {fts_prefix + ", refine_factor = 1)", "refine_factor"},
      {hybrid_prefix + ", explain_verbose = true)", "explain_verbose"},
  }};
  for (const auto& refused_parameter : refused) {
    RequireBinderRefusal(db, refused_parameter);
  }
}
