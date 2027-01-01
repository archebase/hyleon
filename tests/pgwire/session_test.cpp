#include "hyleon/pgwire/session.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/catalog_compat.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/scram.hpp"

#include "duckdb.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include "catch.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::common;
using namespace ::hyleon::pgwire;

namespace {

void RemoveFile(const char* path) {
  REQUIRE((std::remove(path) == 0 || errno == ENOENT));
}

using ::hyleon::testing::BinaryCopyRecords;
using ::hyleon::testing::CatalogDeployment;
using ::hyleon::testing::Deployment;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::Run;
using ::hyleon::testing::SessionOptionsFor;
using ::hyleon::testing::SqlStateOf;
using ::hyleon::testing::TextOf;

struct StartResult {
  bool started = false;
  std::string sqlstate;
  std::string message;
};

StartResult StartSession(const Deployment& deployment, const std::string& requested_catalog,
                         const std::string& timezone = "UTC") {
  auto options = SessionOptionsFor(deployment.default_catalog, requested_catalog, timezone);
  ::hyleon::pgwire::Session session(deployment.database, std::move(options));
  RecordingSink sink;
  StartResult result;
  result.started = session.Start("hyleon_session_test", sink);
  result.sqlstate = sink.ErrorSqlState();
  result.message = sink.ErrorMessage();
  return result;
}

std::unique_ptr<::hyleon::pgwire::Session> StartSessionFor(const Deployment& deployment,
                                                           const std::string& name) {
  RecordingSink sink;
  auto session = ::hyleon::testing::StartSession(
      deployment.database,
      SessionOptionsFor(deployment.default_catalog, deployment.default_catalog), name, sink);
  REQUIRE((session != nullptr));
  return session;
}

struct ListedSetting {
  std::string name;
  std::string value;
};

class AllSettingsSink final : public ::hyleon::pgwire::MessageSink {
public:
  void Send(::hyleon::pgwire::Buffer& messages) override {
    messages_.append(messages.Data());
    messages.Clear();
  }

  [[nodiscard]] std::vector<ListedSetting> Listed() const {
    std::vector<ListedSetting> listed;
    size_t position = 0;
    while (position + 5 <= messages_.size()) {
      const char kind = messages_[position];
      const uint32_t length = ::hyleon::pgwire::ReadBigEndianUInt32(messages_, position + 1);
      if (length < 4 || position + 1 + length > messages_.size()) {
        break;
      }
      const size_t fields_at = position + 5;
      const size_t end = position + 1 + length;
      position = end;
      if (kind != 'D' || fields_at + 2 > end) {
        continue;
      }
      const uint32_t columns = ::hyleon::pgwire::ReadBigEndianUInt16(messages_, fields_at);
      size_t field_at = fields_at + 2;
      std::vector<std::string> fields;
      for (uint32_t column = 0; column < columns && field_at + 4 <= end; column++) {
        const uint32_t field_size = ::hyleon::pgwire::ReadBigEndianUInt32(messages_, field_at);
        field_at += 4;
        if (field_at + field_size > end) {
          break;
        }
        fields.emplace_back(messages_.substr(field_at, field_size));
        field_at += field_size;
      }
      if (fields.size() == 3) {
        listed.push_back({fields[0], fields[1]});
      }
    }
    return listed;
  }

private:
  std::string messages_;
};

std::vector<ListedSetting> ListedSettings(::hyleon::pgwire::Session& session) {
  AllSettingsSink sink;
  session.SimpleQuery("SHOW ALL", sink);
  return sink.Listed();
}

int64_t WrittenRowCount(const Deployment& deployment) {
  duckdb::Connection connection(*deployment.database);
  auto result = connection.Query("SELECT count(*) FROM hyleon.main.write_probe");
  REQUIRE((result != nullptr));
  REQUIRE((!result->HasError()));
  return result->Collection().GetValue(0, 0).GetValue<int64_t>();
}

void RequireFailedBatch(const RecordingSink& sink) {
  REQUIRE((sink.MessageCount('E') == 1));
  REQUIRE((sink.MessageCount('C') == 0));
  REQUIRE((sink.MessageCount('D') == 0));
  REQUIRE((sink.MessageCount('T') == 0));
  REQUIRE((sink.MessageCount('S') == 0));
  REQUIRE((sink.MessageCount('Z') == 1));
}

void RequireFailedStatement(::hyleon::pgwire::Session& session, const Deployment& deployment,
                            const std::string& sql, const char* sqlstate) {
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  RequireFailedBatch(sink);
  REQUIRE((sink.ErrorSqlState() == sqlstate));
  REQUIRE((WrittenRowCount(deployment) == 0));
}

::hyleon::pgwire::SessionOptions BehavioralSettingOptions(const Deployment& deployment,
                                                          std::string_view name,
                                                          std::string_view value) {
  auto options = SessionOptionsFor(deployment.default_catalog, deployment.default_catalog);
  options.startup_options = {{std::string(name), std::string(value)}};
  return options;
}

void RequireSessionText(::hyleon::pgwire::Session& session, std::string_view sql,
                        const char* expected) {
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.FirstTextValue() == expected));
}

void CheckFloatDigitsRejections(::hyleon::pgwire::Session& session) {
  REQUIRE((SqlStateOf(session, "SET extra_float_digits = 'abc'") == "22023"));
  REQUIRE((SqlStateOf(session, "SET extra_float_digits = '1.5'") == "22023"));
  REQUIRE((SqlStateOf(session, "SET extra_float_digits = '7junk'") == "22023"));
  REQUIRE((SqlStateOf(session, "SET extra_float_digits = 4") == "22023"));
  REQUIRE((SqlStateOf(session, "SET extra_float_digits = -16") == "22023"));
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "1"));
  REQUIRE((TextOf(session, "SELECT CAST(1.2345678901234567 AS DOUBLE)") == "1.2345678901234567"));
}

void CheckFloatDigitsAcceptedValues(::hyleon::pgwire::Session& session) {
  REQUIRE(SqlStateOf(session, "SET extra_float_digits = -1").empty());
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "-1"));
  RequireSessionText(session, "SELECT CAST(1.2345678901234567 AS DOUBLE)", "1.2345678901235");
  RequireSessionText(session, "SELECT CAST(1.2345678901234567 AS REAL)", "1.2346");
  REQUIRE(SqlStateOf(session, "SET extra_float_digits = -15").empty());
  RequireSessionText(session, "SHOW extra_float_digits", "-15");
  RequireSessionText(session, "SELECT CAST(1.2345678901234567 AS DOUBLE)", "1");
  RequireSessionText(session, "SELECT CAST(1.2345678901234567 AS REAL)", "1");
  REQUIRE(SqlStateOf(session, "SET extra_float_digits = 3").empty());
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "3"));
  REQUIRE((TextOf(session, "SELECT CAST(1.2345678901234567 AS DOUBLE)") == "1.2345678901234567"));
  RequireSessionText(session, "SELECT CAST(1.2345678901234567 AS REAL)", "1.2345679");
}

void CheckConformingStringValues(::hyleon::pgwire::Session& session) {
  REQUIRE((SqlStateOf(session, "SET standard_conforming_strings = 'off'") == "0A000"));
  REQUIRE((SqlStateOf(session, "SET standard_conforming_strings = off") == "0A000"));
  REQUIRE((SqlStateOf(session, "SET standard_conforming_strings = 'nonsense'") == "22023"));
  REQUIRE((TextOf(session, "SHOW standard_conforming_strings") == "on"));
  REQUIRE(SqlStateOf(session, "SET standard_conforming_strings = true").empty());
  REQUIRE(SqlStateOf(session, "SET standard_conforming_strings = '1'").empty());
  REQUIRE((TextOf(session, "SHOW standard_conforming_strings") == "on"));
  REQUIRE((SqlStateOf(session, "SET standard_conforming_strings = 'f'") == "0A000"));
  REQUIRE((SqlStateOf(session, "SET standard_conforming_strings = 'maybe'") == "22023"));
  REQUIRE(SqlStateOf(session, "SET standard_conforming_strings = 't'").empty());
}

void CheckBehavioralStartupOptions(Deployment& deployment) {
  ::hyleon::pgwire::Session rejected_float(
      deployment.database, BehavioralSettingOptions(deployment, "extra_float_digits", "99"));
  RecordingSink rejected_float_sink;
  REQUIRE(!rejected_float.Start("hyleon_session_test", rejected_float_sink));
  REQUIRE((rejected_float_sink.ErrorSqlState() == "22023"));

  ::hyleon::pgwire::Session rejected_conforming(
      deployment.database,
      BehavioralSettingOptions(deployment, "standard_conforming_strings", "off"));
  RecordingSink rejected_conforming_sink;
  REQUIRE(!rejected_conforming.Start("hyleon_session_test", rejected_conforming_sink));
  REQUIRE((rejected_conforming_sink.ErrorSqlState() == "0A000"));

  ::hyleon::pgwire::Session accepted_float(
      deployment.database, BehavioralSettingOptions(deployment, "extra_float_digits", "3"));
  RecordingSink accepted_float_sink;
  REQUIRE(accepted_float.Start("hyleon_session_test", accepted_float_sink));
  RecordingSink accepted_show_sink;
  accepted_float.SimpleQuery("SHOW extra_float_digits", accepted_show_sink);
  REQUIRE((accepted_show_sink.FirstTextValue() == "3"));
}

bool TableExists(Deployment& deployment, const std::string& name) {
  duckdb::Connection connection(*deployment.database);
  auto result =
      connection.Query("SELECT count(*) FROM duckdb_tables() WHERE table_name = '" + name + "'");
  return result != nullptr && !result->HasError() && result->RowCount() > 0 &&
         result->Collection().GetValue(0, 0).ToString() != "0";
}

}

TEST_CASE("a deployment that serves no catalog", "[pgwire_session]") {
  Deployment const deployment;

  const auto named = StartSession(deployment, "hyleon");
  REQUIRE(!named.started);
  REQUIRE((named.sqlstate == "3D000"));

  const auto unnamed = StartSession(deployment, "");
  REQUIRE(!unnamed.started);
  REQUIRE((unnamed.sqlstate == "3D000"));

  const auto missing = StartSession(deployment, "missing_catalog");
  REQUIRE(!missing.started);
  REQUIRE((missing.sqlstate == "3D000"));

  REQUIRE(StartSession(deployment, "postgres").started);
}

TEST_CASE("a catalog the deployment serves", "[pgwire_session]") {
  CatalogDeployment deployment;

  REQUIRE(StartSession(deployment, "hyleon").started);
  REQUIRE(StartSession(deployment, "").started);
  REQUIRE(StartSession(deployment, "postgres").started);

  const auto missing = StartSession(deployment, "missing_catalog");
  REQUIRE(!missing.started);
  REQUIRE((missing.sqlstate == "3D000"));

  REQUIRE(Run(deployment, "ATTACH ':memory:' AS \"hyleon\"\"quoted\""));
  REQUIRE(StartSession(deployment, "hyleon\"quoted").started);
}

TEST_CASE("the last catalog dropped", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(StartSession(deployment, "hyleon").started);

  REQUIRE(Run(deployment, "DETACH hyleon"));
  const auto dropped = StartSession(deployment, "hyleon");
  REQUIRE(!dropped.started);
  REQUIRE((dropped.sqlstate == "3D000"));

  const auto default_dropped = StartSession(deployment, "");
  REQUIRE(!default_dropped.started);
  REQUIRE((default_dropped.sqlstate == "3D000"));

  REQUIRE(StartSession(deployment, "postgres").started);
}

TEST_CASE("a deployment without a default catalog", "[pgwire_session]") {
  Deployment deployment;
  deployment.default_catalog = "";

  REQUIRE(StartSession(deployment, "").started);
  const auto named = StartSession(deployment, "hyleon");
  REQUIRE(!named.started);
  REQUIRE((named.sqlstate == "3D000"));
}

TEST_CASE("the settings a deployment owns", "[pgwire_session]") {
  const CatalogDeployment deployment;

  ::hyleon::pgwire::Session session(deployment.database, SessionOptionsFor("hyleon"));
  RecordingSink sink;
  REQUIRE(session.Start("hyleon_session_test", sink));

  const auto sqlstate_of = [&](const std::string& sql) {
    RecordingSink statement_sink;
    session.SimpleQuery(sql, statement_sink);
    return statement_sink.ErrorSqlState();
  };
  REQUIRE((sqlstate_of("SET hyleon_metadata_path = '/tmp/other.duckdb'") == "55P02"));
  REQUIRE((sqlstate_of("SET hyleon_metadata_backend = 'postgres'") == "55P02"));
  REQUIRE((sqlstate_of("SET hyleon_metadata_dsn = 'host=elsewhere'") == "55P02"));
  REQUIRE((sqlstate_of("SET GLOBAL hyleon_metadata_path = '/tmp/other.duckdb'") == "55P02"));
  REQUIRE((sqlstate_of("RESET hyleon_metadata_path") == "55P02"));
  REQUIRE((sqlstate_of("SET active_grammar_extensions = []") == "55P02"));
  REQUIRE((sqlstate_of("RESET active_grammar_extensions") == "55P02"));
  REQUIRE(sqlstate_of("RESET ALL").empty());
  REQUIRE(sqlstate_of("SET application_name = 'hyleon-session-test'").empty());
}

TEST_CASE("a failed session option statement stops its batch", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.write_probe (id INTEGER)"));

  ::hyleon::pgwire::Session session(deployment.database, SessionOptionsFor("hyleon"));
  RecordingSink start_sink;
  REQUIRE(session.Start("hyleon_session_test", start_sink));

  RequireFailedStatement(
      session, deployment,
      "SET hyleon_metadata_dsn = 'host=elsewhere'; INSERT INTO hyleon.main.write_probe VALUES (1)",
      "55P02");
  RequireFailedStatement(
      session, deployment,
      "SET client_encoding = 'LATIN1'; INSERT INTO hyleon.main.write_probe VALUES (2)", "0A000");
  RequireFailedStatement(
      session, deployment,
      "SET TIME ZONE 'Bogus/Zone'; INSERT INTO hyleon.main.write_probe VALUES (3)", "22023");

  RecordingSink reset_all_sink;
  session.SimpleQuery("RESET ALL; INSERT INTO hyleon.main.write_probe VALUES (4)", reset_all_sink);
  REQUIRE(reset_all_sink.ErrorSqlState().empty());
  REQUIRE((reset_all_sink.MessageCount('C') == 2));
  REQUIRE((reset_all_sink.MessageCount('Z') == 1));
  REQUIRE((WrittenRowCount(deployment) == 1));
}

TEST_CASE("a setting that decides server behavior rejects values it cannot honor",
          "[pgwire_session]") {
  CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "1"));
  REQUIRE((TextOf(session, "SHOW standard_conforming_strings") == "on"));
  REQUIRE((TextOf(session, "SELECT CAST(1.2345678901234567 AS DOUBLE)") == "1.2345678901234567"));

  CheckFloatDigitsRejections(session);
  CheckFloatDigitsAcceptedValues(session);
  CheckConformingStringValues(session);
  CheckBehavioralStartupOptions(deployment);
}

TEST_CASE("a setting value that fails to evaluate reports the engine's error", "[pgwire_session]") {
  const CatalogDeployment deployment;
  ::hyleon::pgwire::Session session(deployment.database, SessionOptionsFor("hyleon"));
  RecordingSink sink;
  REQUIRE(session.Start("hyleon_session_test", sink));
  REQUIRE((SqlStateOf(session, "SET application_name = missing_function()") == "42883"));
  REQUIRE((TextOf(session, "SHOW application_name") == "hyleon_session_test"));
}

TEST_CASE("a session shows and refuses the read-only parameters it reports at startup",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;
  const std::string handshake_iterations = std::to_string(::hyleon::pgwire::ScramIterations());

  REQUIRE((TextOf(session, "SHOW in_hot_standby") == "off"));
  REQUIRE((TextOf(session, "SHOW scram_iterations") == handshake_iterations));

  REQUIRE((SqlStateOf(session, "SET in_hot_standby = 'on'") == "55P02"));
  REQUIRE((SqlStateOf(session, "RESET in_hot_standby") == "55P02"));
  REQUIRE((SqlStateOf(session, "SET scram_iterations = 4096") == "55P02"));
  REQUIRE((SqlStateOf(session, "RESET scram_iterations") == "55P02"));
  REQUIRE((TextOf(session, "SHOW in_hot_standby") == "off"));
  REQUIRE((TextOf(session, "SHOW scram_iterations") == handshake_iterations));

  REQUIRE(SqlStateOf(session, "RESET ALL").empty());
  REQUIRE((TextOf(session, "SHOW in_hot_standby") == "off"));
  REQUIRE((TextOf(session, "SHOW scram_iterations") == handshake_iterations));

  REQUIRE(SqlStateOf(session, "DISCARD ALL").empty());
  REQUIRE((TextOf(session, "SHOW in_hot_standby") == "off"));
  REQUIRE((TextOf(session, "SHOW scram_iterations") == handshake_iterations));
}

TEST_CASE("a session shows every parameter it lists in SHOW ALL", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  REQUIRE(SqlStateOf(session, "SET application_name = 'hyleon-show-all'").empty());
  REQUIRE(SqlStateOf(session, "SET extra_float_digits = 3").empty());
  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());

  const auto listed = ListedSettings(session);
  REQUIRE((listed.size() == 364));
  for (const auto& setting : listed) {
    INFO(setting.name);
    REQUIRE((TextOf(session, "SHOW " + setting.name) == setting.value));
  }
  REQUIRE((TextOf(session, "SHOW application_name") == "hyleon-show-all"));
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "3"));
  REQUIRE((TextOf(session, "SHOW in_hot_standby") == "off"));
}

namespace {

::hyleon::pgwire::SessionOptions QuotableSessionOptions(const Deployment& deployment) {
  return SessionOptionsFor(deployment.default_catalog, deployment.default_catalog);
}

void RequireRejectedStartupCreatesNoTable(CatalogDeployment& deployment,
                                          ::hyleon::pgwire::SessionOptions options,
                                          const char* table) {
  ::hyleon::pgwire::Session session(deployment.database, std::move(options));
  RecordingSink sink;
  REQUIRE(!session.Start("hyleon_session_test", sink));
  REQUIRE(!sink.ErrorSqlState().empty());
  REQUIRE(!TableExists(deployment, table));
}

void RequireQuotedStartupNameRefused(CatalogDeployment& deployment) {
  auto options = QuotableSessionOptions(deployment);
  options.startup_options = {
      {"TimeZone/**/TO/**/'UTC';CREATE/**/TABLE/**/startup_option_injected(x/**/INTEGER);--", "1"}};
  RequireRejectedStartupCreatesNoTable(deployment, std::move(options), "startup_option_injected");
}

void RequireUnquotedStartupNameApplied(Deployment& deployment) {
  auto options = QuotableSessionOptions(deployment);
  options.startup_options = {{"search_path", "main"}};
  ::hyleon::pgwire::Session session(deployment.database, std::move(options));
  RecordingSink sink;
  REQUIRE(session.Start("hyleon_session_test", sink));
  RecordingSink show_sink;
  session.SimpleQuery("SHOW search_path", show_sink);
  REQUIRE((show_sink.FirstTextValue().find("main") != std::string::npos));
}

void RequireQuotedTimezoneRefused(CatalogDeployment& deployment) {
  auto options = QuotableSessionOptions(deployment);
  options.timezone = "UTC';CREATE/**/TABLE/**/timezone_injected(x/**/INTEGER);--";
  RequireRejectedStartupCreatesNoTable(deployment, std::move(options), "timezone_injected");
}

void RequireQuotedBufferSizeRefused(CatalogDeployment& deployment) {
  auto options = QuotableSessionOptions(deployment);
  options.max_streaming_buffer_size = "1';CREATE/**/TABLE/**/buffer_injected(x/**/INTEGER);--";
  RequireRejectedStartupCreatesNoTable(deployment, std::move(options), "buffer_injected");
}

}

