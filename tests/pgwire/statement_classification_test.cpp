#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::CatalogDeployment;
using ::hyleon::testing::Deployment;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::Run;
using ::hyleon::testing::SessionOptionsFor;

constexpr const char* kApplicationName = "hyleon_statement_classification_test";

void PrepareDeployment(Deployment& deployment) {
  REQUIRE(Run(deployment, "ATTACH ':memory:' AS hyleon"));
}

struct StartedSession {
  explicit StartedSession(const Deployment& deployment)
      : session(deployment.database, SessionOptionsFor("hyleon")) {
    RecordingSink start_sink;
    started = session.Start(kApplicationName, start_sink);
  }

  ::hyleon::pgwire::Session session;
  bool started = false;
};

struct TagCase {
  std::string sql;
  std::string kinds;
  std::string tag;
  std::string notice_sqlstate;
};

void ExpectTag(RecordingSink& sink, const std::string& sql, const TagCase& expected) {
  INFO(sql + " -> " + expected.tag);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.NoticeSqlState() == expected.notice_sqlstate));
  REQUIRE((sink.CommandTags() == std::vector<std::string>{expected.tag}));
  const std::string kinds = sink.MessageKinds();
  INFO("kinds=[" + kinds + "] expected=[" + expected.kinds + "]");
  REQUIRE((kinds == expected.kinds));
}

std::vector<std::string> TagsOf(::hyleon::pgwire::Session& session, const std::string& sql) {
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  REQUIRE(sink.ErrorSqlState().empty());
  return sink.CommandTags();
}

}

TEST_CASE("a fill-from-query keyword inside a literal still reports rows", "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink sink;
  started.session.SimpleQuery("SELECT 'AS SELECT' AS note", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.MessageCount('T') == 1));
  REQUIRE((sink.MessageCount('D') == 1));
  REQUIRE((sink.CommandTag() == "SELECT 1"));
}

TEST_CASE("a fill-from-query keyword inside a quoted identifier still reports rows",
          "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.t (\"AS SELECT\" INTEGER)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.t VALUES (7)"));
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink sink;
  started.session.SimpleQuery("SELECT \"AS SELECT\" FROM hyleon.main.t", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.MessageCount('T') == 1));
  REQUIRE((sink.MessageCount('D') == 1));
  REQUIRE((sink.CommandTag() == "SELECT 1"));
}

TEST_CASE("a fill-from-query keyword inside a column default keeps the CREATE tag",
          "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink sink;
  started.session.SimpleQuery("CREATE TABLE defaults (x VARCHAR DEFAULT 'AS SELECT')", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.CommandTag() == "CREATE TABLE"));
}

TEST_CASE("a parenthesis inside a literal keeps the data modifying CTE tag", "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.t (x INTEGER)"));
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink sink;
  started.session.SimpleQuery(
      "WITH x AS (SELECT '(' AS c) INSERT INTO hyleon.main.t SELECT 7 FROM x", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.CommandTag() == "INSERT 0 1"));
}

TEST_CASE("a quoted object name is reported whole when its creation is skipped",
          "[pgwire_session]") {
  Deployment deployment;
  PrepareDeployment(deployment);
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.\"a.b\" (x INTEGER)"));
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink sink;
  started.session.SimpleQuery("CREATE TABLE IF NOT EXISTS \"a.b\" AS SELECT 1 WHERE false", sink);
  REQUIRE((sink.NoticeMessage() == "relation \"a.b\" already exists, skipping"));
}

TEST_CASE("a skipped table creation reports the tag a completed one reports", "[pgwire_session]") {
  const CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.existing (i INTEGER)"));
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.existing_as AS SELECT 1 AS a"));
  StartedSession started(deployment);
  REQUIRE(started.started);

  const std::vector<TagCase> cases = {
      {"CREATE TABLE IF NOT EXISTS hyleon.main.existing (i INTEGER)", "CZ", "CREATE TABLE", ""},
      {"CREATE TABLE IF NOT EXISTS hyleon.main.existing_as AS SELECT 1 AS a", "NCZ", "SELECT 0",
       "42P07"},
      {"CREATE TABLE IF NOT EXISTS hyleon.main.existing_as AS SELECT 2 WHERE false", "NCZ",
       "SELECT 0", "42P07"},
      {"CREATE TABLE IF NOT EXISTS hyleon.main.existing_as AS SELECT 'AS SELECT' AS s", "NCZ",
       "SELECT 0", "42P07"},
      {"DROP TABLE IF EXISTS hyleon.main.missing", "CZ", "DROP TABLE", ""},
      {"DROP TABLE IF EXISTS hyleon.main.missing CASCADE", "CZ", "DROP TABLE", ""},
  };
  for (const TagCase& expected : cases) {
    RecordingSink sink;
    started.session.SimpleQuery(expected.sql, sink);
    ExpectTag(sink, expected.sql, expected);
    REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  }
  REQUIRE((TagsOf(started.session, "SELECT count(*) FROM hyleon.main.existing") ==
           std::vector<std::string>{"SELECT 1"}));
  REQUIRE((TagsOf(started.session, "DROP TABLE IF EXISTS hyleon.main.missing") ==
           std::vector<std::string>{"DROP TABLE"}));
}

