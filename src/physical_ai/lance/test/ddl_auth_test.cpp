#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "lance_metadata_store.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/session_identity.hpp"
#include "physical_ai/lance/test/lance_test_support.hpp"
#include "physical_ai/test_support/plan_fixture.hpp"
#include "test_support/test_helpers.hpp"

#include "catch.hpp"

#include <functional>
#include <string>

namespace {

using hyleon::testing::Execute;
using hyleon::testing::PlanFixture;
using hyleon::testing::QueryError;
using hyleon::testing::SqlLiteral;

void RequirePermissionDenied(duckdb::Connection& connection, const std::string& sql) {
  auto error = QueryError(connection, sql);
  INFO("statement: " << sql);
  INFO("error: " << error);
  REQUIRE(!error.empty());
  REQUIRE((error.find("Permission Error") != std::string::npos));
}

void RunWithStore(duckdb::Connection& connection,
                  const std::function<void(hyleon::metadata::MetadataStore&)>& callback) {
  connection.context->RunFunctionInTransaction(
      [&] { callback(duckdb::GetMetadataStore(*connection.context)); });
}

hyleon::metadata::RoleInfo CreateRole(duckdb::Connection& connection, const std::string& name,
                                      bool superuser) {
  hyleon::metadata::RoleInfo role;
  RunWithStore(connection, [&](hyleon::metadata::MetadataStore& store) {
    hyleon::metadata::RoleInfo input;
    input.name = name;
    input.superuser = superuser;
    input.can_login = true;
    REQUIRE((store.CreateRole(input) == hyleon::metadata::WriteResult::Changed));
    role = input;
  });
  REQUIRE(role.id > 0);
  return role;
}

void ActAs(duckdb::Connection& connection, const hyleon::metadata::RoleInfo& role) {
  hyleon::auth::InstallSessionIdentity(*connection.context, role.id, role.name, role.superuser);
}

void Grant(duckdb::Connection& connection, const char* object_type, int64_t object_id,
           const hyleon::metadata::RoleInfo& grantee, const hyleon::metadata::RoleInfo& grantor,
           const char* privilege) {
  RunWithStore(connection, [&](hyleon::metadata::MetadataStore& store) {
    hyleon::metadata::PrivilegeInfo privilege_info;
    privilege_info.object_type = object_type;
    privilege_info.object_id = object_id;
    privilege_info.role_id = grantee.id;
    privilege_info.privilege = privilege;
    privilege_info.grantor_id = grantor.id;
    REQUIRE((store.GrantPrivilege(privilege_info) == hyleon::metadata::WriteResult::Changed));
  });
}

hyleon::metadata::CatalogInfo CatalogRow(duckdb::Connection& connection, const std::string& name) {
  hyleon::metadata::CatalogInfo catalog;
  RunWithStore(connection, [&](hyleon::metadata::MetadataStore& store) {
    REQUIRE(store.GetCatalog(name, catalog));
  });
  return catalog;
}

hyleon::metadata::SchemaInfo SchemaRow(duckdb::Connection& connection, int64_t catalog_id,
                                       const std::string& name) {
  hyleon::metadata::SchemaInfo schema;
  RunWithStore(connection, [&](hyleon::metadata::MetadataStore& store) {
    REQUIRE(store.GetSchema(catalog_id, name, schema));
  });
  return schema;
}

hyleon::metadata::TableInfo TableRow(duckdb::Connection& connection, int64_t schema_id,
                                     const std::string& name) {
  hyleon::metadata::TableInfo table;
  RunWithStore(connection, [&](hyleon::metadata::MetadataStore& store) {
    REQUIRE(store.GetTable(schema_id, name, table));
  });
  return table;
}

hyleon::metadata::TableInfo DroppedTableRow(duckdb::Connection& connection, int64_t schema_id,
                                            const std::string& name) {
  hyleon::metadata::TableInfo table;
  RunWithStore(connection, [&](hyleon::metadata::MetadataStore& store) {
    REQUIRE(store.GetDeletedTable(schema_id, name, table));
  });
  return table;
}

size_t TablePrivilegeCount(duckdb::Connection& connection, int64_t table_id) {
  size_t count = 0;
  RunWithStore(connection, [&](hyleon::metadata::MetadataStore& store) {
    count = store.ListPrivileges("table", table_id).size();
  });
  return count;
}

}  // namespace