TEST_CASE("startup option names and configuration values are quoted", "[pgwire_session]") {
  CatalogDeployment deployment;
  RequireQuotedStartupNameRefused(deployment);
  RequireUnquotedStartupNameApplied(deployment);
  RequireQuotedTimezoneRefused(deployment);
  RequireQuotedBufferSizeRefused(deployment);
}

TEST_CASE("a session reports the zone its own statement applied", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  RecordingSink set_sink;
  session.SimpleQuery("SET TIME ZONE 'Asia/Shanghai'", set_sink);
  REQUIRE(set_sink.ErrorSqlState().empty());

  RecordingSink show_sink;
  session.SimpleQuery("SHOW timezone", show_sink);
  REQUIRE(show_sink.ErrorSqlState().empty());
  REQUIRE((show_sink.FirstTextValue() == "Asia/Shanghai"));

  RecordingSink scoped_sink;
  session.SimpleQuery("SET SESSION TIME ZONE 'UTC'", scoped_sink);
  REQUIRE(scoped_sink.ErrorSqlState().empty());
  RecordingSink shown_again;
  session.SimpleQuery("SHOW timezone", shown_again);
  REQUIRE((shown_again.FirstTextValue() == "UTC"));

  RecordingSink rejected_sink;
  session.SimpleQuery("SET TIME ZONE TO 'UTC'", rejected_sink);
  REQUIRE((rejected_sink.ErrorSqlState() == "42601"));

  RecordingSink quoted_sink;
  session.SimpleQuery("SET TIME ZONE 'Bogus''Zone'", quoted_sink);
  REQUIRE((quoted_sink.ErrorSqlState() == "22023"));
}

TEST_CASE("a session reads and resets its time zone through the SQL standard words",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_time_zone_words_test");
  auto& session = *session_owner;

  RecordingSink set_sink;
  session.SimpleQuery("SET TIME ZONE 'Asia/Shanghai'", set_sink);
  REQUIRE(set_sink.ErrorSqlState().empty());

  RecordingSink shown;
  session.SimpleQuery("SHOW TIME ZONE", shown);
  REQUIRE(shown.ErrorSqlState().empty());
  REQUIRE((shown.FirstTextValue() == "Asia/Shanghai"));

  RecordingSink reset_sink;
  session.SimpleQuery("RESET TIME ZONE", reset_sink);
  REQUIRE(reset_sink.ErrorSqlState().empty());
  REQUIRE((reset_sink.CommandTag() == "RESET"));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
}

TEST_CASE("an ALL settings statement refuses words after ALL", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_all_settings_words_test");
  auto& session = *session_owner;

  REQUIRE(SqlStateOf(session, "SET application_name = 'hyleon-all-words'").empty());
  for (const char* const sql : {"SHOW ALL garbage", "RESET ALL garbage", "DISCARD ALL garbage",
                                "SHOW ALL ,", "RESET ALL ()", "DISCARD ALL *"}) {
    INFO(sql);
    REQUIRE((SqlStateOf(session, sql) == "42601"));
  }
  REQUIRE((TextOf(session, "SHOW application_name") == "hyleon-all-words"));

  RecordingSink shown;
  session.SimpleQuery("SHOW ALL", shown);
  REQUIRE(shown.ErrorSqlState().empty());
  REQUIRE((shown.MessageCount('T') == 1));

  RecordingSink reset;
  session.SimpleQuery("RESET ALL", reset);
  REQUIRE(reset.ErrorSqlState().empty());
  REQUIRE((reset.CommandTag() == "RESET"));
  REQUIRE((TextOf(session, "SHOW application_name") == "hyleon_all_settings_words_test"));
}

TEST_CASE("a session applies PostgreSQL list quoting to a search path", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE SCHEMA IF NOT EXISTS hyleon.public"));
  REQUIRE(Run(deployment, "CREATE SCHEMA IF NOT EXISTS hyleon.\"$user\""));
  REQUIRE(Run(deployment, "CREATE SCHEMA IF NOT EXISTS hyleon.\"a,b\""));

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  RecordingSink user_sink;
  session.SimpleQuery("SET search_path TO \"$user\", public", user_sink);
  REQUIRE(user_sink.ErrorSqlState().empty());
  RecordingSink user_shown;
  session.SimpleQuery("SHOW search_path", user_shown);
  REQUIRE((user_shown.FirstTextValue() == "hyleon.$user,hyleon.public"));

  RecordingSink extended_sink;
  session.SimpleQuery("SET search_path TO E'public', main", extended_sink);
  REQUIRE(extended_sink.ErrorSqlState().empty());
  RecordingSink extended_shown;
  session.SimpleQuery("SHOW search_path", extended_shown);
  REQUIRE((extended_shown.FirstTextValue() == "hyleon.public,hyleon.main"));

  RecordingSink comma_sink;
  session.SimpleQuery("SET search_path TO 'a,b', main", comma_sink);
  REQUIRE(comma_sink.ErrorSqlState().empty());
  RecordingSink comma_shown;
  session.SimpleQuery("SHOW search_path", comma_shown);
  REQUIRE((comma_shown.FirstTextValue() == "hyleon.\"a,b\",hyleon.main"));

  RecordingSink zone_sink;
  session.SimpleQuery("SET TIME ZONE \"Asia/Shanghai\"", zone_sink);
  REQUIRE(zone_sink.ErrorSqlState().empty());
  RecordingSink zone_shown;
  session.SimpleQuery("SHOW timezone", zone_shown);
  REQUIRE((zone_shown.FirstTextValue() == "Asia/Shanghai"));
}

TEST_CASE("startup options and SET agree on a PostgreSQL list value", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE SCHEMA IF NOT EXISTS hyleon.public"));

  ::hyleon::pgwire::SessionOptions options =
      SessionOptionsFor(deployment.default_catalog, deployment.default_catalog);
  options.startup_options = {{"search_path", "E'public', main"}};
  ::hyleon::pgwire::Session startup_session(deployment.database, std::move(options));
  RecordingSink start_sink;
  REQUIRE(startup_session.Start("hyleon_session_test", start_sink));
  RecordingSink startup_shown;
  startup_session.SimpleQuery("SHOW search_path", startup_shown);
  REQUIRE(startup_shown.ErrorSqlState().empty());

  const auto set_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& set_session = *set_owner;
  RecordingSink set_sink;
  set_session.SimpleQuery("SET search_path TO E'public', main", set_sink);
  REQUIRE(set_sink.ErrorSqlState().empty());
  RecordingSink set_shown;
  set_session.SimpleQuery("SHOW search_path", set_shown);
  REQUIRE((set_shown.FirstTextValue() == startup_shown.FirstTextValue()));
}

TEST_CASE("a session quotes the identity and the version it reports", "[pgwire_session]") {
  const CatalogDeployment deployment;

  ::hyleon::pgwire::SessionOptions options;
  options.catalog = deployment.default_catalog;
  options.requested_catalog = deployment.default_catalog;
  options.user = "hyleon'user";
  options.server_version = "16'0";
  options.timezone = "UTC";
  ::hyleon::pgwire::Session session(deployment.database, std::move(options));
  RecordingSink start_sink;
  REQUIRE(session.Start("hyleon_quoted_identity_test", start_sink));

  RecordingSink user_sink;
  session.SimpleQuery("SELECT current_user", user_sink);
  REQUIRE(user_sink.ErrorSqlState().empty());
  REQUIRE((user_sink.FirstTextValue() == "hyleon'user"));

  RecordingSink version_sink;
  session.SimpleQuery("SELECT version()", version_sink);
  REQUIRE(version_sink.ErrorSqlState().empty());
  REQUIRE((version_sink.FirstTextValue().find("16'0") != std::string::npos));
}

namespace {

void RequireCommentedTimeZoneApplied(::hyleon::pgwire::Session& session) {
  RecordingSink commented_sink;
  session.SimpleQuery("SET /* the zone */ TIME ZONE 'Asia/Shanghai'", commented_sink);
  REQUIRE(commented_sink.ErrorSqlState().empty());
  RecordingSink shown_sink;
  session.SimpleQuery("SHOW timezone", shown_sink);
  REQUIRE((shown_sink.FirstTextValue() == "Asia/Shanghai"));
}

void RequireSearchPathListApplied(Deployment& deployment, ::hyleon::pgwire::Session& session) {
  REQUIRE(Run(deployment, "CREATE SCHEMA IF NOT EXISTS hyleon.scratch"));
  RecordingSink list_sink;
  session.SimpleQuery("SET search_path TO main, scratch", list_sink);
  REQUIRE(list_sink.ErrorSqlState().empty());
}

void RequireTimeZoneDefaultResets(::hyleon::pgwire::Session& session) {
  RecordingSink default_sink;
  session.SimpleQuery("SET TimeZone = DEFAULT", default_sink);
  REQUIRE(default_sink.ErrorSqlState().empty());
  RecordingSink reset_sink;
  session.SimpleQuery("SHOW timezone", reset_sink);
  REQUIRE((reset_sink.FirstTextValue() == "UTC"));
}

}

TEST_CASE("the engine's parser decides what a settings statement says", "[pgwire_session]") {
  CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  RequireCommentedTimeZoneApplied(session);
  RequireSearchPathListApplied(deployment, session);
  RequireTimeZoneDefaultResets(session);
}

TEST_CASE("a session sends exact rounded numeric values from the unchanged SQL",
          "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.numeric_samples(id INTEGER, seconds BIGINT)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.numeric_samples VALUES (1,275705),(2,NULL)"));
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.numeric_fraction(value DECIMAL(18,4))"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.numeric_fraction VALUES (275705.25)"));
  ::hyleon::pgwire::Session session(deployment.database, SessionOptionsFor("hyleon", "hyleon"));
  RecordingSink started;
  REQUIRE(session.Start("hyleon_numeric_test", started));

  RecordingSink values;
  session.SimpleQuery(
      "SELECT ROUND((SUM(s.seconds)/3600.0)::numeric,2) AS hours "
      "FROM numeric_samples s GROUP BY s.id ORDER BY s.id",
      values);
  REQUIRE(values.ErrorSqlState().empty());
  const auto rows = values.FirstColumnValues();
  REQUIRE((rows.size() == 2));
  REQUIRE((rows[0] == std::optional<std::string>("76.58")));
  REQUIRE(!rows[1].has_value());
  const auto field = values.FirstField();
  REQUIRE((std::get<0>(field) == "hours"));
  REQUIRE((std::get<1>(field) == 1700));
  REQUIRE((std::get<2>(field) == static_cast<int32_t>((38U << 16U) | 2U) + 4));

  RecordingSink decimal_value;
  session.SimpleQuery("SELECT ROUND((SUM(value)/3600.0)::numeric,2) FROM numeric_fraction",
                      decimal_value);
  REQUIRE(decimal_value.ErrorSqlState().empty());
  REQUIRE((decimal_value.FirstTextValue() == "76.58"));
}

