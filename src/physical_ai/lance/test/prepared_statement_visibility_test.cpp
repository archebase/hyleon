#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "lance_metadata_store.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/buffer.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/session.hpp"
#include "physical_ai/lance/test/lance_test_support.hpp"
#include "physical_ai_extension.hpp"
#include "test_support/test_helpers.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace {

using hyleon::pgwire::BindMessage;
using hyleon::pgwire::Buffer;
using hyleon::pgwire::ExecuteMessage;
using hyleon::pgwire::MessageSink;
using hyleon::pgwire::ParseMessage;
using hyleon::pgwire::Session;
using hyleon::pgwire::SessionOptions;
using hyleon::testing::ExecuteSql;
using hyleon::testing::SqlLiteral;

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
          static_cast<int32_t>(hyleon::pgwire::ReadBigEndianUInt32(payload, 2));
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
    return static_cast<int32_t>(hyleon::pgwire::ReadBigEndianUInt32(sent, at));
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
    database->LoadStaticExtension<duckdb::PhysicalAiExtension>();
    connection = std::make_unique<duckdb::Connection>(*database);
    ExecuteSql(*connection, "SET active_grammar_extensions = ['physical_ai']");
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

struct PreparedAuthFixture : VisibilityFixture {
  explicit PreparedAuthFixture(const std::string& name) : VisibilityFixture(name) {
    ExecuteSql(*connection, "SET GLOBAL hyleon_metadata_backend = 'duckdb'");
    ExecuteSql(*connection, "SET GLOBAL hyleon_metadata_path = " +
                                SqlLiteral((directory / "metadata.duckdb").string()));
  }

  hyleon::metadata::MetadataStore& Store() {
    return duckdb::GetMetadataStore(*connection->context);
  }

  int64_t TableId() {
    hyleon::metadata::ResolvedTableEntry resolved;
    REQUIRE((hyleon::metadata::ResolveCatalogTable(Store(), "vis_db", "public", "t", resolved)));
    return resolved.table.id;
  }
};

hyleon::metadata::RoleInfo CreateRole(hyleon::metadata::MetadataStore& store,
                                      const std::string& name, bool superuser = false) {
  hyleon::metadata::RoleInfo role;
  role.name = name;
  role.superuser = superuser;
  role.can_login = true;
  REQUIRE((store.CreateRole(role) == hyleon::metadata::WriteResult::Changed));
  REQUIRE((role.id > 0));
  return role;
}

void GrantTablePrivilege(hyleon::metadata::MetadataStore& store, int64_t table_id, int64_t role_id,
                         const std::string& privilege, int64_t grantor_id) {
  hyleon::metadata::PrivilegeInfo info;
  info.object_type = "table";
  info.object_id = table_id;
  info.role_id = role_id;
  info.privilege = privilege;
  info.grantor_id = grantor_id;
  REQUIRE((store.GrantPrivilege(info) == hyleon::metadata::WriteResult::Changed));
}

std::unique_ptr<Session> StartRoleSession(const duckdb::shared_ptr<duckdb::DuckDB>& database,
                                          const std::string& catalog, const std::string& user,
                                          int64_t role_id, bool superuser, CaptureSink& sink) {
  SessionOptions options;
  options.catalog = catalog;
  options.user = user;
  options.role_id = role_id;
  options.superuser = superuser;
  options.timezone = "UTC";
  auto session = std::make_unique<Session>(database, options);
  REQUIRE((session->Start("prepared_auth", sink)));
  return session;
}

}  // namespace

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
             " UNION ALL SELECT 2::BIGINT, [1.0, 0.0, 0.0, 0.0]::FLOAT[4], 'kitten "
             "two'::VARCHAR"
             " UNION ALL SELECT 3::BIGINT, [0.0, 1.0, 0.0, 0.0]::FLOAT[4], 'puppy "
             "three'::VARCHAR)"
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
             " UNION ALL SELECT 2::BIGINT, [1.0, 0.0, 0.0, 0.0]::FLOAT[4], 'kitten "
             "two'::VARCHAR"
             " UNION ALL SELECT 3::BIGINT, [0.0, 1.0, 0.0, 0.0]::FLOAT[4], 'puppy "
             "three'::VARCHAR)"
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

