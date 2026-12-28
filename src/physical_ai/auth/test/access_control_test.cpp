#include "catch.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "access_control.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/query_result.hpp"
#include "lance_metadata_store.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/session_identity.hpp"
#include "physical_ai/test_support/plan_fixture.hpp"
#include "test_support/test_helpers.hpp"

namespace {

using duckdb::Connection;
using duckdb::PermissionException;
using hyleon::metadata::CatalogInfo;
using hyleon::metadata::CatalogOwnership;
using hyleon::metadata::CatalogStorage;
using hyleon::metadata::MetadataStore;
using hyleon::metadata::RoleInfo;
using hyleon::metadata::RoleMemberInfo;
using hyleon::metadata::RoleUpdate;
using hyleon::metadata::SchemaInfo;
using hyleon::metadata::TableInfo;
using hyleon::metadata::WriteResult;
using hyleon::testing::Execute;
using hyleon::testing::ExecuteExpectErrorContaining;
using hyleon::testing::PlanFixture;
using hyleon::testing::QueryRowsAsText;
using hyleon::testing::SqlLiteral;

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

RoleInfo CreateRole(MetadataStore& store, const std::string& name, bool superuser, bool can_login) {
  RoleInfo role;
  role.name = name;
  role.superuser = superuser;
  role.can_login = can_login;
  REQUIRE((store.CreateRole(role) == WriteResult::Changed));
  return role;
}

void AuthenticateAs(PlanFixture& fixture, const RoleInfo& role) {
  hyleon::auth::InstallSessionIdentity(*fixture.Db().context, role.id, role.name, role.superuser);
}

void MakeInternal(PlanFixture& fixture) {
  auto& identity = hyleon::auth::GetSessionIdentity(*fixture.Db().context);
  identity.authenticated = false;
  identity.admin = true;
  identity.role_id = 0;
  identity.role_name.clear();
  identity.superuser = false;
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

bool ContainsRole(const std::vector<int64_t>& roles, int64_t role_id) {
  return std::find(roles.begin(), roles.end(), role_id) != roles.end();
}

void GrantTablePrivilege(MetadataStore& store, int64_t table_id, int64_t role_id,
                         const std::string& privilege, int64_t grantor_id) {
  REQUIRE((store.GrantPrivilege({"table", table_id, role_id, privilege, grantor_id}) ==
           WriteResult::Changed));
}

}  // namespace

TEST_CASE("effective roles follow memberships and explicit privileges inherit", "[auth]") {
  PlanFixture fixture("auth_effective_roles");
  ConfigureMetadata(fixture);
  auto& store = StoreOf(fixture);

  const auto admin = CreateRole(store, "auth_admin", true, true);
  const auto owner = CreateRole(store, "auth_owner", false, true);
  const auto group = CreateRole(store, "auth_group", false, false);
  const auto nested = CreateRole(store, "auth_nested", false, false);
  const auto member = CreateRole(store, "auth_member", false, true);
  const auto other_group = CreateRole(store, "auth_other_group", false, false);

  RoleMemberInfo membership;
  REQUIRE((store.GrantRole(group.id, member.id, admin.id, membership) == WriteResult::Changed));
  REQUIRE((store.GrantRole(nested.id, member.id, admin.id, membership) == WriteResult::Changed));
  REQUIRE((store.GrantRole(group.id, nested.id, admin.id, membership) == WriteResult::Changed));
  REQUIRE(
      (store.GrantRole(other_group.id, member.id, admin.id, membership) == WriteResult::Changed));

  const auto effective = hyleon::auth::EffectiveRoleIds(store, member.id);
  REQUIRE((effective.size() == 4));
  REQUIRE(ContainsRole(effective, member.id));
  REQUIRE(ContainsRole(effective, group.id));
  REQUIRE(ContainsRole(effective, nested.id));
  REQUIRE(ContainsRole(effective, other_group.id));
  REQUIRE(hyleon::auth::EffectiveRoleIds(store, 0).empty());
  REQUIRE(hyleon::auth::EffectiveRoleIds(store, member.id).front() == member.id);

  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("auth_catalog", "/data/auth", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog,
                               owner.id) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema, owner.id) ==
           WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "/data/auth/events.lance", "s1", table,
                             owner.id) == WriteResult::Changed));

  REQUIRE(hyleon::auth::IsObjectOwner(store, owner.id, "table", table.id));
  REQUIRE(hyleon::auth::IsObjectOwner(store, owner.id, "schema", schema.id));
  REQUIRE(hyleon::auth::IsObjectOwner(store, owner.id, "catalog", catalog.id));
  REQUIRE(!hyleon::auth::IsObjectOwner(store, member.id, "table", table.id));
  REQUIRE(!hyleon::auth::IsObjectOwner(store, 0, "table", table.id));
  REQUIRE_THROWS_AS(hyleon::auth::IsObjectOwner(store, owner.id, "database", catalog.id),
                    PermissionException);

  GrantTablePrivilege(store, table.id, group.id, "SELECT", owner.id);
  REQUIRE(hyleon::auth::RoleHasPrivilege(store, member.id, "table", table.id, "SELECT"));
  REQUIRE(hyleon::auth::RoleHasPrivilege(store, member.id, "table", table.id, "select"));
  REQUIRE(!hyleon::auth::RoleHasPrivilege(store, member.id, "table", table.id, "INSERT"));
  REQUIRE(!hyleon::auth::RoleHasPrivilege(store, member.id, "table", table.id + 1000, "SELECT"));
  REQUIRE(!hyleon::auth::RoleHasPrivilege(store, owner.id, "table", table.id, "SELECT"));
  REQUIRE_THROWS_AS(
      hyleon::auth::RoleHasPrivilege(store, member.id, "database", catalog.id, "SELECT"),
      PermissionException);

  REQUIRE((store.GrantPrivilege({"schema", schema.id, member.id, "USAGE", owner.id}) ==
           WriteResult::Changed));
  REQUIRE((store.GrantPrivilege({"catalog", catalog.id, group.id, "CONNECT", owner.id}) ==
           WriteResult::Changed));
  REQUIRE(hyleon::auth::RoleHasPrivilege(store, member.id, "schema", schema.id, "USAGE"));
  REQUIRE(hyleon::auth::RoleHasPrivilege(store, member.id, "catalog", catalog.id, "CONNECT"));

  REQUIRE((store.RevokePrivilege("table", table.id, group.id, "SELECT") == WriteResult::Changed));
  REQUIRE(!hyleon::auth::RoleHasPrivilege(store, member.id, "table", table.id, "SELECT"));
  GrantTablePrivilege(store, table.id, member.id, "INSERT", owner.id);
  REQUIRE(hyleon::auth::RoleHasPrivilege(store, member.id, "table", table.id, "INSERT"));
}