namespace {

void RequireAnnotationExpressionRead(::hyleon::pgwire::Session& session) {
  RecordingSink values;
  session.SimpleQuery(R"SQL(SELECT segment->>'createdBy'
    FROM annotation CROSS JOIN LATERAL jsonb_array_elements(
      COALESCE(annotation.anno_detail #> '{timeSegment,segments}', '[]'::jsonb)) AS segment
    WHERE segment ? 'createdBy' AND segment ? 'createdTime')SQL",
                      values);
  REQUIRE(values.ErrorSqlState().empty());
  REQUIRE((values.FirstColumnValues() == std::vector<std::optional<std::string>>{"operator-a"}));
}

void RequireJsonNullReportedAsJsonb(::hyleon::pgwire::Session& session) {
  RecordingSink json_null;
  session.SimpleQuery("SELECT 'null'::jsonb", json_null);
  REQUIRE(json_null.ErrorSqlState().empty());
  REQUIRE((json_null.FirstTextValue() == "null"));
  REQUIRE((std::get<1>(json_null.FirstField()) == 3802));
}

void RequireNonArrayDocumentsRefused(::hyleon::pgwire::Session& session) {
  for (const char* const value : {"{}", "42", "null"}) {
    RecordingSink rejected;
    session.SimpleQuery(std::string("SELECT * FROM jsonb_array_elements('") + value + "'::jsonb)",
                        rejected);
    REQUIRE((rejected.ErrorSqlState() == "22023"));
  }
}

}

TEST_CASE("a nested block comment keeps a simple query whole", "[pgwire_session]") {
  CatalogDeployment const deployment;
  ::hyleon::pgwire::Session session(deployment.database,
                                    SessionOptionsFor("hyleon", "hyleon", "UTC"));
  RecordingSink started;
  REQUIRE(session.Start("hyleon_nested_comment_test", started));
  REQUIRE(SqlStateOf(session, "SELECT 1 /* /* x */ ; */ AS n").empty());
  REQUIRE((TextOf(session, "SELECT 1 /* /* x */ ; */ AS n") == "1"));
  REQUIRE((TextOf(session, "SELECT 2 /* a /* b */ c */ AS n") == "2"));
}

TEST_CASE("a session reads the original annotation JSON expression and reports JSONB on the wire",
          "[pgwire_session]") {
  CatalogDeployment deployment;
  {
    duckdb::Connection connection(*deployment.database);
    std::string error;
    REQUIRE(::hyleon::pgwire::InstallCatalogCompatibility(connection, "hyleon", error));
  }
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.annotation(anno_detail JSON)"));
  REQUIRE(Run(deployment, R"SQL(INSERT INTO hyleon.main.annotation VALUES
    ('{"timeSegment":{"segments":[{"createdBy":"operator-a","createdTime":"2026-11-16"}]}}'),
    (NULL))SQL"));
  ::hyleon::pgwire::Session session(deployment.database,
                                    SessionOptionsFor("hyleon", "hyleon", "Asia/Shanghai"));
  RecordingSink started;
  REQUIRE(session.Start("hyleon_json_test", started));

  RequireAnnotationExpressionRead(session);
  RequireJsonNullReportedAsJsonb(session);
  RequireNonArrayDocumentsRefused(session);
}

TEST_CASE("a session keeps an extended string whole across splitting and rewriting",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_string_test");
  auto& session = *session_owner;

  RecordingSink single;
  session.SimpleQuery("SELECT E'it\\'s; still one string' AS v", single);
  REQUIRE(single.ErrorSqlState().empty());
  REQUIRE((single.FirstTextValue() == "it's; still one string"));

  RecordingSink multi;
  session.SimpleQuery("SELECT E'a\\';--/*b' AS v; SELECT 2", multi);
  REQUIRE(multi.ErrorSqlState().empty());
  REQUIRE((multi.FirstColumnValues() == std::vector<std::optional<std::string>>{"a';--/*b", "2"}));

  const ::hyleon::pgwire::RewriteScope scope{"hyleon"};
  const std::string on_conflict = ::hyleon::pgwire::RewritePostgresSql(
      "INSERT INTO t (id, s) VALUES (1, E'a\\', returning b') ON CONFLICT (id) DO NOTHING", scope);
  REQUIRE((on_conflict.rfind("MERGE INTO", 0) == 0));
}

TEST_CASE("a merge rewrite quotes the column names it writes", "[pgwire_session]") {
  ::hyleon::pgwire::RewriteScope scope{"hyleon"};
  scope.table_columns = [](const std::string& target) {
    if (target == "spaced_target") {
      return std::vector<std::string>{"id", "order id"};
    }
    if (target == "reserved_target") {
      return std::vector<std::string>{"id", "select"};
    }
    return std::vector<std::string>{};
  };

  const std::string spaced = ::hyleon::pgwire::RewritePostgresSql(
      R"SQL(INSERT INTO spaced_target VALUES (1, 'x') ON CONFLICT (id) DO UPDATE SET "order id" = EXCLUDED."order id")SQL",
      scope);
  REQUIRE((
      spaced ==
      R"SQL(MERGE INTO spaced_target USING (VALUES (1, 'x')) AS hyleon_src ("id", "order id") ON (spaced_target."id" = hyleon_src."id") WHEN MATCHED THEN UPDATE SET "order id" = hyleon_src."order id" WHEN NOT MATCHED THEN INSERT ("id", "order id") VALUES (hyleon_src."id", hyleon_src."order id"))SQL"));

  const std::string reserved = ::hyleon::pgwire::RewritePostgresSql(
      "INSERT INTO reserved_target VALUES (1, 'x') ON CONFLICT (id) DO NOTHING", scope);
  REQUIRE((
      reserved ==
      R"SQL(MERGE INTO reserved_target USING (VALUES (1, 'x')) AS hyleon_src ("id", "select") ON (reserved_target."id" = hyleon_src."id") WHEN MATCHED THEN DO NOTHING WHEN NOT MATCHED THEN INSERT ("id", "select") VALUES (hyleon_src."id", hyleon_src."select"))SQL"));

  const std::string quoted_list = ::hyleon::pgwire::RewritePostgresSql(
      R"SQL(INSERT INTO t ("order id") VALUES ('x') ON CONFLICT ("order id") DO NOTHING)SQL",
      ::hyleon::pgwire::RewriteScope{"hyleon"});
  REQUIRE((
      quoted_list ==
      R"SQL(MERGE INTO t USING (VALUES ('x')) AS hyleon_src ("order id") ON (t."order id" = hyleon_src."order id") WHEN MATCHED THEN DO NOTHING WHEN NOT MATCHED THEN INSERT ("order id") VALUES (hyleon_src."order id"))SQL"));
}

TEST_CASE("a session runs an on conflict insert against a table with a quoted column",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_on_conflict_quoted_column_test");
  auto& session = *session_owner;

  RecordingSink created;
  session.SimpleQuery(R"SQL(CREATE TABLE quoted_columns (id INTEGER, "order id" VARCHAR))SQL",
                      created);
  REQUIRE(created.ErrorSqlState().empty());

  for (const char* const value : {"first", "second"}) {
    RecordingSink inserted;
    session.SimpleQuery(std::string("INSERT INTO quoted_columns VALUES (1, '") + value +
                            "') ON CONFLICT (id) DO UPDATE SET \"order id\" = "
                            "EXCLUDED.\"order id\"",
                        inserted);
    REQUIRE(inserted.ErrorSqlState().empty());
  }

  RecordingSink read;
  session.SimpleQuery(R"SQL(SELECT "order id" FROM quoted_columns)SQL", read);
  REQUIRE(read.ErrorSqlState().empty());
  REQUIRE((read.FirstColumnValues() == std::vector<std::optional<std::string>>{"second"}));
}

namespace {

int16_t WireInt16(const std::string& data, size_t offset) {
  REQUIRE((data.size() > offset + 1));
  return static_cast<int16_t>(::hyleon::pgwire::ReadBigEndianUInt16(data, offset));
}

std::vector<::hyleon::pgwire::FieldDescription> FieldDescriptions(size_t count) {
  std::vector<::hyleon::pgwire::FieldDescription> fields;
  fields.reserve(count);
  for (size_t i = 0; i < count; i++) {
    ::hyleon::pgwire::FieldDescription field;
    field.name = "c" + std::to_string(i);
    field.type_oid = 23;
    fields.push_back(std::move(field));
  }
  return fields;
}

std::vector<uint32_t> ParameterOids(size_t count) {
  std::vector<uint32_t> oids(count, 25);
  return oids;
}

void VerifyWireLengthCeiling(const char* what) {
  INFO(what);
  std::string error;
  REQUIRE(::hyleon::pgwire::CheckWireLength(0, what, error));
  REQUIRE(error.empty());
  REQUIRE(::hyleon::pgwire::CheckWireLength(::hyleon::pgwire::kMaxWireLength, what, error));
  REQUIRE(error.empty());
  REQUIRE_FALSE(
      ::hyleon::pgwire::CheckWireLength(::hyleon::pgwire::kMaxWireLength + 1, what, error));
  REQUIRE((error.find(what) != std::string::npos));
  REQUIRE((error.find(std::to_string(::hyleon::pgwire::kMaxWireLength + 1)) != std::string::npos));
  REQUIRE((error.find(std::to_string(::hyleon::pgwire::kMaxWireLength)) != std::string::npos));
  error.clear();
  REQUIRE(::hyleon::pgwire::CheckWireLength(::hyleon::pgwire::kMaxWireLength, what, error));
  REQUIRE(error.empty());
}

}

namespace {

struct WireCountCase {
  const char* name;
  std::optional<char> message_type;
  size_t count_offset;
  std::optional<std::pair<size_t, int16_t>> format_field;
  std::optional<size_t> message_size;
  void (*append)(::hyleon::pgwire::Buffer&, size_t);
};

::hyleon::pgwire::Buffer AcceptedWireCountHeader(const WireCountCase& item) {
  ::hyleon::pgwire::Buffer accepted;
  item.append(accepted, ::hyleon::pgwire::kMaxWireCount);
  if (item.message_type.has_value()) {
    REQUIRE((accepted.Data()[0] == *item.message_type));
  }
  if (item.format_field.has_value()) {
    REQUIRE((static_cast<int16_t>(accepted.Data()[item.format_field->first]) ==
             item.format_field->second));
  }
  REQUIRE((WireInt16(accepted.Data(), item.count_offset) == 32767));
  if (item.message_size.has_value()) {
    REQUIRE((accepted.Data().size() == *item.message_size));
  }
  return accepted;
}

void RequireRejectedWireCountHeader(const WireCountCase& item) {
  ::hyleon::pgwire::Buffer rejected;
  REQUIRE_THROWS_AS(item.append(rejected, ::hyleon::pgwire::kMaxWireCount + 1),
                    ::hyleon::pgwire::ProtocolError);
  REQUIRE(rejected.Data().empty());
}

}

TEST_CASE("wire headers stop at the wire count", "[pgwire_session]") {
  const std::vector<WireCountCase> cases = {
      {"row description", 'T', 5, std::nullopt, std::nullopt,
       [](::hyleon::pgwire::Buffer& out, size_t count) {
         ::hyleon::pgwire::AppendRowDescription(out, FieldDescriptions(count));
       }},
      {"parameter description", 't', 5, std::nullopt, std::nullopt,
       [](::hyleon::pgwire::Buffer& out, size_t count) {
         ::hyleon::pgwire::AppendParameterDescription(out, ParameterOids(count));
       }},
      {"data row header", 'D', 5, std::nullopt, std::nullopt,
       [](::hyleon::pgwire::Buffer& out, size_t count) {
         ::hyleon::pgwire::EndMessage(out, ::hyleon::pgwire::AppendDataRowHeader(out, count));
       }},
      {"copy in response", 'G', 6, std::pair<size_t, int16_t>{5, ::hyleon::pgwire::kFormatText},
       1 + 4 + 1 + 2 + 2 * ::hyleon::pgwire::kMaxWireCount,
       [](::hyleon::pgwire::Buffer& out, size_t count) {
         ::hyleon::pgwire::AppendCopyInResponse(out, ::hyleon::pgwire::CopyWireFormat::Text, count);
       }},
      {"copy out response", 'H', 6, std::pair<size_t, int16_t>{5, ::hyleon::pgwire::kFormatBinary},
       std::nullopt,
       [](::hyleon::pgwire::Buffer& out, size_t count) {
         ::hyleon::pgwire::AppendCopyOutResponse(out, ::hyleon::pgwire::CopyWireFormat::Binary,
                                                 count);
       }},
      {"copy binary row header", std::nullopt, 0, std::nullopt, 2,
       [](::hyleon::pgwire::Buffer& out, size_t count) {
         ::hyleon::pgwire::AppendCopyBinaryRowHeader(out.Data(), count);
       }},
  };

  for (const auto& item : cases) {
    INFO(item.name);
    AcceptedWireCountHeader(item);
    RequireRejectedWireCountHeader(item);
  }
}

namespace {

std::string RefusalMessage(const std::function<void()>& action) {
  try {
    action();
  } catch (const ::hyleon::pgwire::ProtocolError& error) {
    return error.what();
  }
  return {};
}

}

TEST_CASE("the buffer writes a count and a length up to the wire ceiling", "[pgwire_session]") {
  ::hyleon::pgwire::Buffer counts;
  counts.WriteInt16Count(::hyleon::pgwire::kMaxWireCount);
  REQUIRE((counts.Data().size() == 2));
  REQUIRE((WireInt16(counts.Data(), 0) == 32767));

  ::hyleon::pgwire::Buffer lengths;
  lengths.WriteInt32Length(::hyleon::pgwire::kMaxWireLength);
  REQUIRE((lengths.Data().size() == 4));
}

TEST_CASE("the buffer refuses a count past the wire ceiling", "[pgwire_session]") {
  ::hyleon::pgwire::Buffer refused;
  const std::string message =
      RefusalMessage([&refused] { refused.WriteInt16Count(::hyleon::pgwire::kMaxWireCount + 1); });
  INFO(message);
  REQUIRE_FALSE(message.empty());
  REQUIRE((message.find(std::to_string(::hyleon::pgwire::kMaxWireCount + 1)) != std::string::npos));
  REQUIRE((message.find(std::to_string(::hyleon::pgwire::kMaxWireCount)) != std::string::npos));
  REQUIRE((message.find("16-bit count") != std::string::npos));
  REQUIRE(refused.Data().empty());
}

TEST_CASE("the buffer refuses a length past the wire ceiling", "[pgwire_session]") {
  ::hyleon::pgwire::Buffer refused;
  const std::string message = RefusalMessage(
      [&refused] { refused.WriteInt32Length(::hyleon::pgwire::kMaxWireLength + 1); });
  INFO(message);
  REQUIRE_FALSE(message.empty());
  REQUIRE(
      (message.find(std::to_string(::hyleon::pgwire::kMaxWireLength + 1)) != std::string::npos));
  REQUIRE((message.find(std::to_string(::hyleon::pgwire::kMaxWireLength)) != std::string::npos));
  REQUIRE((message.find("field length") != std::string::npos));
  REQUIRE(refused.Data().empty());
}

TEST_CASE("wire limit helpers report the exact ceiling in their messages", "[pgwire_session]") {
  REQUIRE((::hyleon::pgwire::FitsWireCount(::hyleon::pgwire::kMaxWireCount)));
  REQUIRE_FALSE((::hyleon::pgwire::FitsWireCount(::hyleon::pgwire::kMaxWireCount + 1)));
  REQUIRE((::hyleon::pgwire::FitsWireLength(::hyleon::pgwire::kMaxWireLength)));
  REQUIRE_FALSE((::hyleon::pgwire::FitsWireLength(::hyleon::pgwire::kMaxWireLength + 1)));
  REQUIRE((::hyleon::pgwire::WireCountExceeded("COPY field count",
                                               ::hyleon::pgwire::kMaxWireCount + 1) ==
           "COPY field count is 32768, more than the 32767 the 16-bit count the wire protocol "
           "can carry"));
  REQUIRE(
      (::hyleon::pgwire::WireLengthExceeded("field length", ::hyleon::pgwire::kMaxWireLength + 1) ==
       "field length is 2147483648 bytes, more than the 2147483647 the 4-byte signed "
       "length prefix can carry"));
}

TEST_CASE("wire lengths stop at the four-byte length prefix", "[pgwire_session]") {
  REQUIRE((::hyleon::pgwire::kMaxWireLength ==
           static_cast<size_t>(std::numeric_limits<int32_t>::max())));

  const std::vector<const char*> cases = {
      "field length",
      "binary COPY field length",
      "array element length",
      "message length",
  };

  for (const char* const what : cases) {
    VerifyWireLengthCeiling(what);
  }

  std::string error;
  REQUIRE_FALSE(::hyleon::pgwire::CheckWireLength(
      static_cast<size_t>(std::numeric_limits<uint32_t>::max()) + 1, "message length", error));
}

namespace {

void RequireDataRowHeader(const std::string& data, size_t field_count) {
  REQUIRE((data[0] == 'D'));
  const auto message_length = static_cast<uint32_t>(data.size() - 1);
  REQUIRE((data[1] == static_cast<char>(::hyleon::common::ReadBigEndianU32(data, 1) >> 24U)));
  REQUIRE((static_cast<uint8_t>(data[4]) == (message_length & 0xFFU)));
  REQUIRE((WireInt16(data, 5) == static_cast<int16_t>(field_count)));
}

size_t RequireDataRowFields(const std::string& data, const std::vector<std::string_view>& fields) {
  size_t offset = 7;
  for (const std::string_view field : fields) {
    REQUIRE((WireInt16(data, offset) == 0));
    REQUIRE((static_cast<uint32_t>(WireInt16(data, offset + 2)) == field.size()));
    offset += 4;
    REQUIRE((data.compare(offset, field.size(), field) == 0));
    offset += field.size();
  }
  return offset;
}

}

TEST_CASE("a data row counts the fields it actually writes", "[pgwire_session]") {
  const std::string first = "first";
  const std::string second = "second";
  const std::vector<std::string_view> fields = {first, second, std::string_view()};

  ::hyleon::pgwire::Buffer out;
  std::string error;
  REQUIRE(::hyleon::pgwire::AppendRowTextFields(out, fields, error));
  REQUIRE(error.empty());

  const std::string& data = out.Data();
  REQUIRE((data.size() == 1 + 4 + 2 + (4 + first.size()) + (4 + second.size()) + 4));
  RequireDataRowHeader(data, fields.size());
  const size_t offset = RequireDataRowFields(data, fields);
  REQUIRE((offset == data.size()));
}

TEST_CASE("a row longer than the length prefix is refused before it is written",
          "[pgwire_session]") {
  const std::string oversized(static_cast<size_t>(std::numeric_limits<int32_t>::max()) + 1, 'x');

  ::hyleon::pgwire::Buffer single;
  std::string error;
  REQUIRE_FALSE(::hyleon::pgwire::AppendRowField(single, oversized, error));
  REQUIRE((error.find("field length") != std::string::npos));
  REQUIRE((single.Size() == 0));

  error.clear();
  const std::string small = "small";
  REQUIRE(::hyleon::pgwire::AppendRowField(single, small, error));
  REQUIRE(error.empty());
  REQUIRE((single.Size() == 4 + small.size()));

  ::hyleon::pgwire::Buffer rows;
  REQUIRE_FALSE(::hyleon::pgwire::AppendRowTextFields(rows, {small, oversized}, error));
  REQUIRE((error.find("field length") != std::string::npos));
  REQUIRE((rows.Size() == 0));
}

TEST_CASE("a row over the column count or the message length is refused", "[pgwire_session]") {
  ::hyleon::pgwire::Buffer out;
  std::string error;
  REQUIRE(::hyleon::pgwire::AppendRowTextFields(
      out, {std::string_view(), std::string_view(), std::string_view()}, error));
  REQUIRE((out.Size() == 1 + 4 + 2 + 3 * 4));

  ::hyleon::pgwire::Buffer over_count;
  const std::vector<std::string_view> too_many_columns(static_cast<size_t>(INT16_MAX) + 1);
  REQUIRE_THROWS_AS(::hyleon::pgwire::AppendRowTextFields(over_count, too_many_columns, error),
                    ::hyleon::pgwire::ProtocolError);
  REQUIRE((over_count.Size() == 0));
}

TEST_CASE("an oversized message is rewound to where it started", "[pgwire_session]") {
  ::hyleon::pgwire::Buffer out;
  const std::string prefix = "prefix";
  out.WriteRaw(prefix);
  const size_t message_start = ::hyleon::pgwire::BeginMessage(out, 'D');
  out.WriteRaw("body");
  const auto limit = static_cast<size_t>(std::numeric_limits<int32_t>::max());
  out.Data().resize(message_start + 4 + limit + 1, 'y');

  REQUIRE_THROWS_AS(::hyleon::pgwire::EndMessage(out, message_start),
                    ::hyleon::pgwire::ProtocolError);
  REQUIRE((out.Data() == prefix));

  out.Clear();
  out.WriteRaw(prefix);
  const size_t small_start = ::hyleon::pgwire::BeginMessage(out, 'D');
  out.WriteRaw("small");
  ::hyleon::pgwire::EndMessage(out, small_start);
  REQUIRE((out.Size() == prefix.size() + 1 + 4 + std::string("small").size()));
}

TEST_CASE("a COPY to stdout with more columns than the wire can carry is refused",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_wide_copy_test");
  auto& session = *session_owner;

  std::string sql = "COPY (SELECT ";
  sql.reserve((::hyleon::pgwire::kMaxWireCount + 1) * 14 + 32);
  for (size_t i = 0; i <= ::hyleon::pgwire::kMaxWireCount; i++) {
    if (i > 0) {
      sql += ", ";
    }
    sql += "1 AS c" + std::to_string(i);
  }
  sql += ") TO STDOUT";
  RecordingSink sink;
  REQUIRE((session.TryStartCopyOut(sql, sink) == ::hyleon::pgwire::Session::CopyOutcome::Failed));
  REQUIRE((sink.ErrorSqlState() == "54000"));
}

TEST_CASE("a binary COPY to stdout refuses a list nesting it cannot encode", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const std::vector<std::string> statements = {
      "COPY (SELECT [[1, 2], NULL] AS nested) TO STDOUT (FORMAT binary)",
      "COPY (SELECT [[1, 2], [3]] AS ragged) TO STDOUT (FORMAT binary)",
  };
  for (const auto& sql : statements) {
    INFO(sql);
    const auto session_owner = StartSessionFor(deployment, "hyleon_binary_copy_array_test");
    auto& session = *session_owner;
    RecordingSink sink;
    REQUIRE((session.TryStartCopyOut(sql, sink) == ::hyleon::pgwire::Session::CopyOutcome::Failed));
    REQUIRE((sink.ErrorSqlState() == "0A000"));
    REQUIRE((sink.ErrorMessage().find("cannot represent this array") != std::string::npos));
  }
}

namespace {

std::tuple<std::string, std::string> RunExtendedCopy(::hyleon::pgwire::Session& session,
                                                     const std::string& name,
                                                     const std::string& portal,
                                                     const std::string& sql) {
  RecordingSink sink;
  ::hyleon::pgwire::ParseMessage parse;
  parse.name = name;
  parse.sql = sql;
  session.Parse(parse, sink);
  REQUIRE(sink.ErrorSqlState().empty());

  ::hyleon::pgwire::BindMessage bind;
  bind.portal = portal;
  bind.statement = name;
  session.Bind(bind, sink);
  REQUIRE(sink.ErrorSqlState().empty());

  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = portal;
  session.Execute(execute, sink);
  session.Sync(sink);
  return std::make_tuple(sink.ErrorSqlState(), sink.CommandTag());
}

void RequireCopiedFile(const std::string& path) {
  std::ifstream exported_file(path, std::ios::binary | std::ios::ate);
  REQUIRE(exported_file.good());
  REQUIRE((exported_file.tellg() > 11));
}

}

TEST_CASE("an extended protocol COPY moves file data in both directions", "[pgwire_session]") {
  ::hyleon::testing::OwnTempDirectoryDeployment deployment("hyleon-session-copy-file");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.copy_file_source(id INTEGER, label VARCHAR)"));
  REQUIRE(
      Run(deployment, "INSERT INTO hyleon.main.copy_file_source VALUES (1,'alpha'),(2,'beta')"));
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.copy_file_target(id INTEGER, label VARCHAR)"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_copy_file_test");
  auto& session = *session_owner;

  const std::string path = "hyleon_extended_copy_file_test.bin";
  const auto exported =
      RunExtendedCopy(session, "copy_file_out", "copy_file_out_portal",
                      "COPY hyleon.main.copy_file_source TO '" + path + "' (FORMAT binary)");
  REQUIRE((std::get<0>(exported).empty()));
  REQUIRE((std::get<1>(exported) == "COPY 2"));
  RequireCopiedFile(path);

  const auto imported =
      RunExtendedCopy(session, "copy_file_in", "copy_file_in_portal",
                      "COPY hyleon.main.copy_file_target FROM '" + path + "' (FORMAT binary)");
  REQUIRE((std::get<0>(imported).empty()));
  REQUIRE((std::get<1>(imported) == "COPY 2"));

  duckdb::Connection connection(*deployment.database);
  const auto loaded = connection.Query("SELECT count(*) FROM hyleon.main.copy_file_target");
  REQUIRE((loaded != nullptr));
  REQUIRE((!loaded->HasError()));
  REQUIRE((loaded->Collection().GetValue(0, 0).GetValue<int64_t>() == 2));
  RemoveFile(path.c_str());
}

int64_t CountRows(const Deployment& deployment, const std::string& table) {
  duckdb::Connection connection(*deployment.database);
  auto counted = connection.Query("SELECT count(*) FROM " + table);
  REQUIRE((counted != nullptr));
  REQUIRE((!counted->HasError()));
  return counted->Collection().GetValue(0, 0).GetValue<int64_t>();
}

int64_t SessionCount(::hyleon::pgwire::Session& session, const std::string& table) {
  RecordingSink sink;
  session.SimpleQuery("SELECT count(*) FROM " + table, sink);
  REQUIRE(sink.ErrorSqlState().empty());
  return std::stoll(sink.FirstTextValue());
}

void RunCopyIn(::hyleon::pgwire::Session& session, const std::string& sql,
               const std::string& payload, RecordingSink& sink) {
  RecordingSink started;
  REQUIRE((session.TryStartCopyIn(sql, false, started) ==
           ::hyleon::pgwire::Session::CopyOutcome::Handled));
  REQUIRE(session.AppendCopyData(payload));
  session.FinishCopyIn(sink);
}

TEST_CASE("a binary COPY from stdin keeps no rows when a later record is corrupt",
          "[pgwire_session]") {
  ::hyleon::testing::OwnTempDirectoryDeployment deployment("hyleon-session-binary-corrupt");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.binary_copy_plain(a INTEGER, b VARCHAR)"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_binary_copy_plain_test");
  auto& session = *session_owner;

  RecordingSink finished;
  RunCopyIn(session, "COPY hyleon.main.binary_copy_plain FROM STDIN (FORMAT binary)",
            BinaryCopyRecords(300, 257), finished);
  REQUIRE((finished.ErrorSqlState() == "22P04"));
  REQUIRE((session.StatusByte() == 'I'));
  REQUIRE((SessionCount(session, "hyleon.main.binary_copy_plain") == 0));
  REQUIRE((CountRows(deployment, "hyleon.main.binary_copy_plain") == 0));
}

struct CopyTransactionSource {
  const char* name;
  bool from_file;
  const char* format;
  std::string payload;
};

void WriteCopyPayload(const std::string& path, const CopyTransactionSource& source) {
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  REQUIRE(file.good());
  file.write(source.payload.data(), static_cast<std::streamsize>(source.payload.size()));
  REQUIRE(file.good());
}

std::string CopyTransactionSql(const CopyTransactionSource& source, const std::string& path) {
  std::string sql = "COPY hyleon.main.copy_transaction FROM ";
  if (source.from_file) {
    sql += "'";
    sql += path;
    sql += "'";
  } else {
    sql += "STDIN";
  }
  sql += " (FORMAT ";
  sql += source.format;
  sql += ")";
  return sql;
}

