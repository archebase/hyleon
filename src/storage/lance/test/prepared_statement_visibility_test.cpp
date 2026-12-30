#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "lance_test_support.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::pgwire;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::pgwire::BindMessage;
using ::hyleon::pgwire::Buffer;
using ::hyleon::pgwire::ExecuteMessage;
using ::hyleon::pgwire::MessageSink;
using ::hyleon::pgwire::ParseMessage;
using ::hyleon::pgwire::Session;
using ::hyleon::pgwire::SessionOptions;
using ::hyleon::testing::ExecuteSql;
using ::hyleon::testing::SqlLiteral;

std::string Joined(const std::vector<std::string>& values) {
  std::string out;
  for (const auto& value : values) {
    out += value;
    out.push_back(';');
  }
  return out;
}

class CaptureSink final : public MessageSink {
public:
  void Send(Buffer& messages) override {
    sent += messages.Data();
    messages.Clear();
  }

  void Reset() {
    sent.clear();
  }

  [[nodiscard]] std::vector<std::string> Values() const {
    std::vector<std::string> values;
    std::size_t position = 0;
    while (position + 5 <= sent.size()) {
      const char kind = sent[position];
      const auto length = ReadInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent.size()) {
        break;
      }
      const std::string payload = sent.substr(position + 5, static_cast<std::size_t>(length) - 4);
      position += 1 + static_cast<std::size_t>(length);
      if (kind != 'D' || payload.size() < 6) {
        continue;
      }
      const auto field_length =
          static_cast<int32_t>(::hyleon::pgwire::ReadBigEndianUInt32(payload, 2));
      if (field_length < 0 || payload.size() < 6 + static_cast<std::size_t>(field_length)) {
        values.emplace_back();
        continue;
      }
      values.push_back(payload.substr(6, static_cast<std::size_t>(field_length)));
    }
    return values;
  }

  [[nodiscard]] std::string ErrorSqlState() const {
    return FieldOfMessage('E', 'C');
  }

  std::string sent;

private:
  [[nodiscard]] int32_t ReadInt32(std::size_t at) const {
    return static_cast<int32_t>(::hyleon::pgwire::ReadBigEndianUInt32(sent, at));
  }

  [[nodiscard]] std::string FieldOfMessage(char kind_wanted, char field_wanted) const {
    std::size_t position = 0;
    while (position + 5 <= sent.size()) {
      const char kind = sent[position];
      const auto length = ReadInt32(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > sent.size()) {
        break;
      }
      const std::string payload = sent.substr(position + 5, static_cast<std::size_t>(length) - 4);
      position += 1 + static_cast<std::size_t>(length);
      if (kind != kind_wanted) {
        continue;
      }
      std::size_t field_position = 0;
      while (field_position < payload.size() && payload[field_position] != '\0') {
        const char code = payload[field_position++];
        const auto end = payload.find('\0', field_position);
        if (end == std::string::npos) {
          return {};
        }
        if (code == field_wanted) {
          return payload.substr(field_position, end - field_position);
        }
        field_position = end + 1;
      }
    }
    return {};
  }
};

class VisibilityClient {
public:
  VisibilityClient(Session& session, CaptureSink& sink) : session_(&session), sink_(&sink) {}

  std::string Parse(const std::string& name, const std::string& sql) {
    sink_->Reset();
    ParseMessage message;
    message.name = name;
    message.sql = sql;
    session_->Parse(message, *sink_);
    return sink_->ErrorSqlState();
  }

  std::string Bind(const std::string& portal, const std::string& statement) {
    sink_->Reset();
    BindMessage message;
    message.portal = portal;
    message.statement = statement;
    session_->Bind(message, *sink_);
    return sink_->ErrorSqlState();
  }

  std::string Execute(const std::string& portal) {
    sink_->Reset();
    ExecuteMessage message;
    message.portal = portal;
    session_->Execute(message, *sink_);
    session_->Sync(*sink_);
    return sink_->ErrorSqlState();
  }

private:
  Session* session_;
  CaptureSink* sink_;
};

std::filesystem::path ResetDirectory(const std::string& name) {
  auto directory = std::filesystem::temp_directory_path() / "hyleon_prepared_visibility" / name;
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  std::filesystem::create_directories(directory, error);
  return directory;
}

std::unique_ptr<Session> StartSession(const duckdb::shared_ptr<duckdb::DuckDB>& database,
                                      const std::string& catalog, CaptureSink& sink) {
  SessionOptions options;
  options.catalog = catalog;
  options.user = "hyleon";
  options.timezone = "UTC";
  auto session = std::make_unique<Session>(database, options);
  REQUIRE((session->Start("prepared_visibility", sink)));
  return session;
}