TEST_CASE("session permission checks enforce role state ownership and superuser", "[auth]") {
  PlanFixture fixture("auth_session_checks");
  ConfigureMetadata(fixture);
  auto& store = StoreOf(fixture);

  const auto admin = CreateRole(store, "session_admin", true, true);
  const auto owner = CreateRole(store, "session_owner", false, true);
  const auto group = CreateRole(store, "session_group", false, false);
  const auto member = CreateRole(store, "session_member", false, true);

  RoleMemberInfo membership;
  REQUIRE((store.GrantRole(group.id, member.id, admin.id, membership) == WriteResult::Changed));

  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("session_catalog", "/data/session", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog,
                               owner.id) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema, owner.id) ==
           WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "/data/session/events.lance", "s1", table,
                             owner.id) == WriteResult::Changed));

  AuthenticateAs(fixture, admin);
  REQUIRE(hyleon::auth::IsSuperuser(*fixture.Db().context));
  REQUIRE(hyleon::auth::CurrentRole(*fixture.Db().context)->name == "session_admin");
  REQUIRE(hyleon::auth::CurrentRoleId(*fixture.Db().context).has_value());
  REQUIRE(hyleon::auth::HasPrivilege(*fixture.Db().context, "table", table.id, "DELETE"));
  REQUIRE_NOTHROW(hyleon::auth::RequireSuperuser(*fixture.Db().context, "test action"));
  REQUIRE_NOTHROW(hyleon::auth::RequirePrivilege(*fixture.Db().context, "table", table.id, "DELETE",
                                                 "test action"));
  REQUIRE_NOTHROW(
      hyleon::auth::RequireObjectOwner(*fixture.Db().context, "table", table.id, "test action"));

  AuthenticateAs(fixture, owner);
  REQUIRE(!hyleon::auth::IsSuperuser(*fixture.Db().context));
  REQUIRE(hyleon::auth::HasPrivilege(*fixture.Db().context, "table", table.id, "DELETE"));
  REQUIRE_NOTHROW(hyleon::auth::RequirePrivilege(*fixture.Db().context, "table", table.id, "DELETE",
                                                 "owner action"));
  REQUIRE_NOTHROW(
      hyleon::auth::RequireObjectOwner(*fixture.Db().context, "table", table.id, "owner action"));
  REQUIRE_THROWS_AS(hyleon::auth::RequireSuperuser(*fixture.Db().context, "owner action"),
                    PermissionException);

  AuthenticateAs(fixture, member);
  REQUIRE(!hyleon::auth::IsSuperuser(*fixture.Db().context));
  REQUIRE(hyleon::auth::CurrentRoleId(*fixture.Db().context) == member.id);
  REQUIRE(!hyleon::auth::HasPrivilege(*fixture.Db().context, "table", table.id, "SELECT"));
  REQUIRE_THROWS_AS(hyleon::auth::RequirePrivilege(*fixture.Db().context, "table", table.id,
                                                   "SELECT", "member select"),
                    PermissionException);
  REQUIRE_THROWS_AS(
      hyleon::auth::RequireObjectOwner(*fixture.Db().context, "table", table.id, "member owner"),
      PermissionException);
  REQUIRE_THROWS_AS(hyleon::auth::RequireSuperuser(*fixture.Db().context, "member superuser"),
                    PermissionException);

  GrantTablePrivilege(store, table.id, group.id, "SELECT", owner.id);
  REQUIRE(hyleon::auth::HasPrivilege(*fixture.Db().context, "table", table.id, "SELECT"));
  REQUIRE_NOTHROW(hyleon::auth::RequirePrivilege(*fixture.Db().context, "table", table.id, "SELECT",
                                                 "member select"));
  REQUIRE((store.RevokePrivilege("table", table.id, group.id, "SELECT") == WriteResult::Changed));
  REQUIRE(!hyleon::auth::HasPrivilege(*fixture.Db().context, "table", table.id, "SELECT"));
  REQUIRE_THROWS_AS(hyleon::auth::RequirePrivilege(*fixture.Db().context, "table", table.id,
                                                   "SELECT", "member select"),
                    PermissionException);

  RoleUpdate disable;
  disable.can_login = false;
  RoleInfo altered;
  REQUIRE((store.AlterRole(member.name, disable, altered) == WriteResult::Changed));
  REQUIRE(!hyleon::auth::CurrentRole(*fixture.Db().context).has_value());
  REQUIRE(!hyleon::auth::CurrentRoleId(*fixture.Db().context).has_value());
  REQUIRE(!hyleon::auth::HasPrivilege(*fixture.Db().context, "table", table.id, "SELECT"));
  REQUIRE_THROWS_AS(hyleon::auth::RequireSuperuser(*fixture.Db().context, "disabled member"),
                    PermissionException);
  REQUIRE_THROWS_AS(hyleon::auth::RequirePrivilege(*fixture.Db().context, "table", table.id,
                                                   "SELECT", "disabled member"),
                    PermissionException);

  RoleUpdate enable;
  enable.can_login = true;
  REQUIRE((store.AlterRole(member.name, enable, altered) == WriteResult::Changed));
  REQUIRE((store.DropRole(member.name) == WriteResult::Changed));
  REQUIRE(!hyleon::auth::CurrentRole(*fixture.Db().context).has_value());
  REQUIRE_THROWS_AS(hyleon::auth::RequirePrivilege(*fixture.Db().context, "table", table.id,
                                                   "SELECT", "dropped member"),
                    PermissionException);

  MakeInternal(fixture);
  REQUIRE(hyleon::auth::IsInternalSession(*fixture.Db().context));
  REQUIRE(hyleon::auth::IsSuperuser(*fixture.Db().context));
  REQUIRE(!hyleon::auth::CurrentRole(*fixture.Db().context).has_value());
  REQUIRE(hyleon::auth::HasPrivilege(*fixture.Db().context, "table", table.id, "DELETE"));
  REQUIRE_NOTHROW(hyleon::auth::RequireSuperuser(*fixture.Db().context, "internal action"));
  REQUIRE_NOTHROW(hyleon::auth::RequirePrivilege(*fixture.Db().context, "table", table.id, "DELETE",
                                                 "internal action"));

  auto& identity = hyleon::auth::GetSessionIdentity(*fixture.Db().context);
  identity.admin = false;
  identity.authenticated = true;
  identity.role_id = 0;
  REQUIRE(hyleon::auth::IsInternalSession(*fixture.Db().context));
  identity.authenticated = false;
  REQUIRE(!hyleon::auth::IsInternalSession(*fixture.Db().context));
}