void RequireFailedCopyLeavesTransactionFailed(::hyleon::pgwire::Session& session,
                                              const CopyTransactionSource& source,
                                              const std::string& sql) {
  RecordingSink finished;
  if (source.from_file) {
    session.SimpleQuery(sql, finished);
  } else {
    RunCopyIn(session, sql, source.payload, finished);
  }
  REQUIRE((finished.ErrorSqlState() == "22P04"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  RecordingSink rejected;
  session.SimpleQuery("SELECT 1", rejected);
  REQUIRE((rejected.ErrorSqlState() == "25P02"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));
}

void RequireRollbackClearsFailedTransaction(::hyleon::pgwire::Session& session,
                                            const Deployment& deployment) {
  RecordingSink rolled_back;
  session.SimpleQuery("ROLLBACK", rolled_back);
  REQUIRE(rolled_back.ErrorSqlState().empty());
  REQUIRE((rolled_back.CommandTag() == "ROLLBACK"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  REQUIRE((CountRows(deployment, "hyleon.main.copy_transaction") == 0));
}

void RequireCommittedRowAfterRollback(::hyleon::pgwire::Session& session,
                                      const Deployment& deployment) {
  RecordingSink after_rollback;
  session.SimpleQuery("BEGIN", after_rollback);
  session.SimpleQuery("INSERT INTO hyleon.main.copy_transaction VALUES (1, 'kept')",
                      after_rollback);
  session.SimpleQuery("COMMIT", after_rollback);
  REQUIRE(after_rollback.ErrorSqlState().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  REQUIRE((CountRows(deployment, "hyleon.main.copy_transaction") == 1));
}

void RunFailedCopyTransaction(const CopyTransactionSource& source, const std::string& path) {
  ::hyleon::testing::OwnTempDirectoryDeployment deployment("hyleon-session-copy-transaction");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.copy_transaction(a INTEGER, b VARCHAR)"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_copy_transaction_test");
  auto& session = *session_owner;

  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

  if (source.from_file) {
    WriteCopyPayload(path, source);
  }
  RequireFailedCopyLeavesTransactionFailed(session, source, CopyTransactionSql(source, path));
  RequireRollbackClearsFailedTransaction(session, deployment);
  RequireCommittedRowAfterRollback(session, deployment);

  if (source.from_file) {
    RemoveFile(path.c_str());
  }
}

TEST_CASE("a COPY inside a transaction leaves the transaction failed", "[pgwire_session]") {
  const std::string path = "hyleon_copy_transaction_failed.bin";
  const std::vector<CopyTransactionSource> sources = {
      {"binary stdin", false, "binary", BinaryCopyRecords(300, 257)},
      {"text stdin", false, "text", "1\trow1\n2\n"},
      {"binary file", true, "binary", BinaryCopyRecords(300, 257)},
  };

  for (const auto& source : sources) {
    INFO(source.name);
    RunFailedCopyTransaction(source, path);
  }
}

TEST_CASE("a transaction end statement with no transaction only warns", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_transaction_end_idle_test");
  auto& session = *session_owner;

  const std::vector<std::pair<std::string, std::string>> cases = {
      {"COMMIT", "COMMIT"}, {"END", "COMMIT"}, {"ROLLBACK", "ROLLBACK"}, {"ABORT", "ROLLBACK"}};
  for (const auto& [sql, tag] : cases) {
    RecordingSink sink;
    session.SimpleQuery(sql, sink);
    REQUIRE(sink.ErrorSqlState().empty());
    REQUIRE((sink.NoticeCount() == 1));
    REQUIRE((sink.NoticeSqlState() == "25P01"));
    REQUIRE((sink.NoticeMessage() == "there is no transaction in progress"));
    REQUIRE((sink.CommandTag() == tag));
    REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  }
}

namespace {

void VerifyNestedBeginNotices(::hyleon::pgwire::Session& session) {
  for (const std::string sql : {"BEGIN", "START TRANSACTION"}) {
    RecordingSink sink;
    session.SimpleQuery(sql, sink);
    REQUIRE(sink.ErrorSqlState().empty());
    REQUIRE((sink.NoticeCount() == 1));
    REQUIRE((sink.NoticeSqlState() == "25001"));
    REQUIRE((sink.NoticeMessage() == "there is already a transaction in progress"));
    REQUIRE((sink.CommandTag() == "BEGIN"));
    REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));
  }
}

void VerifyNestedBeginStaysOpen(::hyleon::pgwire::Session& session) {
  RecordingSink selected;
  session.SimpleQuery("SELECT 1", selected);
  REQUIRE(selected.ErrorSqlState().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));
}

void VerifyNestedBeginCommit(::hyleon::pgwire::Session& session) {
  RecordingSink committed;
  session.SimpleQuery("COMMIT", committed);
  REQUIRE(committed.ErrorSqlState().empty());
  REQUIRE((committed.CommandTag() == "COMMIT"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

}

TEST_CASE("starting a transaction inside a transaction only warns", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_transaction_begin_nested_test");
  auto& session = *session_owner;

  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());
  REQUIRE((begun.NoticeCount() == 0));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

  VerifyNestedBeginNotices(session);
  VerifyNestedBeginStaysOpen(session);
  VerifyNestedBeginCommit(session);
}

TEST_CASE("an idle transaction end with trailing words is a syntax error", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_transaction_words_idle_test");
  auto& session = *session_owner;

  for (const char* const sql : {"COMMIT garbage", "END WORK garbage", "ROLLBACK garbage",
                                "ABORT TRANSACTION garbage", "START TRANSACTION garbage"}) {
    INFO(sql);
    RecordingSink sink;
    session.SimpleQuery(sql, sink);
    REQUIRE((sink.ErrorSqlState() == "42601"));
    REQUIRE((sink.NoticeCount() == 0));
    REQUIRE(sink.CommandTag().empty());
    REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  }
}

TEST_CASE("a transaction end with WORK or TRANSACTION still warns when idle", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_transaction_words_scope_test");
  auto& session = *session_owner;

  for (const char* const sql :
       {"COMMIT WORK", "END TRANSACTION", "ROLLBACK WORK", "ABORT TRANSACTION"}) {
    INFO(sql);
    RecordingSink sink;
    session.SimpleQuery(sql, sink);
    REQUIRE(sink.ErrorSqlState().empty());
    REQUIRE((sink.NoticeCount() == 1));
    REQUIRE((sink.NoticeSqlState() == "25P01"));
  }
}

TEST_CASE("a nested begin with trailing words is a syntax error", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_transaction_words_nested_test");
  auto& session = *session_owner;

  for (const char* const sql :
       {"BEGIN garbage", "BEGIN WORK garbage", "START TRANSACTION garbage"}) {
    INFO(sql);
    RecordingSink begun;
    session.SimpleQuery("BEGIN", begun);
    REQUIRE(begun.ErrorSqlState().empty());
    RecordingSink sink;
    session.SimpleQuery(sql, sink);
    REQUIRE((sink.ErrorSqlState() == "42601"));
    REQUIRE((sink.NoticeCount() == 0));
    REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));
    RecordingSink rolled_back;
    session.SimpleQuery("ROLLBACK", rolled_back);
    REQUIRE(rolled_back.ErrorSqlState().empty());
  }
}

TEST_CASE("committing a failed transaction reports a rollback", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_transaction_failed_commit_test");
  auto& session = *session_owner;

  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());

  RecordingSink failed;
  session.SimpleQuery("SELECT * FROM hyleon.main.no_such_table", failed);
  REQUIRE((failed.ErrorSqlState() == "42P01"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  RecordingSink restarted;
  session.SimpleQuery("BEGIN", restarted);
  REQUIRE(restarted.ErrorSqlState().empty());
  REQUIRE((restarted.NoticeCount() == 1));
  REQUIRE((restarted.NoticeSqlState() == "25001"));
  REQUIRE((restarted.NoticeMessage() == "there is already a transaction in progress"));
  REQUIRE((restarted.CommandTag() == "BEGIN"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  RecordingSink committed;
  session.SimpleQuery("COMMIT", committed);
  REQUIRE(committed.ErrorSqlState().empty());
  REQUIRE((committed.NoticeCount() == 0));
  REQUIRE((committed.CommandTag() == "ROLLBACK"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

TEST_CASE("a binary COPY from stdin commits every batch when no record fails", "[pgwire_session]") {
  ::hyleon::testing::OwnTempDirectoryDeployment deployment("hyleon-session-binary-batches");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.binary_copy_batches(a INTEGER, b VARCHAR)"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_binary_copy_batches_test");
  auto& session = *session_owner;

  RecordingSink finished;
  RunCopyIn(session, "COPY hyleon.main.binary_copy_batches FROM STDIN (FORMAT binary)",
            BinaryCopyRecords(300, 0), finished);
  REQUIRE(finished.ErrorSqlState().empty());
  REQUIRE((finished.CommandTag() == "COPY 300"));
  REQUIRE((session.StatusByte() == 'I'));
  REQUIRE((CountRows(deployment, "hyleon.main.binary_copy_batches") == 300));
}

TEST_CASE("a statement with more parameters than the wire can carry is refused",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_wire_count_test");
  auto& session = *session_owner;

  const auto parameter_sql = [](size_t count) {
    std::string sql = "SELECT ";
    sql.reserve(count * 9 + 16);
    for (size_t i = 0; i < count; i++) {
      if (i > 0) {
        sql += ", ";
      }
      sql += "$" + std::to_string(i + 1);
    }
    return sql;
  };
  const auto parse = [&](const std::string& name, const std::string& sql) {
    ::hyleon::pgwire::ParseMessage message;
    message.name = name;
    message.sql = sql;
    RecordingSink sink;
    session.Parse(message, sink);
    return sink.ErrorSqlState();
  };
  REQUIRE(parse("within", parameter_sql(::hyleon::pgwire::kMaxWireCount)).empty());
  REQUIRE((parse("past", parameter_sql(::hyleon::pgwire::kMaxWireCount + 1)) == "54000"));
}

TEST_CASE("a result set with more columns than the wire can carry is refused", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_wide_result_test");
  auto& session = *session_owner;

  std::string sql = "SELECT ";
  sql.reserve((::hyleon::pgwire::kMaxWireCount + 1) * 14 + 16);
  for (size_t i = 0; i <= ::hyleon::pgwire::kMaxWireCount; i++) {
    if (i > 0) {
      sql += ", ";
    }
    sql += "1 AS c" + std::to_string(i);
  }
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  REQUIRE((sink.ErrorSqlState() == "54000"));
}

TEST_CASE("the wire count ceiling reads the same in the parse and the copy paths",
          "[pgwire_session]") {
  REQUIRE(
      (::hyleon::pgwire::WireCountExceeded("COPY field count", ::hyleon::pgwire::kMaxWireCount + 1)
           .find(std::to_string(::hyleon::pgwire::kMaxWireCount)) != std::string::npos));

  ::hyleon::pgwire::Buffer refused;
  const std::string message = RefusalMessage([&refused] {
    ::hyleon::pgwire::AppendCopyBinaryRowHeader(refused.Data(),
                                                ::hyleon::pgwire::kMaxWireCount + 1);
  });
  INFO(message);
  REQUIRE_FALSE(message.empty());
  REQUIRE((message.find("binary COPY row field count") != std::string::npos));
  REQUIRE((message.find(std::to_string(::hyleon::pgwire::kMaxWireCount)) != std::string::npos));
  REQUIRE(refused.Data().empty());

  ::hyleon::pgwire::Buffer accepted;
  ::hyleon::pgwire::AppendCopyBinaryRowHeader(accepted.Data(), ::hyleon::pgwire::kMaxWireCount);
  REQUIRE((accepted.Data().size() == 2));
  REQUIRE((WireInt16(accepted.Data(), 0) == 32767));
}

TEST_CASE("the session and the protocol layer report a wide COPY source the same way",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_wide_copy_test");
  auto& session = *session_owner;

  std::string sql = "COPY (SELECT ";
  sql.reserve((::hyleon::pgwire::kMaxWireCount + 1) * 14 + 64);
  for (size_t i = 0; i <= ::hyleon::pgwire::kMaxWireCount; i++) {
    if (i > 0) {
      sql += ", ";
    }
    sql += "1 AS c" + std::to_string(i);
  }
  sql += ") TO STDOUT (FORMAT binary)";

  REQUIRE(
      (::hyleon::pgwire::WireCountExceeded("COPY field count", ::hyleon::pgwire::kMaxWireCount + 1)
           .find(std::to_string(::hyleon::pgwire::kMaxWireCount)) != std::string::npos));

  RecordingSink sink;
  REQUIRE((session.TryStartCopyOut(sql, sink) == ::hyleon::pgwire::Session::CopyOutcome::Failed));
  REQUIRE((sink.ErrorSqlState() == "54000"));
}

namespace {

void RequireStatementsToTheLimitAccepted(::hyleon::pgwire::Session& session) {
  const auto parse_unnamed = [&session](const std::string& sql) {
    ::hyleon::pgwire::ParseMessage message;
    message.sql = sql;
    RecordingSink sink;
    session.Parse(message, sink);
    return std::make_pair(sink.ErrorSqlState(), sink.ErrorMessage());
  };
  const auto parse = [&session](const std::string& name) {
    ::hyleon::pgwire::ParseMessage message;
    message.name = name;
    message.sql = "SELECT 1";
    RecordingSink sink;
    session.Parse(message, sink);
    return std::make_pair(sink.ErrorSqlState(), sink.ErrorMessage());
  };
  REQUIRE(parse_unnamed("SELECT 1 AS n").first.empty());
  for (size_t i = 0; i < ::hyleon::pgwire::kMaxPreparedStatements - 1; i++) {
    const auto [sqlstate, message] = parse("statement_" + std::to_string(i));
    REQUIRE(sqlstate.empty());
    REQUIRE(message.empty());
  }
  REQUIRE(parse_unnamed("SELECT 2 AS n").first.empty());
}

void RequireParsePastTheLimitRefused(::hyleon::pgwire::Session& session) {
  ::hyleon::pgwire::ParseMessage message;
  message.name = "statement_past_limit";
  message.sql = "SELECT 1";
  RecordingSink sink;
  session.Parse(message, sink);
  const std::pair<std::string, std::string> rejected(sink.ErrorSqlState(), sink.ErrorMessage());
  REQUIRE((rejected.first == "54000"));
  REQUIRE((rejected.second.find(std::to_string(::hyleon::pgwire::kMaxPreparedStatements)) !=
           std::string::npos));
  RecordingSink synced;
  session.Sync(synced);
}

void RequireClosedStatementSlotReused(const Deployment& deployment,
                                      ::hyleon::pgwire::Session& session) {
  ::hyleon::pgwire::CloseMessage close;
  close.target = 'S';
  close.name = "statement_0";
  RecordingSink closed;
  session.CloseObject(close, closed);
  REQUIRE((closed.MessageCount('3') == 1));

  ::hyleon::pgwire::ParseMessage reused;
  reused.name = "statement_reuses_slot";
  reused.sql = "SELECT 1";
  RecordingSink reused_sink;
  session.Parse(reused, reused_sink);
  REQUIRE(reused_sink.ErrorSqlState().empty());

  const auto other_owner = StartSessionFor(deployment, "hyleon_statement_limit_other");
  ::hyleon::pgwire::ParseMessage other_message;
  other_message.name = "statement_0";
  other_message.sql = "SELECT 1";
  RecordingSink other_sink;
  other_owner->Parse(other_message, other_sink);
  REQUIRE(other_sink.ErrorSqlState().empty());
}

}

TEST_CASE("a session refuses a parse past the prepared statement limit", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_statement_limit_test");
  auto& session = *session_owner;

  RequireStatementsToTheLimitAccepted(session);
  RequireParsePastTheLimitRefused(session);
  RequireClosedStatementSlotReused(deployment, session);
}

namespace {

std::string PreparePortalStatement(::hyleon::pgwire::Session& target) {
  ::hyleon::pgwire::ParseMessage message;
  message.name = "portal_limit_statement";
  message.sql = "SELECT $1::INTEGER AS n";
  RecordingSink sink;
  target.Parse(message, sink);
  return sink.ErrorSqlState();
}

std::pair<std::string, std::string> BindPortal(::hyleon::pgwire::Session& target,
                                               const std::string& portal) {
  ::hyleon::pgwire::BindMessage message;
  message.portal = portal;
  message.statement = "portal_limit_statement";
  ::hyleon::pgwire::ParamValue value;
  value.data = "1";
  message.params = {value};
  RecordingSink sink;
  target.Bind(message, sink);
  return std::make_pair(sink.ErrorSqlState(), sink.ErrorMessage());
}

void RequirePortalsToTheLimitAccepted(::hyleon::pgwire::Session& session) {
  REQUIRE(PreparePortalStatement(session).empty());
  REQUIRE(BindPortal(session, "").first.empty());
  for (size_t i = 0; i < ::hyleon::pgwire::kMaxPortals - 1; i++) {
    REQUIRE(BindPortal(session, "portal_" + std::to_string(i)).first.empty());
  }
  REQUIRE(BindPortal(session, "").first.empty());
}

void RequireBindPastTheLimitRefused(::hyleon::pgwire::Session& session) {
  const auto [rejected_sqlstate, rejected_message] = BindPortal(session, "portal_past_limit");
  REQUIRE((rejected_sqlstate == "54000"));
  REQUIRE(
      (rejected_message.find(std::to_string(::hyleon::pgwire::kMaxPortals)) != std::string::npos));
}

void RequireClosedPortalSlotReused(const Deployment& deployment,
                                   ::hyleon::pgwire::Session& session) {
  ::hyleon::pgwire::CloseMessage close;
  close.target = 'P';
  close.name = "portal_0";
  RecordingSink closed;
  session.CloseObject(close, closed);
  REQUIRE((closed.MessageCount('3') == 1));
  REQUIRE(BindPortal(session, "portal_reuses_slot").first.empty());

  const auto other_owner = StartSessionFor(deployment, "hyleon_portal_limit_other");
  REQUIRE(PreparePortalStatement(*other_owner).empty());
  REQUIRE(BindPortal(*other_owner, "portal_1").first.empty());
}

}

TEST_CASE("a session refuses a bind past the portal limit", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_portal_limit_test");
  auto& session = *session_owner;

  RequirePortalsToTheLimitAccepted(session);
  RequireBindPastTheLimitRefused(session);
  RequireClosedPortalSlotReused(deployment, session);
}

namespace {

::hyleon::pgwire::ParseMessage BindFormatStatement() {
  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "bind_format_statement";
  parse.sql = "SELECT 1 AS n";
  return parse;
}

void RequireUnsupportedFormatRefused(const ::hyleon::pgwire::ParseMessage& parse,
                                     ::hyleon::pgwire::Session& session) {
  ::hyleon::pgwire::BindMessage rejected;
  rejected.statement = parse.name;
  rejected.portal = "bind_format_rejected";
  rejected.result_formats = {5};
  RecordingSink rejected_sink;
  session.Bind(rejected, rejected_sink);
  REQUIRE((rejected_sink.ErrorSqlState() == "22023"));
  REQUIRE((rejected_sink.MessageCount('2') == 0));

  ::hyleon::pgwire::DescribeMessage rejected_describe;
  rejected_describe.target = 'P';
  rejected_describe.name = rejected.portal;
  RecordingSink rejected_described;
  session.Describe(rejected_describe, rejected_described);
  REQUIRE((rejected_described.ErrorSqlState() == "34000"));
  REQUIRE((rejected_described.MessageCount('T') == 0));

  RecordingSink recovered;
  session.Sync(recovered);
  REQUIRE(recovered.ErrorSqlState().empty());
  REQUIRE((recovered.MessageCount('Z') == 1));
}

void RequireFormatRoundTrip(const ::hyleon::pgwire::ParseMessage& parse,
                            ::hyleon::pgwire::Session& session, int16_t format,
                            const std::string& portal,
                            const std::vector<std::optional<std::string>>& expected) {
  ::hyleon::pgwire::BindMessage bind;
  bind.statement = parse.name;
  bind.portal = portal;
  bind.result_formats = {format};
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());
  REQUIRE((bound.MessageCount('2') == 1));

  ::hyleon::pgwire::DescribeMessage describe;
  describe.target = 'P';
  describe.name = bind.portal;
  RecordingSink described;
  session.Describe(describe, described);
  REQUIRE(described.ErrorSqlState().empty());
  if (format == ::hyleon::pgwire::kFormatText) {
    REQUIRE((std::get<0>(described.FirstField()) == "n"));
  }
  REQUIRE((described.FirstFieldFormat() == format));

  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;
  RecordingSink rows;
  session.Execute(execute, rows);
  session.Sync(rows);
  REQUIRE(rows.ErrorSqlState().empty());
  REQUIRE((rows.FirstColumnValues() == expected));
}

}

TEST_CASE("a session rejects a result format code outside text and binary at bind time",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_bind_format_test");
  auto& session = *session_owner;

  const auto parse = BindFormatStatement();
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  REQUIRE((parsed.MessageCount('1') == 1));

  RequireUnsupportedFormatRefused(parse, session);
  RequireFormatRoundTrip(parse, session, ::hyleon::pgwire::kFormatText, "bind_format_text",
                         std::vector<std::optional<std::string>>{"1"});
  RequireFormatRoundTrip(
      parse, session, ::hyleon::pgwire::kFormatBinary, "bind_format_binary",
      std::vector<std::optional<std::string>>{std::string("\x00\x00\x00\x01", 4)});
}

TEST_CASE("a session sends a negative infinity date and timestamp in binary as the sentinel",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_bind_negative_infinity_test");
  auto& session = *session_owner;

  std::string min_int32_bytes;
  ::hyleon::pgwire::AppendBigEndian32(min_int32_bytes, 0x80000000U);
  std::string min_int64_bytes;
  ::hyleon::pgwire::AppendBigEndian64(min_int64_bytes, 0x8000000000000000ULL);
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"SELECT DATE '-infinity' AS n", min_int32_bytes},
      {"SELECT TIMESTAMP '-infinity' AS n", min_int64_bytes},
      {"SELECT TIMESTAMPTZ '-infinity' AS n", min_int64_bytes},
  };
  for (size_t index = 0; index < cases.size(); index++) {
    INFO(cases[index].first);
    ::hyleon::pgwire::ParseMessage parse;
    parse.name = "negative_infinity_statement_" + std::to_string(index);
    parse.sql = cases[index].first;
    RecordingSink parsed;
    session.Parse(parse, parsed);
    REQUIRE(parsed.ErrorSqlState().empty());
    RequireFormatRoundTrip(parse, session, ::hyleon::pgwire::kFormatBinary,
                           "negative_infinity_" + std::to_string(index),
                           std::vector<std::optional<std::string>>{cases[index].second});
  }
}

TEST_CASE("a session sends a nanosecond timestamptz value in binary at its microsecond offset",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_bind_timestamptz_ns_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "timestamptz_ns_statement";
  parse.sql = "SELECT '2025-01-02 12:34:56.123456789+01'::TIMESTAMPTZ_NS AS n";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  constexpr int64_t kMicrosSincePostgresEpoch = 789132896123457LL;
  std::string expected;
  ::hyleon::pgwire::AppendBigEndian64(expected, static_cast<uint64_t>(kMicrosSincePostgresEpoch));
  RequireFormatRoundTrip(parse, session, ::hyleon::pgwire::kFormatBinary, "timestamptz_ns",
                         std::vector<std::optional<std::string>>{expected});
}

TEST_CASE("a session refuses a parameter format code outside text and binary even for a NULL",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_bind_param_format_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "bind_param_format_statement";
  parse.sql = "SELECT $1::INTEGER AS n";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  REQUIRE((parsed.MessageCount('1') == 1));

  ::hyleon::pgwire::BindMessage bind;
  bind.statement = parse.name;
  bind.portal = "bind_param_format_refused";
  bind.param_formats = {5};
  ::hyleon::pgwire::ParamValue null_parameter;
  null_parameter.is_null = true;
  null_parameter.format = 5;
  bind.params = {null_parameter};
  RecordingSink refused;
  session.Bind(bind, refused);
  REQUIRE((refused.ErrorSqlState() == "22023"));
  REQUIRE((refused.ErrorMessage() == "unsupported format code: 5"));
  REQUIRE((refused.MessageCount('2') == 0));

  ::hyleon::pgwire::DescribeMessage describe;
  describe.target = 'P';
  describe.name = bind.portal;
  RecordingSink described;
  session.Describe(describe, described);
  REQUIRE((described.ErrorSqlState() == "34000"));

  RecordingSink recovered;
  session.Sync(recovered);
  REQUIRE(recovered.ErrorSqlState().empty());

  ::hyleon::pgwire::ParseMessage constant;
  constant.name = "bind_param_format_constant";
  constant.sql = "SELECT 1 AS n";
  RecordingSink constant_parsed;
  session.Parse(constant, constant_parsed);
  REQUIRE(constant_parsed.ErrorSqlState().empty());
  ::hyleon::pgwire::BindMessage constant_bind;
  constant_bind.statement = constant.name;
  constant_bind.portal = "bind_param_format_constant_refused";
  constant_bind.param_formats = {5};
  RecordingSink constant_refused;
  session.Bind(constant_bind, constant_refused);
  REQUIRE((constant_refused.ErrorSqlState() == "22023"));
  REQUIRE((constant_refused.ErrorMessage() == "unsupported format code: 5"));
  REQUIRE((constant_refused.MessageCount('2') == 0));
  RecordingSink constant_recovered;
  session.Sync(constant_recovered);
  REQUIRE(constant_recovered.ErrorSqlState().empty());

  ::hyleon::pgwire::BindMessage accepted;
  accepted.statement = parse.name;
  accepted.portal = "bind_param_format_accepted";
  accepted.param_formats = {::hyleon::pgwire::kFormatBinary};
  ::hyleon::pgwire::ParamValue value;
  value.format = ::hyleon::pgwire::kFormatBinary;
  value.data = std::string("\x00\x00\x00\x01", 4);
  accepted.params = {value};
  RecordingSink bound;
  session.Bind(accepted, bound);
  REQUIRE(bound.ErrorSqlState().empty());
  REQUIRE((bound.MessageCount('2') == 1));

  ::hyleon::pgwire::ParseMessage interval;
  interval.name = "bind_param_format_interval";
  interval.sql = "SELECT $1::INTERVAL AS n";
  RecordingSink interval_parsed;
  session.Parse(interval, interval_parsed);
  REQUIRE(interval_parsed.ErrorSqlState().empty());
  ::hyleon::pgwire::BindMessage interval_bind;
  interval_bind.statement = interval.name;
  interval_bind.portal = "bind_param_format_interval_refused";
  interval_bind.param_formats = {::hyleon::pgwire::kFormatBinary};
  ::hyleon::pgwire::ParamValue interval_null;
  interval_null.is_null = true;
  interval_null.format = ::hyleon::pgwire::kFormatBinary;
  interval_bind.params = {interval_null};
  RecordingSink interval_refused;
  session.Bind(interval_bind, interval_refused);
  REQUIRE((interval_refused.ErrorSqlState() == "42883"));
  REQUIRE(
      (interval_refused.ErrorMessage() == "no binary input function available for type interval"));
  REQUIRE((interval_refused.MessageCount('2') == 0));
}

TEST_CASE("a row description refuses a format code outside text and binary", "[pgwire_session]") {
  std::vector<::hyleon::pgwire::FieldDescription> fields(1);
  fields[0].name = "n";
  fields[0].format = 7;

  ::hyleon::pgwire::Buffer rejected;
  REQUIRE_THROWS_AS(::hyleon::pgwire::AppendRowDescription(rejected, fields),
                    ::hyleon::pgwire::ProtocolError);
  REQUIRE((rejected.Size() == 0));

  fields[0].format = ::hyleon::pgwire::kFormatBinary;
  ::hyleon::pgwire::Buffer accepted;
  ::hyleon::pgwire::AppendRowDescription(accepted, fields);
  REQUIRE((accepted.Size() > 0));
}

TEST_CASE("a session keeps the setting its engine refused", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  RecordingSink applied;
  session.SimpleQuery("SET TIME ZONE 'Asia/Shanghai'", applied);
  REQUIRE(applied.ErrorSqlState().empty());

  RecordingSink refused;
  session.SimpleQuery("SET TIME ZONE 'Not/AZone'", refused);
  REQUIRE((refused.ErrorSqlState() == "22023"));

  RecordingSink shown;
  session.SimpleQuery("SHOW timezone", shown);
  REQUIRE(shown.ErrorSqlState().empty());
  REQUIRE((shown.FirstTextValue() == "Asia/Shanghai"));
}

TEST_CASE("a session discards its state outside a transaction", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  RecordingSink applied;
  session.SimpleQuery("SET TIME ZONE 'Asia/Shanghai'", applied);
  REQUIRE(applied.ErrorSqlState().empty());

  RecordingSink discarded;
  session.SimpleQuery("DISCARD ALL", discarded);
  REQUIRE(discarded.ErrorSqlState().empty());

  RecordingSink shown;
  session.SimpleQuery("SHOW timezone", shown);
  REQUIRE(shown.ErrorSqlState().empty());
  REQUIRE((shown.FirstTextValue() == "UTC"));
}

TEST_CASE("a session refuses DISCARD ALL inside a transaction", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_discard_transaction_test");
  auto& session = *session_owner;

  RecordingSink created;
  session.SimpleQuery("CREATE TABLE discard_rows (id INTEGER)", created);
  REQUIRE(created.ErrorSqlState().empty());
  RecordingSink inserted;
  session.SimpleQuery("INSERT INTO discard_rows VALUES (1)", inserted);
  REQUIRE(inserted.ErrorSqlState().empty());

  RecordingSink begin;
  session.SimpleQuery("BEGIN", begin);
  REQUIRE(begin.ErrorSqlState().empty());
  RecordingSink pending;
  session.SimpleQuery("INSERT INTO discard_rows VALUES (2)", pending);
  REQUIRE(pending.ErrorSqlState().empty());

  RecordingSink discarded;
  session.SimpleQuery("DISCARD ALL", discarded);
  REQUIRE((discarded.ErrorSqlState() == "25001"));
  REQUIRE(discarded.CommandTag().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  RecordingSink after_refusal;
  session.SimpleQuery("SELECT 1", after_refusal);
  REQUIRE((after_refusal.ErrorSqlState() == "25P02"));

  RecordingSink rolled_back;
  session.SimpleQuery("ROLLBACK", rolled_back);
  REQUIRE(rolled_back.ErrorSqlState().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));

  RecordingSink counted;
  session.SimpleQuery("SELECT count(*) FROM discard_rows", counted);
  REQUIRE(counted.ErrorSqlState().empty());
  REQUIRE((counted.FirstColumnValues() == std::vector<std::optional<std::string>>{"1"}));
}

TEST_CASE("a refused DISCARD ALL leaves no derived session state behind", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_discard_state_test");
  auto& session = *session_owner;

  RecordingSink begin;
  session.SimpleQuery("BEGIN", begin);
  REQUIRE(begin.ErrorSqlState().empty());
  RecordingSink declared;
  session.SimpleQuery("CREATE DOMAIN discard_domain AS integer", declared);
  REQUIRE(declared.ErrorSqlState().empty());
  RecordingSink created;
  session.SimpleQuery("CREATE TEMP TABLE discard_staging (id INTEGER) ON COMMIT DELETE ROWS",
                      created);
  REQUIRE(created.ErrorSqlState().empty());
  RecordingSink checked;
  session.SimpleQuery("CREATE TABLE discard_domain_check (id discard_domain)", checked);
  REQUIRE(checked.ErrorSqlState().empty());

  RecordingSink discarded;
  session.SimpleQuery("DISCARD ALL", discarded);
  REQUIRE((discarded.ErrorSqlState() == "25001"));

  RecordingSink rolled_back;
  session.SimpleQuery("ROLLBACK", rolled_back);
  REQUIRE(rolled_back.ErrorSqlState().empty());
  REQUIRE((rolled_back.MessageCount('N') == 0));

  RecordingSink probed;
  session.SimpleQuery("CREATE TABLE discard_domain_probe (id discard_domain)", probed);
  REQUIRE((probed.ErrorSqlState() == "42P01"));

  RecordingSink quiet;
  session.SimpleQuery("SELECT 1", quiet);
  REQUIRE(quiet.ErrorSqlState().empty());
  REQUIRE((quiet.MessageCount('N') == 0));
}

TEST_CASE("a rewritten setting statement keeps the scope it was written with", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE SCHEMA IF NOT EXISTS hyleon.scratch"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  RecordingSink initial;
  session.SimpleQuery("SHOW search_path", initial);
  const std::string search_path_before = initial.FirstTextValue();

  RecordingSink inside;
  session.SimpleQuery("BEGIN", inside);
  session.SimpleQuery("SET LOCAL search_path TO main, scratch", inside);
  REQUIRE(inside.ErrorSqlState().empty());
  RecordingSink shown_inside;
  session.SimpleQuery("SHOW search_path", shown_inside);
  REQUIRE((shown_inside.FirstTextValue().find("scratch") != std::string::npos));

  RecordingSink committed;
  session.SimpleQuery("COMMIT", committed);
  REQUIRE(committed.ErrorSqlState().empty());
  RecordingSink shown_committed;
  session.SimpleQuery("SHOW search_path", shown_committed);
  REQUIRE((shown_committed.FirstTextValue() == search_path_before));

  RecordingSink outside;
  session.SimpleQuery("SET LOCAL search_path TO main", outside);
  REQUIRE(outside.ErrorSqlState().empty());
  REQUIRE((outside.NoticeCount() == 1));
  RecordingSink shown_outside;
  session.SimpleQuery("SHOW search_path", shown_outside);
  REQUIRE((shown_outside.FirstTextValue() == search_path_before));
}

TEST_CASE("a transaction rolls back the search path it sets", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE SCHEMA IF NOT EXISTS hyleon.scratch"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  auto& session = *session_owner;

  RecordingSink initial;
  session.SimpleQuery("SHOW search_path", initial);
  const std::string search_path_before = initial.FirstTextValue();

  RecordingSink rollback_sink;
  session.SimpleQuery("BEGIN", rollback_sink);
  session.SimpleQuery("SET SCHEMA 'scratch'", rollback_sink);
  REQUIRE(rollback_sink.ErrorSqlState().empty());
  RecordingSink shown_inside;
  session.SimpleQuery("SHOW search_path", shown_inside);
  REQUIRE((shown_inside.FirstTextValue().find("scratch") != std::string::npos));
  RecordingSink rolled_back;
  session.SimpleQuery("ROLLBACK", rolled_back);
  REQUIRE(rolled_back.ErrorSqlState().empty());
  RecordingSink shown_rolled_back;
  session.SimpleQuery("SHOW search_path", shown_rolled_back);
  REQUIRE((shown_rolled_back.FirstTextValue() == search_path_before));

  RecordingSink committed_sink;
  session.SimpleQuery("BEGIN", committed_sink);
  session.SimpleQuery("SET search_path TO main, scratch", committed_sink);
  REQUIRE(committed_sink.ErrorSqlState().empty());
  RecordingSink committed;
  session.SimpleQuery("COMMIT", committed);
  REQUIRE(committed.ErrorSqlState().empty());
  RecordingSink shown_committed;
  session.SimpleQuery("SHOW search_path", shown_committed);
  REQUIRE((shown_committed.FirstTextValue().find("scratch") != std::string::npos));
}

namespace {

struct ExtendedOutcome {
  std::string sqlstate;
  std::string command_tag;
  std::size_t data_rows = 0;
  std::size_t row_descriptions = 0;
  std::vector<std::optional<std::string>> values;
};

using BaseExtendedClient = ::hyleon::testing::ExtendedClient;

class ExtendedClient final : public BaseExtendedClient {
public:
  explicit ExtendedClient(::hyleon::pgwire::Session& session) : BaseExtendedClient(session) {}

  std::string CloseStatement(const std::string& name) {
    RecordingSink sink;
    ::hyleon::pgwire::CloseMessage message;
    message.target = 'S';
    message.name = name;
    session_->CloseObject(message, sink);
    return sink.ErrorSqlState();
  }

  ExtendedOutcome DescribePortal(const std::string& portal) {
    RecordingSink sink;
    ::hyleon::pgwire::DescribeMessage message;
    message.target = 'P';
    message.name = portal;
    session_->Describe(message, sink);
    ExtendedOutcome outcome;
    outcome.sqlstate = sink.ErrorSqlState();
    outcome.row_descriptions = sink.MessageCount('T');
    return outcome;
  }

  ExtendedOutcome ExecuteAndFlush(const std::string& portal) {
    RecordingSink sink;
    ::hyleon::pgwire::ExecuteMessage message;
    message.portal = portal;
    session_->Execute(message, sink);
    session_->Flush(sink);
    ExtendedOutcome outcome;
    outcome.sqlstate = sink.ErrorSqlState();
    outcome.command_tag = sink.CommandTag();
    outcome.data_rows = sink.MessageCount('D');
    outcome.values = sink.FirstColumnValues();
    return outcome;
  }
};

TEST_CASE("a session closes an object that does not exist", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_close_missing_test");
  auto& session = *session_owner;

  const auto close_and_describe = [&session](char target, const std::string& name) {
    ::hyleon::pgwire::CloseMessage close;
    close.target = target;
    close.name = name;
    RecordingSink sink;
    session.CloseObject(close, sink);
    return std::make_pair(sink.ErrorSqlState(), sink.MessageCount('3'));
  };

  REQUIRE(
      (close_and_describe('S', "never_parsed") == std::make_pair(std::string(), std::size_t{1})));
  REQUIRE(
      (close_and_describe('P', "never_bound") == std::make_pair(std::string(), std::size_t{1})));
  REQUIRE((close_and_describe('S', "") == std::make_pair(std::string(), std::size_t{1})));
  REQUIRE((close_and_describe('P', "") == std::make_pair(std::string(), std::size_t{1})));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

}

TEST_CASE("a session closes the portals a closed prepared statement built", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_close_statement_test");
  auto& session = *session_owner;

  RecordingSink begin;
  session.SimpleQuery("BEGIN", begin);
  REQUIRE(begin.ErrorSqlState().empty());

  ExtendedClient client(session);
  REQUIRE(client.Parse("closed_statement", "SELECT 41 AS v").empty());
  REQUIRE(client.Parse("kept_statement", "SELECT 7 AS v").empty());
  REQUIRE(client.Bind("closed_portal", "closed_statement").empty());
  REQUIRE(client.Bind("kept_portal", "kept_statement").empty());
  REQUIRE(client.CloseStatement("closed_statement").empty());

  const auto kept = client.ExecuteAndFlush("kept_portal");
  REQUIRE(kept.sqlstate.empty());
  REQUIRE((kept.command_tag.rfind("SELECT", 0) == 0));
  REQUIRE((kept.values == std::vector<std::optional<std::string>>{"7"}));

  const auto executed = client.ExecuteAndFlush("closed_portal");
  REQUIRE((executed.sqlstate == "34000"));
  REQUIRE(executed.command_tag.empty());
  REQUIRE((executed.data_rows == 0));

  RecordingSink rollback;
  session.SimpleQuery("ROLLBACK", rollback);
  REQUIRE(rollback.ErrorSqlState().empty());

  const auto described = client.DescribePortal("closed_portal");
  REQUIRE((described.sqlstate == "34000"));
  REQUIRE((described.row_descriptions == 0));
}

TEST_CASE("a session does not run a stale portal against a statement reparsed under its name",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_stale_portal_test");
  auto& session = *session_owner;

  RecordingSink begin;
  session.SimpleQuery("BEGIN", begin);
  REQUIRE(begin.ErrorSqlState().empty());

  ExtendedClient client(session);
  REQUIRE(client.Parse("reused_statement", "SELECT 41 AS v").empty());
  REQUIRE(client.Bind("stale_portal", "reused_statement").empty());
  REQUIRE(client.CloseStatement("reused_statement").empty());
  REQUIRE(client.Parse("reused_statement", "SELECT 42 AS v").empty());

  const auto executed = client.ExecuteAndFlush("stale_portal");
  REQUIRE((executed.sqlstate == "34000"));
  REQUIRE(executed.command_tag.empty());
  REQUIRE((executed.data_rows == 0));
  REQUIRE(executed.values.empty());

  RecordingSink rollback;
  session.SimpleQuery("ROLLBACK", rollback);
  REQUIRE(rollback.ErrorSqlState().empty());

  const auto described = client.DescribePortal("stale_portal");
  REQUIRE((described.sqlstate == "34000"));
  REQUIRE((described.row_descriptions == 0));
}

TEST_CASE("a portal bound to the unnamed statement keeps running the statement it was bound from",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_unnamed_statement_portal_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("", "SELECT 41 AS v").empty());
  REQUIRE(client.Bind("named_portal", "").empty());
  REQUIRE(client.Parse("", "SELECT 42 AS v").empty());

  const auto described = client.DescribePortal("named_portal");
  REQUIRE(described.sqlstate.empty());
  REQUIRE((described.row_descriptions == 1));

  const auto executed = client.ExecuteAndFlush("named_portal");
  REQUIRE(executed.sqlstate.empty());
  REQUIRE((executed.command_tag == "SELECT 1"));
  REQUIRE((executed.values == std::vector<std::optional<std::string>>{"41"}));
}

TEST_CASE("a new unnamed statement destroys the unnamed portal", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner =
      StartSessionFor(deployment, "hyleon_unnamed_statement_unnamed_portal_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("", "SELECT 41 AS v").empty());
  REQUIRE(client.Bind("", "").empty());
  REQUIRE(client.Parse("", "SELECT 42 AS v").empty());

  const auto executed = client.ExecuteAndFlush("");
  REQUIRE((executed.sqlstate == "34000"));
  REQUIRE(executed.command_tag.empty());
  REQUIRE((executed.data_rows == 0));
  REQUIRE(executed.values.empty());

  const auto described = client.DescribePortal("");
  REQUIRE((described.sqlstate == "34000"));
  REQUIRE((described.row_descriptions == 0));
  const auto executed_again = client.ExecuteAndFlush("");
  INFO(executed_again.sqlstate);
  REQUIRE((executed_again.sqlstate == "34000"));
  REQUIRE(executed_again.values.empty());
}

TEST_CASE("a simple query destroys the unnamed portal but keeps a named portal",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_simple_query_unnamed_portal_test");
  auto& session = *session_owner;
  RecordingSink begin;
  session.SimpleQuery("BEGIN", begin);
  REQUIRE(begin.ErrorSqlState().empty());

  ExtendedClient client(session);
  REQUIRE(client.Parse("", "SELECT 41 AS v").empty());
  REQUIRE(client.Bind("", "").empty());
  REQUIRE(client.Bind("named_portal", "").empty());

  RecordingSink simple;
  session.SimpleQuery("SELECT 1", simple);
  REQUIRE(simple.ErrorSqlState().empty());

  const auto named = client.ExecuteAndFlush("named_portal");
  REQUIRE(named.sqlstate.empty());
  REQUIRE((named.values == std::vector<std::optional<std::string>>{"41"}));

  const auto executed = client.ExecuteAndFlush("");
  REQUIRE((executed.sqlstate == "34000"));
  REQUIRE(executed.values.empty());

  RecordingSink rollback;
  session.SimpleQuery("ROLLBACK", rollback);
  REQUIRE(rollback.ErrorSqlState().empty());

  const auto described = client.DescribePortal("");
  REQUIRE((described.sqlstate == "34000"));
  REQUIRE((described.row_descriptions == 0));
}

TEST_CASE("a simple query destroys the unnamed statement", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner =
      StartSessionFor(deployment, "hyleon_simple_query_unnamed_statement_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("", "SELECT 41 AS v").empty());

  RecordingSink simple;
  session.SimpleQuery("SELECT 1", simple);
  REQUIRE(simple.ErrorSqlState().empty());

  REQUIRE((client.Bind("portal_for_unnamed_statement", "") == "26000"));
  const auto described = client.DescribePortal("portal_for_unnamed_statement");
  REQUIRE((described.sqlstate == "34000"));
}

TEST_CASE("a bind to the unnamed portal replaces the previous unnamed portal", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_unnamed_portal_rebind_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("", "SELECT 41 AS v").empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "";
  bind.statement = "";
  RecordingSink first;
  session.Bind(bind, first);
  REQUIRE(first.ErrorSqlState().empty());

  const ::hyleon::pgwire::BindMessage rebound = bind;
  RecordingSink second;
  session.Bind(rebound, second);
  REQUIRE(second.ErrorSqlState().empty());

  const auto executed = client.ExecuteAndFlush("");
  INFO(executed.sqlstate << ": " << executed.command_tag);
  REQUIRE(executed.sqlstate.empty());
  REQUIRE((executed.values == std::vector<std::optional<std::string>>{"41"}));
}

TEST_CASE("a refused bind to the unnamed portal fails the extended protocol", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_unnamed_portal_refused_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("", "SELECT 41 AS v").empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "";
  bind.statement = "";
  RecordingSink first;
  session.Bind(bind, first);
  REQUIRE(first.ErrorSqlState().empty());

  ::hyleon::pgwire::BindMessage refused;
  refused.portal = "";
  refused.statement = "";
  ::hyleon::pgwire::ParamValue value;
  value.data = "42";
  refused.params = {value};
  RecordingSink refused_sink;
  session.Bind(refused, refused_sink);
  REQUIRE((refused_sink.ErrorSqlState() == "08P01"));
  RecordingSink synced;
  session.Sync(synced);

  const auto executed = client.ExecuteAndFlush("");
  REQUIRE((executed.sqlstate == "34000"));
  REQUIRE(executed.values.empty());

  const auto described = client.DescribePortal("");
  REQUIRE((described.sqlstate == "34000"));
  REQUIRE((described.row_descriptions == 0));
}

TEST_CASE("a failed bind replacing the unnamed portal fails the extended protocol",
          "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner =
      StartSessionFor(deployment, "hyleon_unnamed_portal_decode_refused_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("", "SELECT $1::INTEGER AS v").empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "";
  bind.statement = "";
  ::hyleon::pgwire::ParamValue text;
  text.data = "7";
  bind.params = {text};
  RecordingSink first;
  session.Bind(bind, first);
  REQUIRE(first.ErrorSqlState().empty());

  ::hyleon::pgwire::BindMessage malformed;
  malformed.portal = "";
  malformed.statement = "";
  ::hyleon::pgwire::ParamValue truncated;
  truncated.format = ::hyleon::pgwire::kFormatBinary;
  truncated.data = "x";
  malformed.params = {truncated};
  RecordingSink refused;
  session.Bind(malformed, refused);
  REQUIRE((refused.ErrorSqlState() == "08P01"));
  REQUIRE(session.ExtendedFailed());
  RecordingSink synced;
  session.Sync(synced);
  REQUIRE_FALSE(session.ExtendedFailed());
  REQUIRE(synced.ErrorSqlState().empty());
  const auto executed = client.ExecuteAndFlush("");
  REQUIRE((executed.sqlstate == "34000"));
}

TEST_CASE("a session refuses an out-of-range binary timestamp at bind time", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.bind_range_target(ts TIMESTAMP)"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_bind_range_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "bind_range_statement";
  parse.sql = "INSERT INTO hyleon.main.bind_range_target(ts) VALUES ($ts)";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());

  std::string payload;
  ::hyleon::pgwire::AppendBigEndian64(
      payload, static_cast<uint64_t>(std::numeric_limits<int64_t>::max() - 1));

  ::hyleon::pgwire::BindMessage bind;
  bind.statement = parse.name;
  bind.portal = "bind_range_portal";
  bind.params.push_back({false, ::hyleon::pgwire::kFormatBinary, payload});
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE((bound.ErrorSqlState() == "22008"));
  REQUIRE((bound.MessageCount('2') == 0));
  REQUIRE((CountRows(deployment, "hyleon.main.bind_range_target") == 0));

  RecordingSink recovered;
  session.Sync(recovered);
  REQUIRE(recovered.ErrorSqlState().empty());
  REQUIRE((recovered.MessageCount('Z') == 1));
}

TEST_CASE("a session start refuses a timezone the engine rejects", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const StartResult rejected = StartSession(deployment, "hyleon", "Not/AZone");
  INFO(rejected.message);
  REQUIRE(!rejected.started);
  REQUIRE(!rejected.sqlstate.empty());
  REQUIRE((rejected.message.find("Not/AZone") != std::string::npos));

  const StartResult accepted = StartSession(deployment, "hyleon");
  REQUIRE(accepted.started);
}

TEST_CASE("a session start refuses a timezone it cannot read back", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment,
              "CREATE OR REPLACE MACRO current_setting(x) AS error('injected readback failure')"));

  const StartResult failed = StartSession(deployment, "hyleon");
  REQUIRE(!failed.started);
  REQUIRE(!failed.sqlstate.empty());
  REQUIRE((failed.message.find("injected readback failure") != std::string::npos));
}

TEST_CASE("a session start refuses a version query the engine fails", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(
      Run(deployment, "CREATE OR REPLACE MACRO version() AS error('injected version failure')"));

  const StartResult failed = StartSession(deployment, "hyleon");
  REQUIRE(!failed.started);
  REQUIRE(!failed.sqlstate.empty());
  REQUIRE((failed.message.find("injected version failure") != std::string::npos));
}

TEST_CASE("a session reports the backend failure behind a merge rewrite", "[pgwire_session]") {
  const CatalogDeployment deployment;

  const auto session_owner = StartSessionFor(deployment, "hyleon_session_test");
  RecordingSink sink;
  session_owner->SimpleQuery(
      "INSERT INTO missing_merge_target SELECT * FROM (VALUES (1)) src(id) "
      "ON CONFLICT (id) DO UPDATE SET id = src.id",
      sink);
  REQUIRE(!sink.ErrorSqlState().empty());
  REQUIRE((sink.ErrorMessage().find("missing_merge_target") != std::string::npos));
}

TEST_CASE("a session reports the backend failure behind an unknown catalog", "[pgwire_session]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment,
              "CREATE OR REPLACE MACRO duckdb_databases() AS TABLE "
              "SELECT error('injected catalog failure') AS database_name"));

  const StartResult failed = StartSession(deployment, "missing_catalog");
  REQUIRE(!failed.started);
  REQUIRE((failed.sqlstate != "3D000"));
  REQUIRE((failed.message.find("injected catalog failure") != std::string::npos));
}

namespace {

void RunExtended(ExtendedClient& client, ::hyleon::pgwire::Session& session, RecordingSink& sink,
                 const std::string& name, const std::string& sql) {
  REQUIRE(client.Parse(name, sql).empty());
  REQUIRE(client.Bind(name + "_portal", name).empty());
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = name + "_portal";
  session.Execute(execute, sink);
  session.Sync(sink);
}

void DescribeStatement(::hyleon::pgwire::Session& session, RecordingSink& sink,
                       const std::string& name) {
  ::hyleon::pgwire::DescribeMessage describe;
  describe.target = 'S';
  describe.name = name;
  session.Describe(describe, sink);
}

}

TEST_CASE("extended protocol SET updates the session setting it names", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_set_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink timezone;
  RunExtended(client, session, timezone, "ext_tz", "SET TimeZone = 'Asia/Shanghai'");
  REQUIRE(timezone.ErrorSqlState().empty());
  REQUIRE((timezone.CommandTag() == "SET"));
  REQUIRE((timezone.MessageCount('S') == 1));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Asia/Shanghai"));
  REQUIRE((TextOf(session, "SELECT current_setting('TimeZone')") == "Asia/Shanghai"));
  REQUIRE(
      (TextOf(session, "SELECT TIMESTAMPTZ '2024-01-01 00:00:00+00'") == "2024-01-01 08:00:00+08"));
}

TEST_CASE("extended protocol SET validates the value like a simple query", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_set_value_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());
  RecordingSink missing;
  RunExtended(client, session, missing, "ext_missing", "SET LOCAL hyleon_missing_setting = 1");
  REQUIRE_FALSE(missing.ErrorSqlState().empty());
  REQUIRE(
      (missing.ErrorMessage().find("unrecognized configuration parameter") != std::string::npos));
  RecordingSink rolled_back;
  session.SimpleQuery("ROLLBACK", rolled_back);
  REQUIRE(rolled_back.ErrorSqlState().empty());

  RecordingSink digits;
  RunExtended(client, session, digits, "ext_digits", "SET extra_float_digits = 3");
  REQUIRE(digits.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "3"));
  RecordingSink invalid;
  RunExtended(client, session, invalid, "ext_invalid", "SET extra_float_digits = 4");
  REQUIRE((invalid.ErrorSqlState() == "22023"));
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "3"));
}

