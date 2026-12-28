#include "catch.hpp"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "lance_metadata_store.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/scram.hpp"
#include "pgwire/security_observability.hpp"
#include "pgwire/session_identity.hpp"
#include "physical_ai/test_support/plan_fixture.hpp"
#include "test_support/test_helpers.hpp"

namespace {

using duckdb::Connection;
using hyleon::metadata::MetadataStore;
using hyleon::metadata::RoleInfo;
using hyleon::testing::Execute;
using hyleon::testing::PlanFixture;

struct Failure {
  bool failed = false;
  std::string message;
  std::string sqlstate;
};

Failure Run(Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  if (!result) {
    return {true, "the query returned no result", "XX000"};
  }
  if (!result->HasError()) {
    while (result->Fetch()) {
    }
    return {};
  }
  const auto report = hyleon::pgwire::DescribeFailure(&result->GetErrorObject());
  return {true, result->GetError(), report.sqlstate};
}

void ConfigureMetadata(PlanFixture& fixture) {
  Execute(fixture.Db(), "SET hyleon_metadata_backend = 'duckdb'");
  Execute(fixture.Db(), "SET hyleon_metadata_path = " + fixture.Quoted("metadata.duckdb"));
  Execute(fixture.Db(), "SET active_grammar_extensions = ['physical_ai']");
}

MetadataStore& StoreOf(PlanFixture& fixture) {
  return duckdb::GetMetadataStore(*fixture.Db().context);
}

RoleInfo RequireRole(MetadataStore& store, const std::string& name) {
  RoleInfo role;
  INFO("role: " << name);
  REQUIRE(store.GetRole(name, role));
  return role;
}

void AuthenticateAs(PlanFixture& fixture, const RoleInfo& role, bool superuser) {
  hyleon::auth::InstallSessionIdentity(*fixture.Db().context, role.id, role.name, superuser);
}

void RequireFailure(Connection& connection, const std::string& sql,
                    const std::string& message_fragment,
                    const std::string& expected_sqlstate = std::string()) {
  const auto failure = Run(connection, sql);
  INFO("statement: " << sql);
  INFO("error: " << failure.message);
  REQUIRE(failure.failed);
  REQUIRE((failure.message.find(message_fragment) != std::string::npos));
  if (!expected_sqlstate.empty()) {
    INFO("sqlstate: " << failure.sqlstate);
    REQUIRE((failure.sqlstate == expected_sqlstate));
  }
}

std::vector<std::string> PrivilegesOf(MetadataStore& store, const std::string& object_type,
                                      int64_t object_id) {
  std::vector<std::string> privileges;
  for (const auto& entry : store.ListPrivileges(object_type, object_id)) {
    privileges.push_back(entry.privilege);
  }
  return privileges;
}

class StderrCapture {
public:
  StderrCapture() : previous_(std::cerr.rdbuf(stream_.rdbuf())) {}
  ~StderrCapture() {
    std::cerr.rdbuf(previous_);
  }
  StderrCapture(const StderrCapture&) = delete;
  StderrCapture& operator=(const StderrCapture&) = delete;
  StderrCapture(StderrCapture&&) = delete;
  StderrCapture& operator=(StderrCapture&&) = delete;