TEST_CASE("a prepared SELECT is refused after SELECT is revoked", "[session_prepared_visibility]") {
  PreparedAuthFixture fixture("prepared_auth_select");
  auto& store = fixture.Store();
  auto admin = CreateRole(store, "auth_admin", true);
  auto reader = CreateRole(store, "auth_reader");
  const int64_t table_id = fixture.TableId();
  GrantTablePrivilege(store, table_id, reader.id, "SELECT", admin.id);

  CaptureSink sink;
  auto session =
      StartRoleSession(fixture.database, "vis_db", "auth_reader", reader.id, false, sink);
  VisibilityClient client(*session, sink);

  REQUIRE((client.Parse("s_select", "SELECT id FROM vis_db.public.t ORDER BY id").empty()));
  REQUIRE((client.Bind("p_before", "s_select").empty()));
  REQUIRE((client.Execute("p_before").empty()));
  REQUIRE((sink.Values() == std::vector<std::string>{"1", "2"}));

  REQUIRE((store.RevokePrivilege("table", table_id, reader.id, "SELECT") ==
           hyleon::metadata::WriteResult::Changed));

  REQUIRE((client.Bind("p_after", "s_select").empty()));
  REQUIRE((client.Execute("p_after") == "42501"));
}

TEST_CASE("a prepared count is refused after SELECT is revoked", "[session_prepared_visibility]") {
  PreparedAuthFixture fixture("prepared_auth_count");
  auto& store = fixture.Store();
  auto admin = CreateRole(store, "auth_admin", true);
  auto reader = CreateRole(store, "auth_reader");
  const int64_t table_id = fixture.TableId();
  GrantTablePrivilege(store, table_id, reader.id, "SELECT", admin.id);

  CaptureSink sink;
  auto session =
      StartRoleSession(fixture.database, "vis_db", "auth_reader", reader.id, false, sink);
  VisibilityClient client(*session, sink);

  REQUIRE((client.Parse("s_count", "SELECT count(*) FROM vis_db.public.t").empty()));
  REQUIRE((client.Bind("p_before", "s_count").empty()));
  REQUIRE((client.Execute("p_before").empty()));
  REQUIRE((sink.Values() == std::vector<std::string>{"2"}));

  REQUIRE((store.RevokePrivilege("table", table_id, reader.id, "SELECT") ==
           hyleon::metadata::WriteResult::Changed));

  REQUIRE((client.Bind("p_after", "s_count").empty()));
  REQUIRE((client.Execute("p_after") == "42501"));
}

TEST_CASE("prepared writes are refused after their privileges are revoked",
          "[session_prepared_visibility]") {
  PreparedAuthFixture fixture("prepared_auth_write");
  auto& store = fixture.Store();
  auto admin = CreateRole(store, "auth_admin", true);
  auto writer = CreateRole(store, "auth_writer");
  const int64_t table_id = fixture.TableId();
  for (const char* privilege : {"SELECT", "INSERT", "UPDATE", "DELETE"}) {
    GrantTablePrivilege(store, table_id, writer.id, privilege, admin.id);
  }

  CaptureSink sink;
  auto session =
      StartRoleSession(fixture.database, "vis_db", "auth_writer", writer.id, false, sink);
  VisibilityClient client(*session, sink);

  REQUIRE((client.Parse("s_insert", "INSERT INTO vis_db.public.t VALUES (3)").empty()));
  REQUIRE((client.Parse("s_update", "UPDATE vis_db.public.t SET id = 10 WHERE id = 1").empty()));
  REQUIRE((client.Parse("s_delete", "DELETE FROM vis_db.public.t WHERE id = 2").empty()));
  REQUIRE((client.Bind("p_insert", "s_insert").empty()));
  REQUIRE((client.Bind("p_update", "s_update").empty()));
  REQUIRE((client.Bind("p_delete", "s_delete").empty()));

  for (const char* privilege : {"INSERT", "UPDATE", "DELETE"}) {
    REQUIRE((store.RevokePrivilege("table", table_id, writer.id, privilege) ==
             hyleon::metadata::WriteResult::Changed));
  }

  REQUIRE((client.Execute("p_insert") == "42501"));
  REQUIRE((client.Bind("p_update_after", "s_update").empty()));
  REQUIRE((client.Execute("p_update_after") == "42501"));
  REQUIRE((client.Bind("p_delete_after", "s_delete").empty()));
  REQUIRE((client.Execute("p_delete_after") == "42501"));

  REQUIRE((hyleon::testing::Scalar(*fixture.connection, "SELECT count(*) FROM vis_db.public.t") ==
           "2"));
  REQUIRE((hyleon::testing::Scalar(*fixture.connection,
                                   "SELECT count(*) FROM vis_db.public.t WHERE id = 10") == "0"));
}