TEST_CASE("extended protocol SHOW reads the session setting its describe announces",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_show_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("ext_show", "SHOW TimeZone").empty());
  RecordingSink described;
  DescribeStatement(session, described, "ext_show");
  REQUIRE(described.ErrorSqlState().empty());
  REQUIRE((described.MessageCount('T') == 1));
  REQUIRE((described.FirstField() == std::make_tuple(std::string("TimeZone"), 25, -1)));
  REQUIRE(client.Bind("ext_show_portal", "ext_show").empty());
  const ExtendedOutcome shown = client.ExecuteAndFlush("ext_show_portal");
  REQUIRE(shown.sqlstate.empty());
  REQUIRE((shown.command_tag == "SHOW"));
  REQUIRE((shown.values == std::vector<std::optional<std::string>>{"UTC"}));
}

TEST_CASE("extended protocol SHOW follows a value an extended SET applies", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_show_set_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink set;
  RunExtended(client, session, set, "ext_show_set", "SET TimeZone = 'Asia/Shanghai'");
  REQUIRE(set.ErrorSqlState().empty());
  REQUIRE(client.Parse("ext_show_again", "SHOW TimeZone").empty());
  REQUIRE(client.Bind("ext_show_again_portal", "ext_show_again").empty());
  const ExtendedOutcome again = client.ExecuteAndFlush("ext_show_again_portal");
  REQUIRE(again.sqlstate.empty());
  REQUIRE((again.values == std::vector<std::optional<std::string>>{"Asia/Shanghai"}));
  RecordingSink reset;
  RunExtended(client, session, reset, "ext_tz_reset", "RESET TimeZone");
  REQUIRE(reset.ErrorSqlState().empty());
  REQUIRE((reset.CommandTag() == "RESET"));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
}