TEST_CASE("auth table functions list roles memberships privileges and bootstrap once", "[auth]") {
  PlanFixture fixture("auth_table_functions");
  ConfigureMetadata(fixture);
  auto& db = fixture.Db();
  auto& store = StoreOf(fixture);

  CatalogInfo legacy_catalog;
  REQUIRE(
      (store.CreateCatalog("legacy", "/data/legacy", CatalogStorage::Local,
                           CatalogOwnership::Managed, "", legacy_catalog) == WriteResult::Changed));
  SchemaInfo legacy_schema;
  REQUIRE((store.CreateSchema(legacy_catalog.id, "public", "public", legacy_schema) ==
           WriteResult::Changed));
  TableInfo legacy_table;
  REQUIRE((store.CreateTable(legacy_schema.id, "events", "/data/legacy/events.lance", "s1",
                             legacy_table) == WriteResult::Changed));
  REQUIRE((legacy_table.owner_id == 0));

  const auto bootstrapped = QueryRowsAsText(db,
                                            "SELECT * FROM __hyleon_bootstrap_role('root', "
                                            "'SCRAM-SHA-256$4096:salt$stored$server')");
  REQUIRE((bootstrapped.size() == 1));
  const auto first_pipe = bootstrapped[0].find('|');
  REQUIRE((first_pipe != std::string::npos));
  const int64_t root_id = std::stoll(bootstrapped[0].substr(0, first_pipe));
  REQUIRE((root_id > 0));
  REQUIRE((bootstrapped[0].substr(first_pipe) == "|root|true|true"));

  RoleInfo root;
  REQUIRE(store.GetRole("root", root));
  REQUIRE((root.id == root_id));
  REQUIRE(root.superuser);
  REQUIRE(root.can_login);
  REQUIRE((root.password_verifier == "SCRAM-SHA-256$4096:salt$stored$server"));
  REQUIRE(store.GetCatalog("legacy", legacy_catalog));
  REQUIRE((legacy_catalog.owner_id == root.id));
  REQUIRE(store.GetSchema(legacy_catalog.id, "public", legacy_schema));
  REQUIRE((legacy_schema.owner_id == root.id));
  REQUIRE(store.GetTable(legacy_schema.id, "events", legacy_table));
  REQUIRE((legacy_table.owner_id == root.id));

  RequireFailure(db,
                 "SELECT * FROM __hyleon_bootstrap_role('second', "
                 "'SCRAM-SHA-256$4096:salt$stored$server')",
                 "empty role table", "42501");

  const auto analyst = CreateRole(store, "analyst", false, true);
  const auto group = CreateRole(store, "group_role", false, false);
  RoleMemberInfo membership;
  REQUIRE((store.GrantRole(group.id, analyst.id, root.id, membership) == WriteResult::Changed));
  GrantTablePrivilege(store, legacy_table.id, group.id, "SELECT", root.id);

  const auto role_rows = QueryRowsAsText(db, "SELECT * FROM __hyleon_role_list() ORDER BY id");
  REQUIRE((role_rows.size() == 3));
  REQUIRE((role_rows[0].find("|root|true|true|SCRAM-SHA-256$4096:salt$stored$server|") !=
           std::string::npos));
  REQUIRE((role_rows[1].find("|analyst|false|true||") != std::string::npos));
  REQUIRE((role_rows[2].find("|group_role|false|false||") != std::string::npos));
  const auto member_rows =
      QueryRowsAsText(db, "SELECT * FROM __hyleon_role_member_list() ORDER BY id");
  REQUIRE((member_rows.size() == 1));
  REQUIRE((member_rows[0] == std::to_string(membership.id) + "|" + std::to_string(group.id) + "|" +
                                 std::to_string(analyst.id) + "|" + std::to_string(root.id)));
  const auto privilege_rows =
      QueryRowsAsText(db,
                      "SELECT * FROM __hyleon_privilege_list() ORDER BY object_type, "
                      "object_id, role_id, privilege");
  REQUIRE((privilege_rows.size() == 1));
  REQUIRE((privilege_rows[0] == "table|" + std::to_string(legacy_table.id) + "|" +
                                    std::to_string(group.id) + "|SELECT|" +
                                    std::to_string(root.id)));

  AuthenticateAs(fixture, analyst);
  for (const char* const sql :
       {"SELECT * FROM __hyleon_role_list()", "SELECT * FROM __hyleon_role_member_list()",
        "SELECT * FROM __hyleon_privilege_list()",
        "SELECT * FROM __hyleon_bootstrap_role('other', 'verifier')"}) {
    RequireFailure(db, sql, "permission denied", "42501");
  }

  AuthenticateAs(fixture, root);
  REQUIRE((QueryRowsAsText(db, "SELECT count(*) FROM __hyleon_role_list()") ==
           std::vector<std::string>{"3"}));
  REQUIRE((QueryRowsAsText(db, "SELECT count(*) FROM __hyleon_privilege_list()") ==
           std::vector<std::string>{"1"}));

  MakeInternal(fixture);
  const auto described = QueryRowsAsText(db, "DESCRIBE SELECT * FROM __hyleon_role_list()");
  REQUIRE((described.size() == 7));
  const std::vector<std::string> expected_columns{
      "id", "name", "superuser", "can_login", "password_verifier", "created_at", "updated_at"};
  for (size_t index = 0; index < expected_columns.size(); index++) {
    INFO("describe row: " << described[index]);
    REQUIRE((described[index].rfind(expected_columns[index] + "|", 0) == 0));
  }
}