TEST_CASE("a prepared MERGE is refused after its write privileges are revoked",
          "[session_prepared_visibility]") {
  PreparedAuthFixture fixture("prepared_auth_merge");
  auto& store = fixture.Store();
  auto admin = CreateRole(store, "auth_admin", true);
  auto writer = CreateRole(store, "auth_writer");
  const int64_t table_id = fixture.TableId();
  for (const char* privilege : {"SELECT", "INSERT", "UPDATE"}) {
    GrantTablePrivilege(store, table_id, writer.id, privilege, admin.id);
  }

  CaptureSink sink;
  auto session =
      StartRoleSession(fixture.database, "vis_db", "auth_writer", writer.id, false, sink);
  VisibilityClient client(*session, sink);
  REQUIRE((client
               .Parse("s_merge",
                      "MERGE INTO vis_db.public.t USING (SELECT 1::BIGINT AS id) AS s "
                      "ON vis_db.public.t.id = s.id "
                      "WHEN MATCHED THEN UPDATE SET id = s.id "
                      "WHEN NOT MATCHED THEN INSERT (id) VALUES (s.id)")
               .empty()));
  REQUIRE((store.RevokePrivilege("table", table_id, writer.id, "UPDATE") ==
           hyleon::metadata::WriteResult::Changed));
  REQUIRE((store.RevokePrivilege("table", table_id, writer.id, "INSERT") ==
           hyleon::metadata::WriteResult::Changed));
  REQUIRE((client.Bind("p_merge", "s_merge").empty()));
  REQUIRE((client.Execute("p_merge") == "42501"));
  REQUIRE((hyleon::testing::Scalar(*fixture.connection, "SELECT count(*) FROM vis_db.public.t") ==
           "2"));
}

TEST_CASE("superuser, owner and inherited roles pass prepared execution checks",
          "[session_prepared_visibility]") {
  PreparedAuthFixture fixture("prepared_auth_allow");
  auto& store = fixture.Store();
  auto admin = CreateRole(store, "auth_admin", true);
  auto owner = CreateRole(store, "auth_owner");
  auto parent = CreateRole(store, "auth_parent");
  auto child = CreateRole(store, "auth_child");
  const int64_t table_id = fixture.TableId();
  REQUIRE((store.SetOwner("table", table_id, owner.id) == hyleon::metadata::WriteResult::Changed));
  GrantTablePrivilege(store, table_id, parent.id, "SELECT", admin.id);
  GrantTablePrivilege(store, table_id, parent.id, "UPDATE", admin.id);
  hyleon::metadata::RoleMemberInfo membership;
  REQUIRE((store.GrantRole(parent.id, child.id, admin.id, membership) ==
           hyleon::metadata::WriteResult::Changed));

  auto run_select = [&](int64_t role_id, bool superuser, const std::string& user) {
    CaptureSink sink;
    auto session = StartRoleSession(fixture.database, "vis_db", user, role_id, superuser, sink);
    VisibilityClient client(*session, sink);
    REQUIRE((client.Parse("s_select", "SELECT count(*) FROM vis_db.public.t").empty()));
    REQUIRE((client.Bind("p", "s_select").empty()));
    REQUIRE((client.Execute("p").empty()));
    REQUIRE((sink.Values() == std::vector<std::string>{"2"}));
  };
  run_select(admin.id, true, "auth_admin");
  run_select(owner.id, false, "auth_owner");
  run_select(child.id, false, "auth_child");

  auto run_update = [&](int64_t role_id, bool superuser, const std::string& user) {
    CaptureSink sink;
    auto session = StartRoleSession(fixture.database, "vis_db", user, role_id, superuser, sink);
    VisibilityClient client(*session, sink);
    REQUIRE((client.Parse("s_update", "UPDATE vis_db.public.t SET id = id WHERE id = 1").empty()));
    REQUIRE((client.Bind("p", "s_update").empty()));
    const auto sqlstate = client.Execute("p");
    INFO("user: " << user);
    INFO("sqlstate: " << sqlstate);
    REQUIRE(sqlstate.empty());
  };
  run_update(admin.id, true, "auth_admin");
  run_update(owner.id, false, "auth_owner");
  run_update(child.id, false, "auth_child");
}