TEST_CASE("extended protocol SHOW ALL announces its three columns", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_show_all_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("ext_show_all", "SHOW ALL").empty());
  RecordingSink described_all;
  DescribeStatement(session, described_all, "ext_show_all");
  REQUIRE(described_all.ErrorSqlState().empty());
  REQUIRE((described_all.MessageCount('T') == 1));
  REQUIRE((described_all.FirstField() == std::make_tuple(std::string("name"), 25, -1)));
  REQUIRE(client.Bind("ext_show_all_portal", "ext_show_all").empty());
  const ExtendedOutcome all = client.ExecuteAndFlush("ext_show_all_portal");
  REQUIRE(all.sqlstate.empty());
  REQUIRE((all.command_tag == "SHOW"));
  REQUIRE((all.data_rows > 0));
  REQUIRE((all.values.size() == all.data_rows));
}

TEST_CASE("extended protocol RESET ALL and DISCARD ALL reach the session", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_reset_all_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink reset_all;
  RunExtended(client, session, reset_all, "ext_reset_all", "RESET ALL");
  REQUIRE(reset_all.ErrorSqlState().empty());
  REQUIRE((reset_all.CommandTag() == "RESET"));
  RecordingSink discard;
  RunExtended(client, session, discard, "ext_discard", "DISCARD ALL");
  REQUIRE(discard.ErrorSqlState().empty());
  REQUIRE((discard.CommandTag() == "DISCARD ALL"));
  REQUIRE((client.Execute("ext_discard_portal") == "34000"));
}

TEST_CASE("extended protocol SET TIME ZONE reaches the session", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_set_words_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink tz;
  RunExtended(client, session, tz, "ext_tz_words", "SET TIME ZONE 'Asia/Shanghai'");
  REQUIRE(tz.ErrorSqlState().empty());
  REQUIRE((tz.CommandTag() == "SET"));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Asia/Shanghai"));
}

TEST_CASE("extended protocol SHOW TIME ZONE reads and RESET TIME ZONE resets the session",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_time_zone_words_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink shown_initial;
  RunExtended(client, session, shown_initial, "ext_show_tz_words", "SHOW TIME ZONE");
  REQUIRE(shown_initial.ErrorSqlState().empty());
  REQUIRE((shown_initial.CommandTag() == "SHOW"));
  REQUIRE((shown_initial.FirstTextValue() == "UTC"));

  RecordingSink tz;
  RunExtended(client, session, tz, "ext_tz_words_set", "SET TIME ZONE 'Asia/Shanghai'");
  REQUIRE(tz.ErrorSqlState().empty());
  REQUIRE((tz.CommandTag() == "SET"));

  RecordingSink shown;
  RunExtended(client, session, shown, "ext_show_tz_words_after", "SHOW TIME ZONE");
  REQUIRE(shown.ErrorSqlState().empty());
  REQUIRE((shown.CommandTag() == "SHOW"));
  REQUIRE((shown.FirstTextValue() == "Asia/Shanghai"));

  RecordingSink reset;
  RunExtended(client, session, reset, "ext_tz_words_reset", "RESET TIME ZONE");
  REQUIRE(reset.ErrorSqlState().empty());
  REQUIRE((reset.CommandTag() == "RESET"));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
}

TEST_CASE("extended protocol refuses an ALL settings statement with words after ALL",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_all_words_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  for (const char* const sql : {"SHOW ALL garbage", "RESET ALL garbage", "DISCARD ALL garbage"}) {
    INFO(sql);
    REQUIRE((client.Parse("ext_all_words", sql) == "42601"));
  }
  REQUIRE((TextOf(session, "SHOW application_name") == "hyleon_extended_all_words_test"));

  RecordingSink shown;
  RunExtended(client, session, shown, "ext_all_words_show", "SHOW ALL;");
  REQUIRE(shown.ErrorSqlState().empty());
  REQUIRE((shown.CommandTag() == "SHOW"));
  REQUIRE((shown.MessageCount('D') == 364));
  RecordingSink reset;
  RunExtended(client, session, reset, "ext_all_words_reset", "RESET ALL;");
  REQUIRE(reset.ErrorSqlState().empty());
  REQUIRE((reset.CommandTag() == "RESET"));
  RecordingSink discarded;
  RunExtended(client, session, discarded, "ext_all_words_discard", "DISCARD ALL;");
  REQUIRE(discarded.ErrorSqlState().empty());
  REQUIRE((discarded.CommandTag() == "DISCARD ALL"));
}