  std::string Text() {
    return stream_.str();
  }

private:
  std::ostringstream stream_;
  std::streambuf* previous_;
};

bool HasLogLine(const std::string& output, std::initializer_list<std::string_view> fragments) {
  std::size_t start = 0;
  while (start < output.size()) {
    const auto end = output.find('\n', start);
    const std::string_view line = std::string_view(output).substr(
        start, end == std::string::npos ? output.size() - start : end - start);
    bool matches = true;
    for (const auto fragment : fragments) {
      if (line.find(fragment) == std::string_view::npos) {
        matches = false;
        break;
      }
    }
    if (matches) {
      return true;
    }
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return false;
}

}

TEST_CASE("CREATE ROLE stores options and SCRAM verifiers", "[role_sql]") {
  PlanFixture fixture("role_sql_create_role");
  ConfigureMetadata(fixture);
  auto& db = fixture.Db();
  auto& store = StoreOf(fixture);

  Execute(db, "CREATE ROLE plain");
  Execute(db, "CREATE ROLE reader WITH LOGIN PASSWORD 'reader-secret'");
  Execute(db, "CREATE ROLE boss LOGIN SUPERUSER PASSWORD 'boss-secret'");

  const auto plain = RequireRole(store, "plain");
  REQUIRE(!plain.superuser);
  REQUIRE(!plain.can_login);
  REQUIRE(plain.password_verifier.empty());

  const auto reader = RequireRole(store, "reader");
  REQUIRE(!reader.superuser);
  REQUIRE(reader.can_login);
  REQUIRE(!reader.password_verifier.empty());
  REQUIRE((reader.password_verifier.find("reader-secret") == std::string::npos));
  REQUIRE(hyleon::pgwire::VerifyScramPassword(reader.password_verifier, "reader-secret"));
  REQUIRE(!hyleon::pgwire::VerifyScramPassword(reader.password_verifier, "wrong-secret"));

  const auto boss = RequireRole(store, "boss");
  REQUIRE(boss.superuser);
  REQUIRE(boss.can_login);
  REQUIRE(hyleon::pgwire::VerifyScramPassword(boss.password_verifier, "boss-secret"));

  RequireFailure(db, "CREATE ROLE boss", "already exists", "42710");
  RequireFailure(db, "CREATE ROLE conflicting LOGIN NOLOGIN", "conflicting or redundant", "42601");
  RequireFailure(db, "CREATE ROLE conflicting SUPERUSER NOSUPERUSER", "conflicting or redundant",
                 "42601");
  RequireFailure(db, "CREATE ROLE twice PASSWORD 'a' PASSWORD 'b'", "multiple PASSWORD", "42601");
  RequireFailure(db, "CREATE ROLE null_password PASSWORD NULL", "PASSWORD NULL", "42601");
  RequireFailure(db, "CREATE USER legacy", "", "0A000");
}

TEST_CASE("ALTER ROLE changes options and DROP ROLE removes roles", "[role_sql]") {
  PlanFixture fixture("role_sql_alter_drop_role");
  ConfigureMetadata(fixture);
  auto& db = fixture.Db();
  auto& store = StoreOf(fixture);

  Execute(db, "CREATE ROLE admin LOGIN SUPERUSER PASSWORD 'admin-secret'");
  Execute(db, "CREATE ROLE worker");

  Execute(db, "ALTER ROLE worker LOGIN SUPERUSER PASSWORD 'worker-secret'");
  auto worker = RequireRole(store, "worker");
  REQUIRE(worker.can_login);
  REQUIRE(worker.superuser);
  REQUIRE(hyleon::pgwire::VerifyScramPassword(worker.password_verifier, "worker-secret"));

  Execute(db, "ALTER ROLE worker NOLOGIN PASSWORD NULL");
  worker = RequireRole(store, "worker");
  REQUIRE(!worker.can_login);
  REQUIRE(worker.superuser);
  REQUIRE(worker.password_verifier.empty());

  Execute(db, "ALTER ROLE worker NOSUPERUSER");
  worker = RequireRole(store, "worker");
  REQUIRE(!worker.superuser);

  RequireFailure(db, "ALTER ROLE worker", "at least one option", "42601");
  RequireFailure(db, "ALTER ROLE missing LOGIN", "does not exist");
  const auto leak = Run(db, "ALTER ROLE missing PASSWORD 'top-secret-value'");
  REQUIRE(leak.failed);
  REQUIRE((leak.message.find("top-secret-value") == std::string::npos));

  Execute(db, "DROP ROLE worker");
  RoleInfo gone;
  REQUIRE(!store.GetRole("worker", gone));
  RequireFailure(db, "DROP ROLE worker", "does not exist");

  Execute(db, "CREATE ROLE owner_role");
  Execute(db, "CREATE DATABASE dep_db LOCATION " + fixture.Quoted("dep_lake"));
  Execute(db, "ALTER DATABASE dep_db OWNER TO owner_role");
  RequireFailure(db, "DROP ROLE owner_role", "cannot drop role", "2BP01");
}

TEST_CASE("GRANT and REVOKE role memberships enforce superuser and cycles", "[role_sql]") {
  PlanFixture fixture("role_sql_role_membership");
  ConfigureMetadata(fixture);
  auto& db = fixture.Db();
  auto& store = StoreOf(fixture);

  Execute(db, "CREATE ROLE admin LOGIN SUPERUSER");
  Execute(db, "CREATE ROLE group_role");
  Execute(db, "CREATE ROLE member_role LOGIN");
  const auto admin = RequireRole(store, "admin");
  const auto group = RequireRole(store, "group_role");
  const auto member = RequireRole(store, "member_role");

  Execute(db, "GRANT group_role TO member_role");
  auto members = store.ListRoleMembers();
  REQUIRE((members.size() == 1));
  REQUIRE((members[0].role_id == group.id));
  REQUIRE((members[0].member_id == member.id));
  REQUIRE((members[0].grantor_id == admin.id));

  RequireFailure(db, "GRANT member_role TO group_role", "cycle");
  RequireFailure(db, "GRANT group_role TO group_role", "cycle");
  RequireFailure(db, "GRANT group_role TO missing_role", "does not exist");
  RequireFailure(db, "GRANT missing_role TO member_role", "does not exist");

  Execute(db, "REVOKE group_role FROM member_role");
  REQUIRE(store.ListRoleMembers().empty());
  Execute(db, "REVOKE group_role FROM member_role");

  AuthenticateAs(fixture, member, false);
  RequireFailure(db, "GRANT group_role TO member_role", "superuser", "42501");
}

TEST_CASE("GRANT and REVOKE object privileges check object and ownership", "[role_sql]") {
  PlanFixture fixture("role_sql_privileges");
  fixture.CreateCatalog("role_db", "CREATE TABLE role_db.public.events (id BIGINT)");
  auto& db = fixture.Db();
  auto& store = StoreOf(fixture);

  Execute(db, "CREATE ROLE admin LOGIN SUPERUSER");
  Execute(db, "CREATE ROLE owner_role LOGIN");
  Execute(db, "CREATE ROLE analyst LOGIN");
  const auto admin = RequireRole(store, "admin");
  const auto owner = RequireRole(store, "owner_role");
  const auto analyst = RequireRole(store, "analyst");

  Execute(db, "ALTER DATABASE role_db OWNER TO owner_role");
  Execute(db, "ALTER SCHEMA role_db.public OWNER TO owner_role");
  Execute(db, "ALTER TABLE role_db.public.events OWNER TO owner_role");

  hyleon::metadata::CatalogInfo catalog;
  REQUIRE(store.GetCatalog("role_db", catalog));
  hyleon::metadata::SchemaInfo schema;
  REQUIRE(store.GetSchema(catalog.id, "public", schema));
  hyleon::metadata::TableInfo table;
  REQUIRE(store.GetTable(schema.id, "events", table));

  Execute(db, "GRANT SELECT, insert ON TABLE role_db.public.events TO analyst");
  auto table_privileges = PrivilegesOf(store, "table", table.id);
  std::sort(table_privileges.begin(), table_privileges.end());
  REQUIRE((table_privileges == std::vector<std::string>{"INSERT", "SELECT"}));
  const auto table_acl = store.ListPrivileges("table", table.id);
  REQUIRE(!table_acl.empty());
  REQUIRE((table_acl[0].grantor_id == admin.id));

  Execute(db, "GRANT USAGE ON SCHEMA role_db.public TO analyst");
  REQUIRE((PrivilegesOf(store, "schema", schema.id) == std::vector<std::string>{"USAGE"}));
  Execute(db, "GRANT CONNECT ON DATABASE role_db TO analyst");
  REQUIRE((PrivilegesOf(store, "catalog", catalog.id) == std::vector<std::string>{"CONNECT"}));

  Execute(db, "USE role_db");
  Execute(db, "GRANT USAGE ON SCHEMA public TO analyst");
  Execute(db, "GRANT SELECT ON TABLE events TO analyst");
  Execute(db, "REVOKE SELECT ON TABLE events FROM analyst");

  Execute(db, "REVOKE SELECT ON TABLE role_db.public.events FROM analyst");
  REQUIRE((PrivilegesOf(store, "table", table.id) == std::vector<std::string>{"INSERT"}));
  Execute(db, "REVOKE INSERT ON TABLE role_db.public.events FROM analyst");
  REQUIRE(PrivilegesOf(store, "table", table.id).empty());

  RequireFailure(db, "GRANT SELECT ON DATABASE role_db TO analyst", "not valid", "42601");
  RequireFailure(db, "GRANT FOO ON TABLE role_db.public.events TO analyst", "not valid", "42601");
  RequireFailure(db, "GRANT ALL ON TABLE role_db.public.events TO analyst", "", "0A000");
  RequireFailure(db, "GRANT SELECT ON TABLE role_db.public.missing TO analyst", "does not exist");
  RequireFailure(db, "GRANT SELECT ON TABLE role_db.public.events TO missing_role",
                 "does not exist");

  AuthenticateAs(fixture, analyst, false);
  RequireFailure(db, "GRANT SELECT ON TABLE role_db.public.events TO analyst", "owner", "42501");
  RequireFailure(db, "REVOKE INSERT ON TABLE role_db.public.events FROM analyst", "owner", "42501");

  AuthenticateAs(fixture, owner, false);
  Execute(db, "GRANT UPDATE ON TABLE role_db.public.events TO analyst");
  const auto owner_acl = store.ListPrivileges("table", table.id);
  REQUIRE((owner_acl.size() == 1));
  REQUIRE((owner_acl[0].privilege == "UPDATE"));
  REQUIRE((owner_acl[0].grantor_id == owner.id));
}

TEST_CASE("ALTER OWNER transfers catalog schema and table ownership", "[role_sql]") {
  PlanFixture fixture("role_sql_owners");
  fixture.CreateCatalog("role_db", "CREATE TABLE role_db.public.events (id BIGINT)");
  auto& db = fixture.Db();
  auto& store = StoreOf(fixture);

  Execute(db, "CREATE ROLE admin LOGIN SUPERUSER");
  Execute(db, "CREATE ROLE owner_role LOGIN");
  Execute(db, "CREATE ROLE next_owner LOGIN");
  const auto owner = RequireRole(store, "owner_role");
  const auto next = RequireRole(store, "next_owner");

  Execute(db, "ALTER TABLE role_db.public.events ADD COLUMN note VARCHAR");
  Execute(db, "ALTER DATABASE role_db OWNER TO owner_role");
  Execute(db, "ALTER SCHEMA role_db.public OWNER TO owner_role");
  Execute(db, "ALTER TABLE role_db.public.events OWNER TO owner_role");
  Execute(db, "USE role_db");
  Execute(db, "ALTER SCHEMA public OWNER TO owner_role");
  Execute(db, "ALTER TABLE events OWNER TO owner_role");

  hyleon::metadata::CatalogInfo catalog;
  REQUIRE(store.GetCatalog("role_db", catalog));
  REQUIRE((catalog.owner_id == owner.id));
  hyleon::metadata::SchemaInfo schema;
  REQUIRE(store.GetSchema(catalog.id, "public", schema));
  REQUIRE((schema.owner_id == owner.id));
  hyleon::metadata::TableInfo table;
  REQUIRE(store.GetTable(schema.id, "events", table));
  REQUIRE((table.owner_id == owner.id));

  RequireFailure(db, "ALTER TABLE role_db.public.missing OWNER TO next_owner", "does not exist");
  RequireFailure(db, "ALTER TABLE role_db.public.events OWNER TO missing_role", "does not exist");

  AuthenticateAs(fixture, next, false);
  RequireFailure(db, "ALTER TABLE role_db.public.events OWNER TO next_owner", "owner", "42501");
  RequireFailure(db, "ALTER SCHEMA role_db.public OWNER TO next_owner", "owner", "42501");
  RequireFailure(db, "ALTER DATABASE role_db OWNER TO next_owner", "owner", "42501");

  AuthenticateAs(fixture, owner, false);
  Execute(db, "ALTER TABLE role_db.public.events OWNER TO next_owner");
  REQUIRE(store.GetTableById(table.id, table));
  REQUIRE((table.owner_id == next.id));
}

TEST_CASE("unsupported role grant and row level security statements return 0A000", "[role_sql]") {
  PlanFixture fixture("role_sql_unsupported");
  auto& db = fixture.Db();

  for (const char* const sql :
       {"CREATE USER legacy",
        "DROP ROLE analyst CASCADE",
        "GRANT SELECT ON TABLE role_db.public.t TO analyst WITH GRANT OPTION",
        "REVOKE SELECT ON TABLE role_db.public.t FROM analyst CASCADE",
        "REVOKE GRANT OPTION FOR SELECT ON TABLE role_db.public.t FROM analyst",
        "GRANT SELECT ON ALL TABLES IN SCHEMA public TO analyst",
        "GRANT SELECT ON ALL SEQUENCES IN SCHEMA public TO analyst",
        "REVOKE SELECT ON ALL TABLES IN SCHEMA public FROM analyst",
        "GRANT group_role TO member_role WITH ADMIN OPTION",
        "REVOKE ADMIN OPTION FOR group_role FROM member_role",
        "ALTER DEFAULT PRIVILEGES FOR ROLE admin GRANT SELECT ON TABLES TO analyst",
        "ALTER DEFAULT PRIVILEGES IN SCHEMA public REVOKE SELECT ON TABLES FROM analyst",
        "SET ROLE analyst",
        "SET SESSION ROLE analyst",
        "SET ROLE 'analyst'",
        "RESET ROLE",
        "CREATE POLICY p ON role_db.public.t USING (true)",
        "CREATE POLICY p ON role_db.public.t FOR SELECT TO analyst USING (true)",
        "ALTER POLICY p ON role_db.public.t USING (true)",
        "DROP POLICY p ON role_db.public.t",
        "DROP POLICY IF EXISTS p ON role_db.public.t",
        "ALTER TABLE role_db.public.t ENABLE ROW LEVEL SECURITY",
        "ALTER TABLE role_db.public.t FORCE ROW LEVEL SECURITY"}) {
    INFO("statement: " << sql);
    const auto failure = Run(db, sql);
    INFO("error: " << failure.message);
    REQUIRE(failure.failed);
    REQUIRE((failure.sqlstate == "0A000"));
  }
}

TEST_CASE("role statements log role privilege owner and denial events", "[role_sql]") {
  PlanFixture fixture("role_sql_observability");
  fixture.CreateCatalog("role_db", "CREATE TABLE role_db.public.events (id BIGINT)");
  auto& db = fixture.Db();
  auto& store = StoreOf(fixture);
  Execute(db, "CREATE ROLE admin LOGIN SUPERUSER");
  Execute(db, "CREATE ROLE group_role");
  Execute(db, "CREATE ROLE analyst LOGIN");
  hyleon::metadata::CatalogInfo catalog;
  REQUIRE(store.GetCatalog("role_db", catalog));
  hyleon::metadata::SchemaInfo schema;
  REQUIRE(store.GetSchema(catalog.id, "public", schema));
  hyleon::metadata::TableInfo table;
  REQUIRE(store.GetTable(schema.id, "events", table));

  hyleon::pgwire::ResetSecurityObservabilityForTests();
  std::string output;
  {
    StderrCapture capture;
    Execute(db, "CREATE ROLE member_role LOGIN");
    Execute(db, "ALTER ROLE member_role NOLOGIN");
    Execute(db, "GRANT group_role TO member_role");
    Execute(db, "REVOKE group_role FROM member_role");
    Execute(db, "GRANT SELECT ON TABLE role_db.public.events TO analyst");
    Execute(db, "REVOKE SELECT ON TABLE role_db.public.events FROM analyst");
    Execute(db, "ALTER TABLE role_db.public.events OWNER TO group_role");
    Execute(db, "DROP ROLE member_role");
    const auto analyst = RequireRole(store, "analyst");
    AuthenticateAs(fixture, analyst, false);
    RequireFailure(db, "SELECT count(*) FROM role_db.public.events", "permission denied", "42501");
    output = capture.Text();
  }

  REQUIRE(HasLogLine(output, {"\"event\":\"role_create\"", "\"role\":\"member_role\""}));
  REQUIRE(HasLogLine(output, {"\"event\":\"role_alter\"", "\"role\":\"member_role\""}));
  REQUIRE(HasLogLine(output, {"\"event\":\"role_grant\"", "\"role\":\"group_role\"",
                              "\"member\":\"member_role\"", "\"grantor_id\":"}));
  REQUIRE(HasLogLine(output, {"\"event\":\"role_revoke\"", "\"role\":\"group_role\"",
                              "\"member\":\"member_role\"", "\"grantor_id\":"}));
  REQUIRE(HasLogLine(output, {"\"event\":\"privilege_grant\"", "\"grantee\":\"analyst\"",
                              "\"object_type\":\"table\"", "\"privilege\":\"SELECT\""}));
  REQUIRE(HasLogLine(output, {"\"event\":\"privilege_revoke\"", "\"grantee\":\"analyst\"",
                              "\"object_type\":\"table\"", "\"privilege\":\"SELECT\""}));
  REQUIRE(HasLogLine(output, {"\"event\":\"owner_transfer\"", "\"object_type\":\"table\"",
                              "\"owner\":\"group_role\""}));
  REQUIRE(HasLogLine(output, {"\"event\":\"role_drop\"", "\"role\":\"member_role\""}));
  REQUIRE(
      HasLogLine(output, {"\"event\":\"authorization_denied\"", "\"role\":\"analyst\"",
                          "\"object_type\":\"table\"", "\"object_id\":" + std::to_string(table.id),
                          "\"privilege\":\"SELECT\"", "\"statement\":", "\"sqlstate\":\"42501\""}));
  const auto rows = hyleon::pgwire::SecurityMetricsSnapshot();
  bool saw_denial = false;
  bool saw_acl = false;
  for (const auto& row : rows) {
    if (row.metric == "authorization_denials") {
      saw_denial = row.value >= 1.0;
    }
    if (row.metric == "acl_query_seconds") {
      saw_acl = row.details.find("\"count\":0") == std::string::npos;
    }
  }
  REQUIRE(saw_denial);
  REQUIRE(saw_acl);
}