struct VisibilityFixture {
  explicit VisibilityFixture(const std::string& name) : directory(ResetDirectory(name)) {
    database = duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr, &config);
    database->LoadStaticExtension<duckdb::HyleonExtension>();
    connection = std::make_unique<duckdb::Connection>(*database);
    ExecuteSql(*connection, "SET active_grammar_extensions = ['hyleon']");
    ExecuteSql(*connection, "SET hyleon_metadata_backend = 'duckdb'");
    ExecuteSql(*connection, "SET hyleon_metadata_path = " +
                                SqlLiteral((directory / "metadata.duckdb").string()));
    ExecuteSql(*connection,
               "CREATE DATABASE vis_db LOCATION " + SqlLiteral((directory / "lake").string()));
    ExecuteSql(*connection, "CREATE TABLE vis_db.public.t (id BIGINT)");
    ExecuteSql(*connection, "INSERT INTO vis_db.public.t VALUES (1), (2)");
  }

  void PeerInsert(int64_t id) const {
    duckdb::Connection peer(*database);
    std::string sql = "INSERT INTO vis_db.public.t VALUES (";
    sql.append(std::to_string(id));
    sql.append(")");
    ExecuteSql(peer, sql);
  }

  duckdb::shared_ptr<duckdb::DuckDB> database;
  std::filesystem::path directory;
  duckdb::DBConfig config;
  std::unique_ptr<duckdb::Connection> connection;
};

}

TEST_CASE("an extended protocol count sees a process-external append",
          "[session_prepared_visibility]") {
  VisibilityFixture const fixture("extended_external_append");
  CaptureSink sink;
  auto session = StartSession(fixture.database, "vis_db", sink);
  VisibilityClient client(*session, sink);

  REQUIRE((client.Parse("s_count", "SELECT count(*) FROM vis_db.public.t").empty()));
  REQUIRE((client.Bind("p_first", "s_count").empty()));
  REQUIRE((client.Execute("p_first").empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"2"}));

  fixture.PeerInsert(3);

  REQUIRE((client.Bind("p_second", "s_count").empty()));
  REQUIRE((client.Execute("p_second").empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"3"}));
}

TEST_CASE("a count prepared by SQL PREPARE sees a process-external append",
          "[session_prepared_visibility]") {
  VisibilityFixture const fixture("sql_prepare_external_append");
  CaptureSink sink;
  auto session = StartSession(fixture.database, "vis_db", sink);

  session->SimpleQuery("PREPARE c AS SELECT count(*) FROM vis_db.public.t", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  sink.Reset();
  session->SimpleQuery("EXECUTE c", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"2"}));

  fixture.PeerInsert(3);

  sink.Reset();
  session->SimpleQuery("EXECUTE c", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"3"}));
}

TEST_CASE("a scan prepared by SQL PREPARE sees a write on the same connection",
          "[session_prepared_visibility]") {
  VisibilityFixture const fixture("sql_prepare_same_connection_write");
  CaptureSink sink;
  auto session = StartSession(fixture.database, "vis_db", sink);

  session->SimpleQuery("PREPARE s AS SELECT id FROM vis_db.public.t ORDER BY id", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  sink.Reset();
  session->SimpleQuery("EXECUTE s", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"1", "2"}));

  sink.Reset();
  session->SimpleQuery("INSERT INTO vis_db.public.t VALUES (3)", sink);
  REQUIRE((sink.ErrorSqlState().empty()));

  sink.Reset();
  session->SimpleQuery("EXECUTE s", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"1", "2", "3"}));
}

TEST_CASE("a vector search prepared by SQL PREPARE sees an appended row",
          "[session_prepared_visibility]") {
  VisibilityFixture fixture("sql_prepare_vector_search");
  const auto dataset = SqlLiteral((fixture.directory / "search.lance").string());
  ExecuteSql(*fixture.connection,
             "COPY (SELECT 1::BIGINT AS id, [0.0, 0.0, 0.0, 0.0]::FLOAT[4] AS vec,"
             " 'puppy one'::VARCHAR AS text"
             " UNION ALL SELECT 2::BIGINT, [1.0, 0.0, 0.0, 0.0]::FLOAT[4], 'kitten two'::VARCHAR"
             " UNION ALL SELECT 3::BIGINT, [0.0, 1.0, 0.0, 0.0]::FLOAT[4], 'puppy three'::VARCHAR)"
             " TO " +
                 dataset + " (FORMAT lance, mode 'overwrite')");
  CaptureSink sink;
  auto session = StartSession(fixture.database, "vis_db", sink);

  session->SimpleQuery("PREPARE vs AS SELECT id FROM lance_vector_search(" + dataset +
                           ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 2, use_index = false)"
                           " ORDER BY id",
                       sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  sink.Reset();
  session->SimpleQuery("EXECUTE vs", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"1", "2"}));

  ExecuteSql(*fixture.connection,
             "COPY (SELECT 4::BIGINT AS id, [0.0, 0.0, 0.0, 0.0]::FLOAT[4] AS vec,"
             " 'puppy four'::VARCHAR AS text)"
             " TO " +
                 dataset + " (FORMAT lance, mode 'append')");

  sink.Reset();
  session->SimpleQuery("EXECUTE vs", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"1", "4"}));
}