TEST_CASE("extended protocol non-row statements emit one CommandComplete", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_single_complete_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(
      client.Parse("create_stmt", "CREATE TABLE hyleon.main.extended_single_complete (a INTEGER)")
          .empty());
  REQUIRE(client.Bind("create_portal", "create_stmt").empty());
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = "create_portal";
  RecordingSink created;
  session.Execute(execute, created);
  session.Sync(created);
  INFO(created.MessageKinds());
  REQUIRE(created.ErrorSqlState().empty());
  REQUIRE((created.MessageKinds() == "CZ"));
  REQUIRE((created.CommandTags() == std::vector<std::string>{"CREATE TABLE"}));

  REQUIRE(client.Parse("begin_stmt", "BEGIN").empty());
  REQUIRE(client.Bind("begin_portal", "begin_stmt").empty());
  execute.portal = "begin_portal";
  RecordingSink begun;
  session.Execute(execute, begun);
  session.Sync(begun);
  INFO(begun.MessageKinds());
  REQUIRE(begun.ErrorSqlState().empty());
  REQUIRE((begun.MessageKinds() == "CZ"));
  REQUIRE((begun.CommandTags() == std::vector<std::string>{"BEGIN"}));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

  REQUIRE(client.Parse("commit_stmt", "COMMIT").empty());
  REQUIRE(client.Bind("commit_portal", "commit_stmt").empty());
  execute.portal = "commit_portal";
  RecordingSink committed;
  session.Execute(execute, committed);
  session.Sync(committed);
  INFO(committed.MessageKinds());
  REQUIRE(committed.ErrorSqlState().empty());
  REQUIRE((committed.MessageKinds() == "CZ"));
  REQUIRE((committed.CommandTags() == std::vector<std::string>{"COMMIT"}));
}

TEST_CASE("extended protocol SET LOCAL ends with the transaction", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_set_local_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());
  RecordingSink local;
  RunExtended(client, session, local, "ext_tz_local", "SET LOCAL TimeZone = 'Europe/Paris'");
  REQUIRE(local.ErrorSqlState().empty());
  REQUIRE((local.CommandTag() == "SET"));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  RecordingSink rolled_back;
  session.SimpleQuery("ROLLBACK", rolled_back);
  REQUIRE(rolled_back.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
}

TEST_CASE("extended protocol DISCARD ALL leaves the session ready for a new statement",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_discard_portal_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("ext_discard_again", "DISCARD ALL").empty());
  REQUIRE(client.Bind("ext_discard_again_portal", "ext_discard_again").empty());
  RecordingSink discarded;
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = "ext_discard_again_portal";
  session.Execute(execute, discarded);
  session.Flush(discarded);
  REQUIRE(discarded.ErrorSqlState().empty());
  REQUIRE((discarded.CommandTag() == "DISCARD ALL"));
  RecordingSink repeated;
  session.Execute(execute, repeated);
  REQUIRE((repeated.ErrorSqlState() == "34000"));
  session.Sync(repeated);
  REQUIRE(client.Parse("ext_after_discard", "SELECT 1").empty());
  REQUIRE(client.Bind("ext_after_discard_portal", "ext_after_discard").empty());
  const ExtendedOutcome after = client.ExecuteAndFlush("ext_after_discard_portal");
  REQUIRE(after.sqlstate.empty());
  REQUIRE((after.command_tag == "SELECT 1"));
}

TEST_CASE("extended protocol COMMIT closes the portals the transaction ran", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_commit_portal_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());
  RecordingSink local;
  RunExtended(client, session, local, "ext_commit_tz_local", "SET LOCAL TimeZone = 'Europe/Paris'");
  REQUIRE(local.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  REQUIRE(client.Parse("ext_commit", "COMMIT").empty());
  REQUIRE(client.Bind("ext_commit_portal", "ext_commit").empty());
  RecordingSink committed;
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = "ext_commit_portal";
  session.Execute(execute, committed);
  session.Flush(committed);
  REQUIRE(committed.ErrorSqlState().empty());
  REQUIRE((committed.CommandTag() == "COMMIT"));
  RecordingSink repeated;
  session.Execute(execute, repeated);
  REQUIRE((repeated.ErrorSqlState() == "34000"));
  session.Sync(repeated);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
}

TEST_CASE("extended protocol ROLLBACK closes the portals the transaction ran", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_rollback_portal_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());
  RecordingSink local;
  RunExtended(client, session, local, "ext_rollback_tz_local",
              "SET LOCAL TimeZone = 'Europe/Paris'");
  REQUIRE(local.ErrorSqlState().empty());
  REQUIRE(client.Parse("ext_rollback", "ROLLBACK").empty());
  REQUIRE(client.Bind("ext_rollback_portal", "ext_rollback").empty());
  RecordingSink rolled_back;
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = "ext_rollback_portal";
  session.Execute(execute, rolled_back);
  session.Flush(rolled_back);
  REQUIRE(rolled_back.ErrorSqlState().empty());
  REQUIRE((rolled_back.CommandTag() == "ROLLBACK"));
  RecordingSink repeated;
  session.Execute(execute, repeated);
  REQUIRE((repeated.ErrorSqlState() == "34000"));
  session.Sync(repeated);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
}

namespace {

struct ExecuteWithLimit {
  std::string sqlstate;
  std::string kinds;
  std::vector<std::optional<std::string>> values;
};

ExecuteWithLimit ExecutePortalLimited(::hyleon::pgwire::Session& session, const std::string& portal,
                                      int32_t max_rows) {
  RecordingSink sink;
  ::hyleon::pgwire::ExecuteMessage message;
  message.portal = portal;
  message.max_rows = max_rows;
  session.Execute(message, sink);
  session.Flush(sink);
  ExecuteWithLimit outcome;
  outcome.sqlstate = sink.ErrorSqlState();
  outcome.kinds = sink.MessageKinds();
  outcome.values = sink.FirstColumnValues();
  return outcome;
}

}

void RequireShowAllDrainByOne(::hyleon::pgwire::Session& session, const std::string& portal,
                              std::size_t total) {
  for (std::size_t sent = 0; sent < total; sent++) {
    const ExecuteWithLimit step = ExecutePortalLimited(session, portal, 1);
    const bool last = sent + 1 == total;
    REQUIRE((step.sqlstate.empty()));
    REQUIRE((step.values.size() == 1));
    REQUIRE((step.kinds == (last ? "DC" : "Ds")));
  }
  const ExecuteWithLimit after = ExecutePortalLimited(session, portal, 1);
  REQUIRE((after.sqlstate.empty()));
  REQUIRE((after.values.empty()));
  REQUIRE((after.kinds == "C"));
}

TEST_CASE("extended protocol SHOW ALL suspends at max_rows and resumes the same portal",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_show_maxrows_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink all;
  session.SimpleQuery("SHOW ALL", all);
  REQUIRE(all.ErrorSqlState().empty());
  const std::size_t total = all.MessageCount('D');
  REQUIRE((total > 1));

  REQUIRE(client.Parse("ext_show_limited", "SHOW ALL").empty());
  REQUIRE(client.Bind("ext_show_limited_portal", "ext_show_limited").empty());
  RequireShowAllDrainByOne(session, "ext_show_limited_portal", total);
  REQUIRE((client.Execute("ext_show_limited_portal").empty()));
}

TEST_CASE("extended protocol SHOW ALL resumes after a multi-row Execute limit",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_show_batch_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink all;
  session.SimpleQuery("SHOW ALL", all);
  REQUIRE(all.ErrorSqlState().empty());
  const std::size_t total = all.MessageCount('D');
  REQUIRE((total > 2));

  REQUIRE(client.Parse("ext_show_batch", "SHOW ALL").empty());
  REQUIRE(client.Bind("ext_show_batch_portal", "ext_show_batch").empty());
  const ExecuteWithLimit first = ExecutePortalLimited(session, "ext_show_batch_portal", 2);
  REQUIRE((first.sqlstate.empty()));
  REQUIRE((first.values.size() == 2));
  REQUIRE((first.kinds == "DDs"));
  const ExecuteWithLimit rest =
      ExecutePortalLimited(session, "ext_show_batch_portal", static_cast<int32_t>(total));
  REQUIRE((rest.sqlstate.empty()));
  REQUIRE((rest.values.size() == total - 2));
  REQUIRE((rest.kinds.back() == 'C'));
  REQUIRE((rest.kinds.find('s') == std::string::npos));
  REQUIRE((client.Execute("ext_show_batch_portal").empty()));
}

TEST_CASE("extended protocol SHOW of one setting completes inside the max_rows limit",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_show_one_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("ext_show_one", "SHOW TimeZone").empty());
  REQUIRE(client.Bind("ext_show_one_portal", "ext_show_one").empty());
  const ExecuteWithLimit first = ExecutePortalLimited(session, "ext_show_one_portal", 1);
  REQUIRE((first.sqlstate.empty()));
  REQUIRE((first.values == std::vector<std::optional<std::string>>{"UTC"}));
  REQUIRE((first.kinds == "DC"));
  const ExecuteWithLimit after = ExecutePortalLimited(session, "ext_show_one_portal", 1);
  REQUIRE((after.sqlstate.empty()));
  REQUIRE((after.values.empty()));
  REQUIRE((after.kinds == "C"));
  REQUIRE((client.Execute("ext_show_one_portal").empty()));
}

namespace {

void RunExtendedStatement(::hyleon::pgwire::Session& session, const std::string& name,
                          const std::string& sql) {
  ::hyleon::pgwire::ParseMessage parse;
  parse.name = name;
  parse.sql = sql;
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.statement = name;
  bind.portal = name + "_portal";
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());
}

void ExecuteExtendedPortal(::hyleon::pgwire::Session& session, const std::string& name,
                           RecordingSink& executed) {
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = name + "_portal";
  session.Execute(execute, executed);
  session.Sync(executed);
}

void RequireRedundantWarning(const RecordingSink& executed, const char* sqlstate,
                             const char* message, const char* tag) {
  REQUIRE(executed.ErrorSqlState().empty());
  REQUIRE((executed.NoticeCount() == 1));
  REQUIRE((executed.NoticeSqlState() == sqlstate));
  REQUIRE((executed.NoticeMessage() == message));
  REQUIRE((executed.CommandTag() == tag));
}

void RequireIdleTransactionEndWarning(::hyleon::pgwire::Session& session, const std::string& name,
                                      const std::string& sql, const std::string& tag) {
  RunExtendedStatement(session, name, sql);
  RecordingSink executed;
  ExecuteExtendedPortal(session, name, executed);
  RequireRedundantWarning(executed, "25P01", "there is no transaction in progress", tag.c_str());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

void RequireNestedBeginWarning(::hyleon::pgwire::Session& session, const std::string& name,
                               const std::string& sql) {
  RunExtendedStatement(session, name, sql);
  RecordingSink executed;
  ExecuteExtendedPortal(session, name, executed);
  RequireRedundantWarning(executed, "25001", "there is already a transaction in progress", "BEGIN");
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));
}

}

TEST_CASE("extended protocol transaction end with no transaction only warns", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_idle_end_test");
  auto& session = *session_owner;

  RequireIdleTransactionEndWarning(session, "idle_commit", "COMMIT", "COMMIT");
  RequireIdleTransactionEndWarning(session, "idle_end", "END", "COMMIT");
  RequireIdleTransactionEndWarning(session, "idle_rollback", "ROLLBACK", "ROLLBACK");
  RequireIdleTransactionEndWarning(session, "idle_abort", "ABORT", "ROLLBACK");
}