TEST_CASE("a table creation that runs reports the tag a skipped one reports", "[pgwire_session]") {
  const CatalogDeployment deployment;
  StartedSession started(deployment);
  REQUIRE(started.started);

  const std::vector<TagCase> cases = {
      {"CREATE TABLE first (i INTEGER)", "CZ", "CREATE TABLE", ""},
      {"CREATE TABLE second AS SELECT 1 AS a", "CZ", "SELECT 1", ""},
      {"CREATE TABLE third AS SELECT 1 AS a WHERE false", "CZ", "SELECT 0", ""},
      {"CREATE TABLE fourth AS SELECT 'AS SELECT' AS s", "CZ", "SELECT 1", ""},
  };
  for (const TagCase& expected : cases) {
    RecordingSink sink;
    started.session.SimpleQuery(expected.sql, sink);
    ExpectTag(sink, expected.sql, expected);
  }
}

TEST_CASE("a transaction control statement reports the PostgreSQL word for it",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  StartedSession started(deployment);
  REQUIRE(started.started);

  const std::vector<TagCase> begins = {
      {"BEGIN", "CZ", "BEGIN", ""},
      {"BEGIN TRANSACTION", "CZ", "BEGIN", ""},
      {"BEGIN WORK", "CZ", "BEGIN", ""},
      {"START TRANSACTION", "CZ", "BEGIN", ""},
  };
  for (const TagCase& expected : begins) {
    RecordingSink sink;
    started.session.SimpleQuery(expected.sql, sink);
    ExpectTag(sink, expected.sql, expected);
    REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

    RecordingSink nested;
    started.session.SimpleQuery(expected.sql, nested);
    ExpectTag(nested, expected.sql, {expected.sql, "NCZ", "BEGIN", "25001"});
    REQUIRE((nested.NoticeMessage() == "there is already a transaction in progress"));
    REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

    RecordingSink ended;
    started.session.SimpleQuery("ROLLBACK", ended);
    REQUIRE((ended.CommandTag() == "ROLLBACK"));
    REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  }

  const std::vector<TagCase> ends = {
      {"COMMIT", "NCZ", "COMMIT", "25P01"},  {"COMMIT AND CHAIN", "NCZ", "COMMIT", "25P01"},
      {"END", "NCZ", "COMMIT", "25P01"},     {"ROLLBACK", "NCZ", "ROLLBACK", "25P01"},
      {"ABORT", "NCZ", "ROLLBACK", "25P01"},
  };
  for (const TagCase& expected : ends) {
    RecordingSink sink;
    started.session.SimpleQuery(expected.sql, sink);
    ExpectTag(sink, expected.sql, expected);
    REQUIRE((sink.NoticeMessage() == "there is no transaction in progress"));
    REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  }
}

TEST_CASE("a transaction control statement inside a transaction reports the same word",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  StartedSession started(deployment);
  REQUIRE(started.started);

  RecordingSink began;
  started.session.SimpleQuery("BEGIN", began);
  REQUIRE((began.CommandTag() == "BEGIN"));

  RecordingSink committed;
  started.session.SimpleQuery("END", committed);
  REQUIRE((committed.NoticeSqlState().empty()));
  REQUIRE((committed.CommandTag() == "COMMIT"));
  REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxIdle));

  started.session.SimpleQuery("START TRANSACTION", began);
  RecordingSink aborted;
  started.session.SimpleQuery("ABORT", aborted);
  REQUIRE((aborted.NoticeSqlState().empty()));
  REQUIRE((aborted.CommandTag() == "ROLLBACK"));
  REQUIRE((started.session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

TEST_CASE("a statement batch reports the tags the statements report one at a time",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.batched (i INTEGER)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.batched VALUES (1), (2)"));

  const std::vector<std::string> batch = {
      "CREATE TABLE IF NOT EXISTS hyleon.main.batched AS SELECT 1 AS a",
      "COPY (SELECT 1 AS a) TO STDOUT",
      "SELECT count(*) FROM hyleon.main.batched",
  };
  std::vector<std::string> one_at_a_time;
  for (const std::string& sql : batch) {
    StartedSession started(deployment);
    REQUIRE(started.started);
    one_at_a_time.push_back(TagsOf(started.session, sql).front());
  }
  REQUIRE((one_at_a_time == std::vector<std::string>{"SELECT 0", "COPY 1", "SELECT 1"}));

  StartedSession started(deployment);
  REQUIRE(started.started);
  REQUIRE((TagsOf(started.session, batch[0] + "; " + batch[1] + "; " + batch[2]) == one_at_a_time));

  StartedSession reversed_session(deployment);
  REQUIRE(reversed_session.started);
  REQUIRE((TagsOf(reversed_session.session, batch[1] + "; " + batch[0]) ==
           std::vector<std::string>{"COPY 1", "SELECT 0"}));
  REQUIRE((TagsOf(reversed_session.session, batch[0] + "; " + batch[0]) ==
           std::vector<std::string>{"SELECT 0", "SELECT 0"}));
}

TEST_CASE("the paths that report no row description keep their command tag", "[pgwire_session]") {
  const CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.present (i INTEGER)"));
  StartedSession started(deployment);
  REQUIRE(started.started);

  const std::vector<std::pair<std::string, std::string>> cases = {
      {"CREATE TABLE IF NOT EXISTS hyleon.main.present (i INTEGER)", "CREATE TABLE"},
      {"DROP TABLE IF EXISTS hyleon.main.absent", "DROP TABLE"},
  };
  for (const auto& [sql, tag] : cases) {
    RecordingSink sink;
    started.session.SimpleQuery(sql, sink);
    REQUIRE(sink.ErrorSqlState().empty());
    REQUIRE((sink.MessageKinds() == "CZ"));
    REQUIRE((sink.CommandTag() == tag));
  }
}