TEST_CASE("an fts search prepared by SQL PREPARE sees an appended row",
          "[session_prepared_visibility]") {
  VisibilityFixture fixture("sql_prepare_fts_search");
  const auto dataset = SqlLiteral((fixture.directory / "search.lance").string());
  ExecuteSql(*fixture.connection,
             "COPY (SELECT 1::BIGINT AS id, 'puppy one'::VARCHAR AS text"
             " UNION ALL SELECT 2::BIGINT, 'kitten two'::VARCHAR"
             " UNION ALL SELECT 3::BIGINT, 'puppy three'::VARCHAR)"
             " TO " +
                 dataset + " (FORMAT lance, mode 'overwrite')");
  CaptureSink sink;
  auto session = StartSession(fixture.database, "vis_db", sink);

  session->SimpleQuery("PREPARE fs AS SELECT id FROM lance_fts(" + dataset +
                           ", 'text', 'puppy', k = 10) ORDER BY id",
                       sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  sink.Reset();
  session->SimpleQuery("EXECUTE fs", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"1", "3"}));

  ExecuteSql(*fixture.connection,
             "COPY (SELECT 4::BIGINT AS id, 'puppy four'::VARCHAR AS text) TO " + dataset +
                 " (FORMAT lance, mode 'append')");

  sink.Reset();
  session->SimpleQuery("EXECUTE fs", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"1", "3", "4"}));
}

TEST_CASE("an extended protocol count prepared before a same-connection write sees the new version",
          "[session_prepared_visibility]") {
  VisibilityFixture const fixture("extended_same_connection_write");
  CaptureSink sink;
  auto session = StartSession(fixture.database, "vis_db", sink);
  VisibilityClient client(*session, sink);

  REQUIRE((client.Parse("s_count", "SELECT count(*) FROM vis_db.public.t").empty()));
  REQUIRE((client.Bind("p_first", "s_count").empty()));
  REQUIRE((client.Execute("p_first").empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"2"}));

  sink.Reset();
  session->SimpleQuery("INSERT INTO vis_db.public.t VALUES (3)", sink);
  REQUIRE((sink.ErrorSqlState().empty()));

  REQUIRE((client.Bind("p_second", "s_count").empty()));
  REQUIRE((client.Execute("p_second").empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"3"}));
}

TEST_CASE("a hybrid search prepared by SQL PREPARE sees an appended row",
          "[session_prepared_visibility]") {
  VisibilityFixture fixture("sql_prepare_hybrid_search");
  const auto dataset = SqlLiteral((fixture.directory / "search.lance").string());
  ExecuteSql(*fixture.connection,
             "COPY (SELECT 1::BIGINT AS id, [0.0, 0.0, 0.0, 0.0]::FLOAT[4] AS vec,"
             " 'puppy one'::VARCHAR AS text"
             " UNION ALL SELECT 2::BIGINT, [1.0, 0.0, 0.0, 0.0]::FLOAT[4], 'kitten two'::VARCHAR"
             " UNION ALL SELECT 3::BIGINT, [0.0, 1.0, 0.0, 0.0]::FLOAT[4], 'puppy three'::VARCHAR)"
             " TO " +
                 dataset + " (FORMAT lance, mode 'overwrite')");
  CaptureSink sink;
  auto session = StartSession(fixture.database, "vis_db", sink);

  session->SimpleQuery("PREPARE hs AS SELECT id FROM lance_hybrid_search(" + dataset +
                           ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy', k = 2,"
                           " use_index = false) ORDER BY id",
                       sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  sink.Reset();
  session->SimpleQuery("EXECUTE hs", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  INFO(Joined(sink.Values()));
  REQUIRE((sink.Values() == std::vector<std::string>{"1", "3"}));

  ExecuteSql(*fixture.connection,
             "COPY (SELECT 4::BIGINT AS id, [0.0, 0.0, 0.0, 0.0]::FLOAT[4] AS vec,"
             " 'puppy four'::VARCHAR AS text)"
             " TO " +
                 dataset + " (FORMAT lance, mode 'append')");

  sink.Reset();
  session->SimpleQuery("EXECUTE hs", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  const auto values = sink.Values();
  INFO(Joined(values));
  REQUIRE((std::find(values.begin(), values.end(), "4") != values.end()));
}