TEST_CASE("extended protocol nested begin only warns", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_nested_begin_test");
  auto& session = *session_owner;

  RecordingSink begun;
  session.SimpleQuery("BEGIN", begun);
  REQUIRE(begun.ErrorSqlState().empty());

  RequireNestedBeginWarning(session, "nested_begin", "BEGIN");
  RequireNestedBeginWarning(session, "nested_start", "START TRANSACTION");

  RecordingSink selected;
  session.SimpleQuery("SELECT 1", selected);
  REQUIRE(selected.ErrorSqlState().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

  RecordingSink committed;
  session.SimpleQuery("COMMIT", committed);
  REQUIRE(committed.ErrorSqlState().empty());
  REQUIRE((committed.CommandTag() == "COMMIT"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

TEST_CASE("an extended COPY from stdin that fails leaves the session failed until sync",
          "[pgwire_session]") {
  ::hyleon::testing::OwnTempDirectoryDeployment deployment("hyleon-ext-copy-fail-state");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.ext_copy_fail_state (a INTEGER)"));
  const auto session_owner = StartSessionFor(deployment, "hyleon_ext_copy_fail_state_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "ext_copy_fail";
  parse.sql = "COPY hyleon.main.ext_copy_fail_state FROM STDIN (FORMAT csv)";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "ext_copy_fail_portal";
  bind.statement = parse.name;
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;
  RecordingSink started;
  session.Execute(execute, started);
  REQUIRE(started.ErrorSqlState().empty());
  REQUIRE(session.CopyInPending());

  RecordingSink failed;
  session.FailCopyIn("client abort", failed);
  REQUIRE(!session.CopyInPending());
  REQUIRE((failed.ErrorSqlState() == "57014"));
  REQUIRE(session.ExtendedFailed());

  RecordingSink synced;
  session.Sync(synced);
  REQUIRE_FALSE(session.ExtendedFailed());
  REQUIRE(synced.ErrorSqlState().empty());
}

TEST_CASE("an extended COPY from stdin whose load fails leaves the session failed until sync",
          "[pgwire_session]") {
  ::hyleon::testing::OwnTempDirectoryDeployment deployment("hyleon-ext-copy-load-state");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.ext_copy_load_state (a INTEGER)"));
  const auto session_owner = StartSessionFor(deployment, "hyleon_ext_copy_load_state_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "ext_copy_load";
  parse.sql = "COPY hyleon.main.ext_copy_load_state FROM STDIN (FORMAT csv)";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "ext_copy_load_portal";
  bind.statement = parse.name;
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;
  RecordingSink started;
  session.Execute(execute, started);
  REQUIRE(started.ErrorSqlState().empty());
  REQUIRE(session.CopyInPending());
  REQUIRE(session.AppendCopyData("not_an_integer\n"));

  RecordingSink finished;
  session.FinishCopyIn(finished);
  REQUIRE(!finished.ErrorSqlState().empty());
  REQUIRE(session.ExtendedFailed());

  RecordingSink synced;
  session.Sync(synced);
  REQUIRE_FALSE(session.ExtendedFailed());
}

TEST_CASE("an extended COPY from stdin that completes keeps the session out of the failed state",
          "[pgwire_session]") {
  ::hyleon::testing::OwnTempDirectoryDeployment deployment("hyleon-ext-copy-ok-state");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.ext_copy_ok_state (a INTEGER)"));
  const auto session_owner = StartSessionFor(deployment, "hyleon_ext_copy_ok_state_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "ext_copy_ok";
  parse.sql = "COPY hyleon.main.ext_copy_ok_state FROM STDIN (FORMAT csv)";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "ext_copy_ok_portal";
  bind.statement = parse.name;
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;
  RecordingSink started;
  session.Execute(execute, started);
  REQUIRE(started.ErrorSqlState().empty());
  REQUIRE(session.AppendCopyData("7\n"));

  RecordingSink finished;
  session.FinishCopyIn(finished);
  REQUIRE(finished.ErrorSqlState().empty());
  REQUIRE_FALSE(session.ExtendedFailed());
  REQUIRE((CountRows(deployment, "hyleon.main.ext_copy_ok_state") == 1));
  session.Sync(finished);
  REQUIRE((TextOf(session, "SELECT a FROM hyleon.main.ext_copy_ok_state") == "7"));
}

TEST_CASE("executing an extended COPY TO STDOUT portal twice emits the copy once",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.ext_copy_out_once (id INTEGER)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.ext_copy_out_once VALUES (1), (2)"));
  const auto session_owner = StartSessionFor(deployment, "hyleon_ext_copy_out_once_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "ext_copy_out_once";
  parse.sql = "COPY hyleon.main.ext_copy_out_once TO STDOUT (FORMAT csv)";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "ext_copy_out_once_portal";
  bind.statement = parse.name;
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;

  RecordingSink first;
  session.Execute(execute, first);
  session.Flush(first);
  REQUIRE(first.ErrorSqlState().empty());
  REQUIRE((first.MessageCount('H') == 1));
  REQUIRE((first.MessageCount('d') >= 1));
  REQUIRE((first.MessageCount('c') == 1));
  REQUIRE((first.CommandTag() == "COPY 2"));
  REQUIRE((first.CopyData() == "1\n2\n"));

  RecordingSink second;
  session.Execute(execute, second);
  session.Flush(second);
  REQUIRE(second.ErrorSqlState().empty());
  REQUIRE((second.MessageCount('H') == 0));
  REQUIRE((second.MessageCount('d') == 0));
  REQUIRE((second.MessageKinds() == "C"));
  REQUIRE((second.CommandTag() == "COPY 0"));
  session.Sync(second);
}

TEST_CASE("executing an extended COPY FROM STDIN portal twice starts the copy once",
          "[pgwire_session]") {
  ::hyleon::testing::OwnTempDirectoryDeployment deployment("hyleon-ext-copy-in-once");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.ext_copy_in_once (a INTEGER)"));
  const auto session_owner = StartSessionFor(deployment, "hyleon_ext_copy_in_once_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "ext_copy_in_once";
  parse.sql = "COPY hyleon.main.ext_copy_in_once FROM STDIN (FORMAT csv)";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());
  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "ext_copy_in_once_portal";
  bind.statement = parse.name;
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;

  RecordingSink first;
  session.Execute(execute, first);
  REQUIRE(first.ErrorSqlState().empty());
  REQUIRE(session.CopyInPending());
  REQUIRE(session.AppendCopyData("7\n"));
  RecordingSink finished;
  session.FinishCopyIn(finished);
  REQUIRE(finished.ErrorSqlState().empty());
  REQUIRE((CountRows(deployment, "hyleon.main.ext_copy_in_once") == 1));

  RecordingSink second;
  session.Execute(execute, second);
  session.Flush(second);
  REQUIRE(second.ErrorSqlState().empty());
  REQUIRE_FALSE(session.CopyInPending());
  REQUIRE((second.MessageCount('G') == 0));
  REQUIRE((second.MessageKinds() == "C"));
  REQUIRE((second.CommandTag() == "COPY 0"));
  REQUIRE((CountRows(deployment, "hyleon.main.ext_copy_in_once") == 1));
  session.Sync(second);
}

TEST_CASE("a statement that expands into several reports its empty result and keeps the session",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  REQUIRE(Run(deployment, "ATTACH ':memory:' AS expand_copy_target"));
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.expand_copy_source(id BIGINT, label VARCHAR)"));
  REQUIRE(Run(deployment,
              "INSERT INTO hyleon.main.expand_copy_source VALUES (1, 'alpha'), (2, 'beta')"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_expanding_copy_test");
  auto& session = *session_owner;

  RecordingSink copied;
  session.SimpleQuery("COPY FROM DATABASE hyleon TO expand_copy_target", copied);
  INFO(copied.ErrorMessage());
  REQUIRE(copied.ErrorSqlState().empty());
  REQUIRE((copied.MessageCount('T') == 1));
  REQUIRE((std::get<0>(copied.FirstField()) == "Success"));
  REQUIRE((std::get<1>(copied.FirstField()) == 16));
  REQUIRE((copied.MessageCount('D') == 0));
  REQUIRE((copied.CommandTag() == "PRAGMA"));
  REQUIRE((copied.MessageCount('Z') == 1));
  REQUIRE(
      (TextOf(session, "SELECT count(*) FROM expand_copy_target.main.expand_copy_source") == "2"));
  REQUIRE((TextOf(session,
                  "SELECT label FROM expand_copy_target.main.expand_copy_source ORDER BY id "
                  "LIMIT 1") == "alpha"));
}

TEST_CASE("a statement that expands into several fails as a statement error and keeps the session",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  REQUIRE(Run(deployment, "ATTACH ':memory:' AS expand_copy_target"));
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.expand_copy_source(id BIGINT)"));
  REQUIRE(Run(deployment, "CREATE TABLE expand_copy_target.main.expand_copy_source(id BIGINT)"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_expanding_copy_failure_test");
  auto& session = *session_owner;

  RecordingSink copied;
  session.SimpleQuery("COPY FROM DATABASE hyleon TO expand_copy_target", copied);
  INFO(copied.ErrorMessage());
  REQUIRE((copied.ErrorSqlState() == "42P07"));
  REQUIRE((copied.CommandTag().empty()));
  REQUIRE((copied.MessageCount('Z') == 1));
  REQUIRE((TextOf(session, "SELECT 7") == "7"));
}

TEST_CASE("extended protocol runs a statement that expands into several and keeps the session",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  REQUIRE(Run(deployment, "ATTACH ':memory:' AS expand_copy_target"));
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.expand_copy_source(id BIGINT, label VARCHAR)"));
  REQUIRE(Run(deployment,
              "INSERT INTO hyleon.main.expand_copy_source VALUES (1, 'alpha'), (2, 'beta')"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_expanding_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  RecordingSink executed;
  RunExtended(client, session, executed, "ext_expanding_copy",
              "COPY FROM DATABASE hyleon TO expand_copy_target");
  INFO(executed.ErrorMessage());
  REQUIRE(executed.ErrorSqlState().empty());
  REQUIRE((executed.MessageCount('D') == 0));
  REQUIRE((executed.CommandTag() == "PRAGMA"));
  REQUIRE((executed.MessageCount('Z') == 1));
  REQUIRE(
      (TextOf(session, "SELECT count(*) FROM expand_copy_target.main.expand_copy_source") == "2"));
}

TEST_CASE("a statement whose result columns are known only at execution is not described",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  REQUIRE(Run(deployment, "ATTACH ':memory:' AS expand_copy_target"));
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.expand_copy_source(id BIGINT)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.expand_copy_source VALUES (1), (2)"));

  const auto session_owner = StartSessionFor(deployment, "hyleon_deferred_describe_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "deferred_copy";
  parse.sql = "COPY FROM DATABASE hyleon TO expand_copy_target";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());

  ::hyleon::pgwire::DescribeMessage describe;
  describe.target = 'S';
  describe.name = parse.name;
  RecordingSink described;
  session.Describe(describe, described);
  INFO(described.ErrorMessage());
  REQUIRE((described.ErrorSqlState() == "0A000"));
  REQUIRE((described.MessageCount('T') == 0));
  REQUIRE((described.MessageCount('t') == 0));
  REQUIRE((described.MessageKinds() == "E"));

  RecordingSink synced;
  session.Sync(synced);
  REQUIRE(synced.ErrorSqlState().empty());

  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "deferred_copy_portal";
  bind.statement = parse.name;
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());

  ::hyleon::pgwire::DescribeMessage describe_portal;
  describe_portal.target = 'P';
  describe_portal.name = bind.portal;
  RecordingSink portal_described;
  session.Describe(describe_portal, portal_described);
  INFO(portal_described.ErrorMessage());
  REQUIRE((portal_described.ErrorSqlState() == "0A000"));
  REQUIRE((portal_described.MessageCount('T') == 0));
  REQUIRE((portal_described.MessageKinds() == "E"));

  RecordingSink recovered;
  session.Sync(recovered);
  REQUIRE(recovered.ErrorSqlState().empty());

  RecordingSink rebound;
  session.Bind(bind, rebound);
  REQUIRE(rebound.ErrorSqlState().empty());
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;
  RecordingSink executed;
  session.Execute(execute, executed);
  session.Sync(executed);
  INFO(executed.ErrorMessage());
  REQUIRE(executed.ErrorSqlState().empty());
  REQUIRE((executed.MessageCount('D') == 0));
  REQUIRE((executed.CommandTag() == "PRAGMA"));
  REQUIRE(
      (TextOf(session, "SELECT count(*) FROM expand_copy_target.main.expand_copy_source") == "2"));
}

TEST_CASE("extended protocol binds result formats before it knows the deferred column count",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_deferred_bind_test");
  auto& session = *session_owner;

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "deferred_select";
  parse.sql = "SELECT $1 AS n, $2 AS s";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());

  ::hyleon::pgwire::ParamValue number;
  number.format = ::hyleon::pgwire::kFormatText;
  number.data = "5";
  ::hyleon::pgwire::ParamValue text;
  text.format = ::hyleon::pgwire::kFormatText;
  text.data = "answer";

  ::hyleon::pgwire::BindMessage bind;
  bind.portal = "deferred_select_portal";
  bind.statement = parse.name;
  bind.params = {number, text};
  bind.result_formats = {::hyleon::pgwire::kFormatText, ::hyleon::pgwire::kFormatText};
  RecordingSink bound;
  session.Bind(bind, bound);
  INFO(bound.ErrorMessage());
  REQUIRE(bound.ErrorSqlState().empty());
  REQUIRE((bound.MessageCount('2') == 1));

  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;
  RecordingSink executed;
  session.Execute(execute, executed);
  session.Sync(executed);
  INFO(executed.ErrorMessage());
  REQUIRE(executed.ErrorSqlState().empty());
  REQUIRE((executed.MessageCount('D') == 1));
  REQUIRE((executed.CommandTag() == "SELECT 1"));
  REQUIRE((executed.FirstColumnValues() == std::vector<std::optional<std::string>>{"5"}));

  ::hyleon::pgwire::BindMessage mismatched;
  mismatched.portal = "deferred_select_mismatched";
  mismatched.statement = parse.name;
  mismatched.params = {number, text};
  mismatched.result_formats = {::hyleon::pgwire::kFormatText, ::hyleon::pgwire::kFormatText,
                               ::hyleon::pgwire::kFormatText};
  RecordingSink mismatched_bound;
  session.Bind(mismatched, mismatched_bound);
  REQUIRE(mismatched_bound.ErrorSqlState().empty());

  ::hyleon::pgwire::ExecuteMessage mismatched_execute;
  mismatched_execute.portal = mismatched.portal;
  RecordingSink refused;
  session.Execute(mismatched_execute, refused);
  session.Sync(refused);
  INFO(refused.ErrorMessage());
  REQUIRE((refused.ErrorSqlState() == "08P01"));
  REQUIRE((refused.ErrorMessage() == "bind message has 3 result formats but query has 2 columns"));
  REQUIRE((refused.MessageCount('D') == 0));
  REQUIRE((refused.MessageCount('Z') == 1));
}

namespace {

void RequireCheckpointRefused(::hyleon::pgwire::Session& session, const char* sql) {
  RecordingSink refused;
  session.SimpleQuery(sql, refused);
  INFO(sql);
  REQUIRE((refused.ErrorSqlState() == "0A000"));
  REQUIRE((refused.ErrorMessage().find("CHECKPOINT") != std::string::npos));
}

void RequireCheckpointTargetAlive(::hyleon::pgwire::Session& session) {
  REQUIRE((TextOf(session, "SELECT count(*) FROM hyleon.main.checkpoint_refusal_target") == "1"));
}

}

TEST_CASE("a checkpoint maintenance statement is refused and leaves the database alive",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_checkpoint_refusal_test");
  auto& session = *session_owner;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.checkpoint_refusal_target (id BIGINT)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.checkpoint_refusal_target VALUES (1)"));

  for (const char* const sql :
       {"CHECKPOINT", "CHECKPOINT hyleon", "CALL checkpoint()", "CALL force_checkpoint()",
        "PRAGMA force_checkpoint", "SELECT * FROM checkpoint()"}) {
    RequireCheckpointRefused(session, sql);
  }
  RequireCheckpointTargetAlive(session);

  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "checkpoint_stmt";
  parse.sql = "CHECKPOINT";
  RecordingSink parsed;
  session.Parse(parse, parsed);
  INFO(parsed.ErrorMessage());
  REQUIRE((parsed.ErrorSqlState() == "0A000"));
  REQUIRE((parsed.MessageKinds() == "E"));
  RecordingSink synced;
  session.Sync(synced);
  REQUIRE(synced.ErrorSqlState().empty());
  RequireCheckpointTargetAlive(session);
}

TEST_CASE("a checkpoint hidden inside a query or a view is refused and leaves the database alive",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_checkpoint_hidden_test");
  auto& session = *session_owner;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.cp_hidden_target (id BIGINT)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.cp_hidden_target VALUES (1)"));

  const std::string table = "hyleon.main.cp_hidden_target";
  const std::vector<std::string> refused = {
      "INSERT INTO " + table + " SELECT * FROM checkpoint()",
      "CREATE TABLE hyleon.main.cp_hidden_copy AS SELECT * FROM checkpoint()",
      "WITH c AS (SELECT * FROM checkpoint()) SELECT * FROM c",
      "SELECT (SELECT count(*) FROM checkpoint())",
      "SELECT 1 WHERE EXISTS (SELECT * FROM checkpoint())",
      "SELECT * FROM " + table + ", checkpoint()",
      "SELECT * FROM " + table + " LIMIT (SELECT count(*) FROM checkpoint())",
      "SELECT * FROM " + table + " WHERE id IN (SELECT count(*) FROM checkpoint())",
      "SELECT * FROM " + table + " JOIN checkpoint() ON true",
      "COPY (SELECT * FROM checkpoint()) TO stdout",
      "EXPLAIN ANALYZE SELECT * FROM checkpoint()",
      "UPDATE " + table + " SET id = (SELECT count(*) FROM checkpoint())",
      "DELETE FROM " + table + " WHERE id IN (SELECT * FROM checkpoint())",
      "MERGE INTO " + table +
          " USING (SELECT * FROM checkpoint()) s ON true WHEN MATCHED THEN DELETE",
      "PREPARE checkpoint_hidden_stmt AS SELECT * FROM checkpoint()",
      "CREATE VIEW hyleon.main.cp_hidden_view AS SELECT * FROM checkpoint()",
  };
  for (const std::string& sql : refused) {
    INFO(sql);
    RecordingSink refused_sink;
    session.SimpleQuery(sql, refused_sink);
    REQUIRE((refused_sink.ErrorSqlState() == "0A000"));
    REQUIRE((refused_sink.ErrorMessage().find("CHECKPOINT") != std::string::npos));
  }
  REQUIRE((TextOf(session, "SELECT count(*) FROM " + table) == "1"));

  const std::string macro = "CREATE MACRO cp_hidden_macro() AS TABLE SELECT * FROM checkpoint()";
  RecordingSink created;
  session.SimpleQuery(macro, created);
  REQUIRE(created.ErrorSqlState().empty());
  RecordingSink called;
  session.SimpleQuery("SELECT * FROM cp_hidden_macro()", called);
  REQUIRE((called.ErrorSqlState() == "0A000"));
  REQUIRE((TextOf(session, "SELECT count(*) FROM " + table) == "1"));
}

TEST_CASE("extended protocol refuses a negative Execute row limit without running the portal",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_negative_max_rows_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("neg_rows", "SELECT 1 AS a UNION ALL SELECT 2").empty());
  for (const int32_t max_rows : {-1, std::numeric_limits<int32_t>::min()}) {
    INFO("max_rows: " << max_rows);
    REQUIRE(client.Bind("neg_rows_portal", "neg_rows").empty());
    const ExecuteWithLimit refused = ExecutePortalLimited(session, "neg_rows_portal", max_rows);
    REQUIRE((refused.sqlstate == "08P01"));
    REQUIRE((refused.kinds.find('D') == std::string::npos));
    REQUIRE((refused.kinds.find('C') == std::string::npos));
    REQUIRE((refused.kinds.find('s') == std::string::npos));
    RecordingSink synced;
    session.Sync(synced);
    REQUIRE(synced.ErrorSqlState().empty());
  }

  REQUIRE(client.Bind("neg_rows_portal", "neg_rows").empty());
  const ExecuteWithLimit zero = ExecutePortalLimited(session, "neg_rows_portal", 0);
  REQUIRE((zero.sqlstate.empty()));
  REQUIRE((zero.values == std::vector<std::optional<std::string>>{"1", "2"}));
  REQUIRE((zero.kinds == "DDC"));

  REQUIRE(client.Parse("neg_rows_pair", "SELECT 1 AS a UNION ALL SELECT 2").empty());
  REQUIRE(client.Bind("neg_rows_pair_portal", "neg_rows_pair").empty());
  const ExecuteWithLimit one = ExecutePortalLimited(session, "neg_rows_pair_portal", 1);
  REQUIRE((one.sqlstate.empty()));
  REQUIRE((one.values == std::vector<std::optional<std::string>>{"1"}));
  REQUIRE((one.kinds == "Ds"));
}

TEST_CASE("a failed transaction refuses Execute before the negative row limit",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner =
      StartSessionFor(deployment, "hyleon_extended_failed_tx_negative_rows_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("failed_tx_negative_rows", "SELECT 1 AS a").empty());
  REQUIRE(client.Bind("failed_tx_negative_rows_portal", "failed_tx_negative_rows").empty());

  RecordingSink begin_sink;
  session.SimpleQuery("BEGIN", begin_sink);
  REQUIRE(begin_sink.ErrorSqlState().empty());

  RecordingSink failed;
  session.SimpleQuery("SELECT * FROM no_such_table_failed_tx_negative_rows", failed);
  REQUIRE((failed.ErrorSqlState() == "42P01"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  const ExecuteWithLimit refused =
      ExecutePortalLimited(session, "failed_tx_negative_rows_portal", -1);
  REQUIRE((refused.sqlstate == "25P02"));
  REQUIRE((refused.kinds.find('D') == std::string::npos));
  REQUIRE((refused.kinds.find('C') == std::string::npos));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  RecordingSink rollback_sink;
  session.SimpleQuery("ROLLBACK", rollback_sink);
  REQUIRE(rollback_sink.ErrorSqlState().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));

  REQUIRE(client.Parse("failed_tx_negative_rows_after", "SELECT 1 AS a").empty());
  REQUIRE(
      client.Bind("failed_tx_negative_rows_after_portal", "failed_tx_negative_rows_after").empty());
  const ExecuteWithLimit after_rollback =
      ExecutePortalLimited(session, "failed_tx_negative_rows_after_portal", -1);
  REQUIRE((after_rollback.sqlstate == "08P01"));
}

TEST_CASE("extended protocol Bind is refused inside a failed transaction", "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_bind_failed_tx_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("failed_tx_stmt", "SELECT 1 AS a").empty());
  REQUIRE(client.Bind("failed_tx_portal", "failed_tx_stmt").empty());

  RecordingSink begin_sink;
  session.SimpleQuery("BEGIN", begin_sink);
  REQUIRE(begin_sink.ErrorSqlState().empty());

  RecordingSink failed;
  session.SimpleQuery("SELECT * FROM no_such_table_failed_tx", failed);
  REQUIRE((failed.ErrorSqlState() == "42P01"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  const std::string rebound = [&] {
    ::hyleon::pgwire::BindMessage bind_message;
    bind_message.portal = "failed_tx_portal";
    bind_message.statement = "failed_tx_stmt";
    RecordingSink rebind_sink;
    session.Bind(bind_message, rebind_sink);
    INFO("rebind in failed transaction: " << rebind_sink.ErrorMessage());
    return rebind_sink.ErrorSqlState();
  }();
  REQUIRE((rebound == "25P02"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  const ExecuteWithLimit executed = ExecutePortalLimited(session, "failed_tx_portal", 1);
  REQUIRE((executed.sqlstate == "25P02"));
  REQUIRE((executed.kinds.find('D') == std::string::npos));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  RecordingSink rollback_sink;
  session.SimpleQuery("ROLLBACK", rollback_sink);
  REQUIRE(rollback_sink.ErrorSqlState().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));

  REQUIRE(client.Parse("failed_tx_stmt_after", "SELECT 1 AS a").empty());
  REQUIRE(client.Bind("failed_tx_portal", "failed_tx_stmt_after").empty());
  const ExecuteWithLimit resumed = ExecutePortalLimited(session, "failed_tx_portal", 0);
  REQUIRE((resumed.sqlstate.empty()));
  REQUIRE((resumed.values == std::vector<std::optional<std::string>>{"1"}));
  REQUIRE((resumed.kinds == "DC"));
}

TEST_CASE("extended protocol messages other than Execute are refused inside a failed transaction",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner = StartSessionFor(deployment, "hyleon_extended_failed_tx_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client.Parse("failed_tx_seed", "SELECT 1 AS a").empty());
  REQUIRE(client.Bind("failed_tx_seed_portal", "failed_tx_seed").empty());

  RecordingSink begin_sink;
  session.SimpleQuery("BEGIN", begin_sink);
  REQUIRE(begin_sink.ErrorSqlState().empty());

  RecordingSink failed;
  session.SimpleQuery("SELECT * FROM no_such_table_failed_tx_extended", failed);
  REQUIRE((failed.ErrorSqlState() == "42P01"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  const std::string parsed = client.Parse("failed_tx_parsed", "SELECT 2 AS b");
  REQUIRE((parsed == "25P02"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  const auto described_statement = [&session] {
    ::hyleon::pgwire::DescribeMessage message;
    message.target = 'S';
    message.name = "failed_tx_seed";
    RecordingSink sink;
    session.Describe(message, sink);
    return sink.ErrorSqlState();
  }();
  REQUIRE((described_statement == "25P02"));

  const auto described_portal = client.DescribePortal("failed_tx_seed_portal");
  REQUIRE((described_portal.sqlstate == "25P02"));
  REQUIRE((described_portal.row_descriptions == 0));

  const auto closed = [&session] {
    ::hyleon::pgwire::CloseMessage message;
    message.target = 'P';
    message.name = "failed_tx_seed_portal";
    RecordingSink sink;
    session.CloseObject(message, sink);
    return sink.ErrorSqlState();
  }();
  REQUIRE((closed == "25P02"));

  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));

  RecordingSink rollback_sink;
  session.SimpleQuery("ROLLBACK", rollback_sink);
  REQUIRE(rollback_sink.ErrorSqlState().empty());
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));

  REQUIRE(client.Parse("failed_tx_recovered", "SELECT 1 AS a").empty());
  REQUIRE(client.Bind("failed_tx_recovered_portal", "failed_tx_recovered").empty());
  const ExecuteWithLimit recovered = ExecutePortalLimited(session, "failed_tx_recovered_portal", 0);
  REQUIRE((recovered.sqlstate.empty()));
  REQUIRE((recovered.values == std::vector<std::optional<std::string>>{"1"}));
}

TEST_CASE("a portal that failed cannot report command complete on a later execute",
          "[pgwire_session]") {
  const CatalogDeployment deployment;
  const auto session_owner =
      StartSessionFor(deployment, "hyleon_extended_failed_portal_complete_test");
  auto& session = *session_owner;
  ExtendedClient client(session);

  REQUIRE(client
              .Parse("failed_portal_complete",
                     "SELECT i FROM range(10) t(i) WHERE CAST(CASE WHEN i = 3 THEN 'x' "
                     "ELSE i::VARCHAR END AS INTEGER) > 0")
              .empty());
  REQUIRE(client.Bind("failed_portal_complete_portal", "failed_portal_complete").empty());
  const ExecuteWithLimit first = ExecutePortalLimited(session, "failed_portal_complete_portal", 0);
  REQUIRE((first.sqlstate == "22P02"));
  REQUIRE((first.kinds.find('C') == std::string::npos));

  const ExecuteWithLimit after = ExecutePortalLimited(session, "failed_portal_complete_portal", 0);
  CAPTURE(after.sqlstate, after.kinds, after.values);
  REQUIRE((after.sqlstate == "34000"));
  REQUIRE((after.kinds.find('C') == std::string::npos));
  REQUIRE((after.kinds == "E"));
}
