#include <cstddef>
#include <memory>
#include <string>

#include "catch.hpp"

#include "duckdb.hpp"
#include "hyleon/pgwire/session.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::CatalogDeployment;
using ::hyleon::testing::Deployment;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::SessionOptionsFor;
using ::hyleon::testing::SqlStateOf;
using ::hyleon::testing::TextOf;

struct Harness {
  explicit Harness(const Deployment& deployment)
      : session(::hyleon::testing::StartSession(
            deployment.database,
            SessionOptionsFor(deployment.default_catalog, deployment.default_catalog),
            "hyleon_on_commit_test", sink)) {}

  [[nodiscard]] std::string ErrorOf(const std::string& sql) const {
    return SqlStateOf(*session, sql);
  }

  [[nodiscard]] std::string ValueOf(const std::string& sql) const {
    return TextOf(*session, sql);
  }

  [[nodiscard]] std::size_t NoticeCountOf(const std::string& sql) const {
    RecordingSink notices;
    session->SimpleQuery(sql, notices);
    return notices.NoticeCount();
  }

  RecordingSink sink;
  std::unique_ptr<::hyleon::pgwire::Session> session;
};

}

TEST_CASE("the ON COMMIT clause a non temporary table carries", "[pgwire_on_commit]") {
  const CatalogDeployment deployment;
  const Harness session(deployment);
  REQUIRE((session.session != nullptr));

  CHECK(
      (session.ErrorOf("CREATE TABLE on_commit_rejected (id INTEGER) ON COMMIT DROP") == "0A000"));
  CHECK((session.ErrorOf("SELECT count(*) FROM on_commit_rejected") == "42P01"));

  REQUIRE(session.ErrorOf("CREATE TABLE permanent_rows (id INTEGER)").empty());
  REQUIRE(session.ErrorOf("INSERT INTO permanent_rows VALUES (1)").empty());
  CHECK((session.ErrorOf("CREATE TABLE permanent_rows (id INTEGER) ON COMMIT DROP") == "0A000"));
  CHECK((session.ErrorOf("CREATE TABLE permanent_rows (id INTEGER) ON COMMIT DELETE ROWS") ==
         "0A000"));
  CHECK((session.ValueOf("SELECT count(*) FROM permanent_rows") == "1"));
}

TEST_CASE("a temporary table statement that fails leaves no cleanup behind", "[pgwire_on_commit]") {
  const CatalogDeployment deployment;
  const Harness session(deployment);
  REQUIRE((session.session != nullptr));

  REQUIRE(session.ErrorOf("CREATE TABLE kept_after_drop (id INTEGER)").empty());
  REQUIRE(session.ErrorOf("INSERT INTO kept_after_drop VALUES (7)").empty());
  CHECK(!session
             .ErrorOf("CREATE TEMP TABLE kept_after_drop (id INTEGER, bad UNKNOWN_TYPE) "
                      "ON COMMIT DROP")
             .empty());
  REQUIRE(session.ErrorOf("SELECT 1").empty());
  CHECK((session.ValueOf("SELECT count(*) FROM kept_after_drop") == "1"));

  REQUIRE(session.ErrorOf("CREATE TABLE kept_after_delete (id INTEGER)").empty());
  REQUIRE(session.ErrorOf("INSERT INTO kept_after_delete VALUES (8)").empty());
  CHECK(!session
             .ErrorOf("CREATE TEMP TABLE kept_after_delete (id INTEGER, bad UNKNOWN_TYPE) "
                      "ON COMMIT DELETE ROWS")
             .empty());
  REQUIRE(session.ErrorOf("SELECT 1").empty());
  CHECK((session.ValueOf("SELECT count(*) FROM kept_after_delete") == "1"));
}

TEST_CASE("the cleanup of a temporary table at commit stays in the temporary schema",
          "[pgwire_on_commit]") {
  const CatalogDeployment deployment;
  const Harness session(deployment);
  REQUIRE((session.session != nullptr));

  REQUIRE(session.ErrorOf("BEGIN").empty());
  REQUIRE(session.ErrorOf("CREATE TEMP TABLE swapped_in (id INTEGER) ON COMMIT DROP").empty());
  REQUIRE(session.ErrorOf("INSERT INTO swapped_in VALUES (1)").empty());
  REQUIRE(session.ErrorOf("DROP TABLE swapped_in").empty());
  REQUIRE(session.ErrorOf("CREATE TABLE swapped_in (id INTEGER)").empty());
  REQUIRE(session.ErrorOf("INSERT INTO swapped_in VALUES (9)").empty());
  REQUIRE(session.ErrorOf("COMMIT").empty());
  CHECK(session.ErrorOf("SELECT count(*) FROM swapped_in").empty());
  CHECK((session.ValueOf("SELECT count(*) FROM swapped_in") == "1"));
}

TEST_CASE("the temporary table cleanup replay.sql relies on", "[pgwire_on_commit]") {
  const CatalogDeployment deployment;
  const Harness session(deployment);
  REQUIRE((session.session != nullptr));

  REQUIRE(session.ErrorOf("CREATE TABLE replay_target (id INTEGER)").empty());
  REQUIRE(session.ErrorOf("BEGIN").empty());
  REQUIRE(session.ErrorOf("CREATE TEMP TABLE replay_staging (LIKE replay_target) ON COMMIT DROP")
              .empty());
  REQUIRE((session.ValueOf("SELECT count(*) FROM replay_staging") == "0"));
  REQUIRE(session.ErrorOf("INSERT INTO replay_staging VALUES (3)").empty());
  CHECK((session.ValueOf("SELECT count(*) FROM replay_staging") == "1"));
  REQUIRE(session.ErrorOf("COMMIT").empty());
  CHECK((session.ErrorOf("SELECT count(*) FROM replay_staging") == "42P01"));

  REQUIRE(session.ErrorOf("BEGIN").empty());
  REQUIRE(
      session.ErrorOf("CREATE TEMP TABLE replay_cleared (LIKE replay_target) ON COMMIT DELETE ROWS")
          .empty());
  REQUIRE(session.ErrorOf("INSERT INTO replay_cleared VALUES (9)").empty());
  CHECK((session.ValueOf("SELECT count(*) FROM replay_cleared") == "1"));
  REQUIRE(session.ErrorOf("COMMIT").empty());
  CHECK((session.ValueOf("SELECT count(*) FROM replay_cleared") == "0"));
}

TEST_CASE("a temporary table cleanup that fails is reported", "[pgwire_on_commit]") {
  const CatalogDeployment deployment;
  const Harness session(deployment);
  REQUIRE((session.session != nullptr));

  REQUIRE(session.ErrorOf("BEGIN").empty());
  REQUIRE(session.ErrorOf("CREATE TEMP TABLE gone_before_commit (id INTEGER) ON COMMIT DELETE ROWS")
              .empty());
  REQUIRE(session.ErrorOf("DROP TABLE gone_before_commit").empty());
  CHECK((session.NoticeCountOf("COMMIT") >= 1));
}