TEST_CASE("auth table functions require a configured metadata store", "[auth]") {
  PlanFixture fixture("auth_functions_unconfigured");
  auto& db = fixture.Db();
  REQUIRE_THROWS_AS(duckdb::GetMetadataStore(*db.context), duckdb::InvalidInputException);
  for (const char* const sql :
       {"SELECT * FROM __hyleon_role_list()", "SELECT * FROM __hyleon_role_member_list()",
        "SELECT * FROM __hyleon_privilege_list()",
        "SELECT * FROM __hyleon_bootstrap_role('root', 'verifier')"}) {
    ExecuteExpectErrorContaining(db, sql, "requires the metadata store to be configured");
  }
}

TEST_CASE("bound statement gate enforces table privileges and privileged operations", "[auth]") {
  PlanFixture fixture("auth_bound_gate");
  fixture.CreateCatalog("gate_db", "CREATE TABLE gate_db.public.events (id BIGINT)");
  auto& db = fixture.Db();
  auto& store = StoreOf(fixture);

  const auto admin = CreateRole(store, "gate_admin", true, true);
  const auto owner = CreateRole(store, "gate_owner", false, true);
  const auto analyst = CreateRole(store, "gate_analyst", false, true);
  const auto group = CreateRole(store, "gate_group", false, false);

  CatalogInfo catalog;
  REQUIRE(store.GetCatalog("gate_db", catalog));
  SchemaInfo schema;
  REQUIRE(store.GetSchema(catalog.id, "public", schema));
  TableInfo table;
  REQUIRE(store.GetTable(schema.id, "events", table));
  REQUIRE((store.SetOwner("catalog", catalog.id, owner.id) == WriteResult::Changed));
  REQUIRE((store.SetOwner("schema", schema.id, owner.id) == WriteResult::Changed));
  REQUIRE((store.SetOwner("table", table.id, owner.id) == WriteResult::Changed));

  RoleMemberInfo membership;
  REQUIRE((store.GrantRole(group.id, analyst.id, admin.id, membership) == WriteResult::Changed));

  AuthenticateAs(fixture, analyst);
  RequireFailure(db, "SELECT count(*) FROM gate_db.public.events", "permission denied", "42501");

  GrantTablePrivilege(store, table.id, group.id, "SELECT", owner.id);
  REQUIRE((QueryRowsAsText(db, "SELECT count(*) FROM gate_db.public.events") ==
           std::vector<std::string>{"0"}));

  REQUIRE((store.RevokePrivilege("table", table.id, group.id, "SELECT") == WriteResult::Changed));
  RequireFailure(db, "SELECT count(*) FROM gate_db.public.events", "permission denied", "42501");

  RequireFailure(db, "INSERT INTO gate_db.public.events VALUES (1)", "permission denied", "42501");
  GrantTablePrivilege(store, table.id, group.id, "INSERT", owner.id);
  Execute(db, "INSERT INTO gate_db.public.events VALUES (1)");
  REQUIRE((store.RevokePrivilege("table", table.id, group.id, "INSERT") == WriteResult::Changed));
  RequireFailure(db, "INSERT INTO gate_db.public.events VALUES (2)", "permission denied", "42501");

  GrantTablePrivilege(store, table.id, group.id, "UPDATE", owner.id);
  const auto update_plan = db.Prepare("UPDATE gate_db.public.events SET id = 2 WHERE id = 1");
  REQUIRE(update_plan);
  INFO("update error: " << (update_plan->HasError() ? update_plan->GetError() : ""));
  REQUIRE(!update_plan->HasError());
  REQUIRE((store.RevokePrivilege("table", table.id, group.id, "UPDATE") == WriteResult::Changed));
  const auto updated_denied = db.Prepare("UPDATE gate_db.public.events SET id = 2 WHERE id = 1");
  REQUIRE(updated_denied->HasError());
  REQUIRE((updated_denied->GetError().find("permission denied") != std::string::npos));

  GrantTablePrivilege(store, table.id, group.id, "DELETE", owner.id);
  const auto delete_plan = db.Prepare("DELETE FROM gate_db.public.events WHERE id = 1");
  REQUIRE(!delete_plan->HasError());
  const auto delete_read_ref = db.Prepare(
      "DELETE FROM gate_db.public.events WHERE id IN "
      "(SELECT id FROM gate_db.public.events)");
  REQUIRE(delete_read_ref->HasError());
  INFO("delete read ref error: " << delete_read_ref->GetError());
  REQUIRE((delete_read_ref->GetError().find("permission denied") != std::string::npos));
  REQUIRE((store.RevokePrivilege("table", table.id, group.id, "DELETE") == WriteResult::Changed));
  REQUIRE(db.Prepare("DELETE FROM gate_db.public.events WHERE id = 1")->HasError());

  AuthenticateAs(fixture, owner);
  Execute(db, "SELECT count(*) FROM gate_db.public.events");

  AuthenticateAs(fixture, admin);
  Execute(db, "SELECT count(*) FROM gate_db.public.events");

  MakeInternal(fixture);
  Execute(db, "CREATE VIEW gate_view AS SELECT 1 AS x");

  AuthenticateAs(fixture, analyst);
  REQUIRE((QueryRowsAsText(db, "SELECT count(*) FROM range(3)") == std::vector<std::string>{"3"}));
  Execute(db, "CREATE OR REPLACE TEMPORARY MACRO current_user() AS 'guard_analyst'");
  RequireFailure(db, "SET GLOBAL hyleon_metadata_backend = 'duckdb'", "permission denied", "42501");
  RequireFailure(db, "SET active_grammar_extensions = ['physical_ai']", "permission denied",
                 "42501");
  RequireFailure(db, "CREATE VIEW gate_view_two AS SELECT 1 AS x", "permission denied", "42501");
  RequireFailure(db, "DROP VIEW gate_view", "permission denied", "42501");
  RequireFailure(db, "CREATE SEQUENCE gate_sequence", "permission denied", "42501");
  RequireFailure(db,
                 "ATTACH " + SqlLiteral(fixture.Path("stolen_lake")) + " AS stolen (TYPE LANCE)",
                 "permission denied", "42501");
  RequireFailure(db, "COPY (SELECT 1) TO " + SqlLiteral(fixture.Path("out.csv")) + " (FORMAT CSV)",
                 "permission denied", "42501");
  RequireFailure(db, "SELECT * FROM glob('*')", "permission denied", "42501");
  RequireFailure(db, "SELECT * FROM __hyleon_role_list()", "permission denied", "42501");

  RoleUpdate disable;
  disable.can_login = false;
  RoleInfo altered;
  REQUIRE((store.AlterRole(analyst.name, disable, altered) == WriteResult::Changed));
  RequireFailure(db, "SELECT 1", "cannot log in", "42501");
  RoleUpdate enable;
  enable.can_login = true;
  REQUIRE((store.AlterRole(analyst.name, enable, altered) == WriteResult::Changed));
  Execute(db, "SELECT 1");

  REQUIRE((store.DropRole(analyst.name) == WriteResult::Changed));
  RequireFailure(db, "SELECT 1", "no longer exists", "42501");
}