TEST_CASE("prepared UPDATE and DELETE do not require SELECT on the target",
          "[session_prepared_visibility]") {
  PreparedAuthFixture fixture("prepared_auth_write_only");
  auto& store = fixture.Store();
  auto admin = CreateRole(store, "auth_admin", true);
  auto writer = CreateRole(store, "auth_writer");
  const int64_t table_id = fixture.TableId();
  GrantTablePrivilege(store, table_id, writer.id, "UPDATE", admin.id);
  GrantTablePrivilege(store, table_id, writer.id, "DELETE", admin.id);

  CaptureSink sink;
  auto session =
      StartRoleSession(fixture.database, "vis_db", "auth_writer", writer.id, false, sink);
  VisibilityClient client(*session, sink);
  REQUIRE((client.Parse("s_update", "UPDATE vis_db.public.t SET id = id WHERE id = 1").empty()));
  REQUIRE((client.Parse("s_delete", "DELETE FROM vis_db.public.t WHERE id = 2").empty()));
  REQUIRE((client.Bind("p_update", "s_update").empty()));
  REQUIRE((client.Execute("p_update").empty()));
  REQUIRE((client.Bind("p_delete", "s_delete").empty()));
  REQUIRE((client.Execute("p_delete").empty()));
  REQUIRE((hyleon::testing::Scalar(*fixture.connection, "SELECT count(*) FROM vis_db.public.t") ==
           "1"));
}

TEST_CASE("TRUNCATE requires TRUNCATE instead of DELETE", "[session_prepared_visibility]") {
  PreparedAuthFixture fixture("prepared_auth_truncate");
  auto& store = fixture.Store();
  auto admin = CreateRole(store, "auth_admin", true);
  auto writer = CreateRole(store, "auth_writer");
  const int64_t table_id = fixture.TableId();
  GrantTablePrivilege(store, table_id, writer.id, "DELETE", admin.id);

  CaptureSink sink;
  auto session =
      StartRoleSession(fixture.database, "vis_db", "auth_writer", writer.id, false, sink);
  session->SimpleQuery("/* leading comment */ TRUNCATE TABLE vis_db.public.t", sink);
  REQUIRE((sink.ErrorSqlState() == "42501"));
  REQUIRE((hyleon::testing::Scalar(*fixture.connection, "SELECT count(*) FROM vis_db.public.t") ==
           "2"));

  REQUIRE((store.RevokePrivilege("table", table_id, writer.id, "DELETE") ==
           hyleon::metadata::WriteResult::Changed));
  GrantTablePrivilege(store, table_id, writer.id, "TRUNCATE", admin.id);
  sink.Reset();
  session->SimpleQuery("TRUNCATE TABLE vis_db.public.t", sink);
  REQUIRE((sink.ErrorSqlState().empty()));
  REQUIRE((hyleon::testing::Scalar(*fixture.connection, "SELECT count(*) FROM vis_db.public.t") ==
           "0"));
  fixture.PeerInsert(5);
  fixture.PeerInsert(6);

  VisibilityClient client(*session, sink);
  REQUIRE((client.Parse("s_truncate", "TRUNCATE vis_db.public.t").empty()));
  REQUIRE((store.RevokePrivilege("table", table_id, writer.id, "TRUNCATE") ==
           hyleon::metadata::WriteResult::Changed));
  REQUIRE((client.Bind("p_truncate", "s_truncate").empty()));
  REQUIRE((client.Execute("p_truncate") == "42501"));
  REQUIRE((hyleon::testing::Scalar(*fixture.connection, "SELECT count(*) FROM vis_db.public.t") ==
           "2"));
  GrantTablePrivilege(store, table_id, writer.id, "TRUNCATE", admin.id);
  REQUIRE((client.Bind("p_truncate_after", "s_truncate").empty()));
  REQUIRE((client.Execute("p_truncate_after").empty()));
  REQUIRE((hyleon::testing::Scalar(*fixture.connection, "SELECT count(*) FROM vis_db.public.t") ==
           "0"));
}

TEST_CASE("an unfiltered DELETE still requires DELETE when TRUNCATE is granted",
          "[session_prepared_visibility]") {
  PreparedAuthFixture fixture("prepared_auth_delete_with_truncate");
  auto& store = fixture.Store();
  auto admin = CreateRole(store, "auth_admin", true);
  auto writer = CreateRole(store, "auth_writer");
  const int64_t table_id = fixture.TableId();
  GrantTablePrivilege(store, table_id, writer.id, "TRUNCATE", admin.id);

  CaptureSink sink;
  auto session =
      StartRoleSession(fixture.database, "vis_db", "auth_writer", writer.id, false, sink);
  session->SimpleQuery("DELETE FROM vis_db.public.t", sink);
  REQUIRE((sink.ErrorSqlState() == "42501"));
  REQUIRE((hyleon::testing::Scalar(*fixture.connection, "SELECT count(*) FROM vis_db.public.t") ==
           "2"));
}