TEST_CASE("DDL owners and permissions follow catalog, schema and table roles", "[ddl_auth]") {
  PlanFixture fixture("ddl_auth");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(db, "SET hyleon_metadata_path = " + fixture.Quoted("metadata.duckdb"));

  const auto admin = CreateRole(db, "admin", true);
  const auto alice = CreateRole(db, "alice", false);
  const auto bob = CreateRole(db, "bob", false);
  ActAs(db, admin);

  Execute(db, "CREATE DATABASE authdb LOCATION " + fixture.Quoted("lake"));
  const auto catalog = CatalogRow(db, "authdb");
  REQUIRE((catalog.owner_id == admin.id));

  ActAs(db, alice);
  RequirePermissionDenied(db, "CREATE SCHEMA authdb.blocked");
  ActAs(db, bob);
  RequirePermissionDenied(db, "CREATE SCHEMA authdb.blocked");

  Grant(db, "catalog", catalog.id, alice, admin, "CREATE");
  ActAs(db, alice);
  Execute(db, "CREATE SCHEMA authdb.s");
  const auto schema = SchemaRow(db, catalog.id, "s");
  REQUIRE((schema.owner_id == alice.id));

  ActAs(db, bob);
  RequirePermissionDenied(db, "CREATE TABLE authdb.s.t_bob (id INTEGER)");
  Grant(db, "schema", schema.id, bob, admin, "CREATE");
  ActAs(db, bob);
  Execute(db, "CREATE TABLE authdb.s.t_bob (id INTEGER)");
  const auto bob_table = TableRow(db, schema.id, "t_bob");
  REQUIRE((bob_table.owner_id == bob.id));

  ActAs(db, alice);
  Execute(db, "CREATE TABLE authdb.s.t_alice (id INTEGER)");
  const auto alice_table = TableRow(db, schema.id, "t_alice");
  REQUIRE((alice_table.owner_id == alice.id));

  Execute(db, "BEGIN");
  Execute(db, "CREATE TABLE authdb.s.t_tx (id INTEGER)");
  Execute(db, "COMMIT");
  const auto tx_table = TableRow(db, schema.id, "t_tx");
  REQUIRE((tx_table.owner_id == alice.id));

  Execute(db, "CREATE TABLE authdb.s.t_ctas AS SELECT 1 AS id");
  const auto ctas_table = TableRow(db, schema.id, "t_ctas");
  REQUIRE((ctas_table.owner_id == alice.id));

  ActAs(db, bob);
  Execute(db, "CREATE OR REPLACE TABLE authdb.s.t_ctas AS SELECT 2 AS id");
  const auto replaced_table = TableRow(db, schema.id, "t_ctas");
  REQUIRE((replaced_table.owner_id == bob.id));

  Execute(db, "DROP TABLE authdb.s.t_ctas");
  ActAs(db, bob);
  RequirePermissionDenied(db, "DROP TABLE authdb.s.t_alice");
  RequirePermissionDenied(db, "ALTER TABLE authdb.s.t_alice RENAME TO t_stolen");
  RequirePermissionDenied(db, "CREATE INDEX alice_idx ON authdb.s.t_alice USING BTREE (id)");
  RequirePermissionDenied(db, "OPTIMIZE authdb.s.t_alice");
  RequirePermissionDenied(db, "ANALYZE TABLE authdb.s.t_alice");

  ActAs(db, alice);
  Execute(db, "CREATE INDEX alice_idx ON authdb.s.t_alice USING BTREE (id)");
  Execute(db, "ANALYZE TABLE authdb.s.t_alice");
  Execute(db, "ALTER TABLE authdb.s.t_alice RENAME TO t_renamed");
  const auto renamed = TableRow(db, schema.id, "t_renamed");
  REQUIRE((renamed.owner_id == alice.id));
  Grant(db, "table", renamed.id, bob, admin, "SELECT");
  REQUIRE((TablePrivilegeCount(db, renamed.id) == 1));

  ActAs(db, bob);
  RequirePermissionDenied(db, "DROP INDEX alice_idx");

  ActAs(db, alice);
  Execute(db, "DROP TABLE authdb.s.t_renamed");
  const auto dropped = DroppedTableRow(db, schema.id, "t_renamed");
  REQUIRE((dropped.owner_id == alice.id));
  REQUIRE((TablePrivilegeCount(db, renamed.id) == 1));

  ActAs(db, bob);
  RequirePermissionDenied(db, "RESTORE TABLE authdb.s.t_renamed");
  RequirePermissionDenied(db, "PURGE TABLE authdb.s.t_renamed");

  ActAs(db, alice);
  Execute(db, "RESTORE TABLE authdb.s.t_renamed");
  const auto restored = TableRow(db, schema.id, "t_renamed");
  REQUIRE((restored.owner_id == alice.id));
  REQUIRE((TablePrivilegeCount(db, renamed.id) == 1));

  ActAs(db, alice);
  Execute(db, "DROP TABLE authdb.s.t_renamed");
  Execute(db, "PURGE TABLE authdb.s.t_renamed");
  REQUIRE((TablePrivilegeCount(db, renamed.id) == 0));

  RequirePermissionDenied(db, "DROP SCHEMA authdb.s");
  ActAs(db, bob);
  RequirePermissionDenied(db, "DROP DATABASE authdb");
  RequirePermissionDenied(db, "CREATE DATABASE otherdb LOCATION " + fixture.Quoted("other_lake"));

  ActAs(db, admin);
  Execute(db, "DROP SCHEMA authdb.s");
  Execute(db, "DROP DATABASE authdb");
}
