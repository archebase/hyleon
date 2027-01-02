#include "../../src/pgwire/detail/session_helpers.hpp"
#include "hyleon/auth/access_control.hpp"
#include "hyleon/pgwire/session_identity.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <fstream>
#include <string>

using namespace hyleon::testing;

TEST_CASE("ordinary roles cannot reach privileged builtin table functions or settings",
          "[authorization_boundary]") {
  PlanFixture fixture("authorization_boundary");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("auth_boundary_db");
  Execute(db, "CREATE TABLE auth_boundary_db.public.secret_table (id BIGINT)");
  Execute(db, "INSERT INTO auth_boundary_db.public.secret_table VALUES (1)");

  const std::string csv_path = fixture.Path("probe.csv");
  {
    std::ofstream file(csv_path);
    file << "id,label\n1,one\n2,two\n";
  }
  const std::string sniff = "SELECT * FROM sniff_csv(" + fixture.Quoted("probe.csv") + ")";
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (" + sniff + ")") == 1));

  Execute(db, "CREATE ROLE probe_reader LOGIN PASSWORD 'reader-password'");
  auto& store = hyleon::auth::RequireMetadataStore(*db.context);
  int64_t role_id = 0;
  for (const auto& role : store.ListRoles()) {
    if (role.name == "probe_reader") {
      role_id = role.id;
    }
  }
  REQUIRE((role_id > 0));
  hyleon::pgwire::InstallSessionIdentity(*db.context, role_id, "probe_reader", false);

  const auto require_denied = [&](const std::string& sql) {
    const auto error = ExecuteExpectError(db, sql);
    INFO("statement: " << sql);
    INFO("error: " << error);
    REQUIRE((error.find("Permission Error") != std::string::npos));
    REQUIRE((error.find("requires a superuser") != std::string::npos));
  };

  require_denied(sniff);
  require_denied(
      "CALL enable_profiling(format='json', save_location=" + fixture.Quoted("profile.json") + ")");
  require_denied(
      "CALL enable_logging(storage='file', storage_path=" + fixture.Quoted("queries.csv") + ")");
  require_denied("SELECT * FROM duckdb_table_sample('auth_boundary_db.public.secret_table')");
  require_denied("SET enable_profiling = 'json'");
  require_denied("SET profiling_output = " + fixture.Quoted("profile.json"));
  require_denied("SET custom_extension_repository = 'https://example.invalid'");
  require_denied("SET GLOBAL threads = 1");
  require_denied("RESET GLOBAL threads");

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM range(3)") == 3));
  REQUIRE((ScalarCount(
               db, "SELECT count(*) FROM duckdb_tables() WHERE table_name = 'secret_table'") == 1));
}

TEST_CASE("demoting a superuser immediately revokes COPY server file access",
          "[authorization_boundary]") {
  PlanFixture fixture("authorization_demotion");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("authorization_demotion_db");
  Execute(db, "CREATE ROLE probe_boss LOGIN SUPERUSER PASSWORD 'boss-password'");
  auto& store = hyleon::auth::RequireMetadataStore(*db.context);
  int64_t role_id = 0;
  for (const auto& role : store.ListRoles()) {
    if (role.name == "probe_boss") {
      role_id = role.id;
    }
  }
  REQUIRE((role_id > 0));
  hyleon::pgwire::InstallSessionIdentity(*db.context, role_id, "probe_boss", true);
  REQUIRE((hyleon::auth::IsSuperuser(*db.context)));
  REQUIRE((hyleon::pgwire::CopyFileAccessAllowed(*db.context)));

  Execute(db, "ALTER ROLE probe_boss NOSUPERUSER");
  REQUIRE((!hyleon::auth::IsSuperuser(*db.context)));
  REQUIRE((!hyleon::pgwire::CopyFileAccessAllowed(*db.context)));

  const auto error =
      ExecuteExpectError(db, "COPY (SELECT 1) TO '" + fixture.Path("leak.csv") + "'");
  REQUIRE((error.find("requires a superuser") != std::string::npos));
}

TEST_CASE("members of an owning role inherit the owner's table privileges",
          "[authorization_boundary]") {
  PlanFixture fixture("authorization_owner_membership");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("owner_member_db");
  Execute(db, "CREATE ROLE owner_superuser SUPERUSER");
  Execute(db, "CREATE ROLE owner_group");
  Execute(db, "CREATE ROLE owner_member LOGIN PASSWORD 'member-password'");
  Execute(db, "GRANT owner_group TO owner_member");
  Execute(db, "GRANT CONNECT ON DATABASE owner_member_db TO owner_member");
  Execute(db, "GRANT USAGE ON SCHEMA owner_member_db.public TO owner_member");
  Execute(db, "CREATE TABLE owner_member_db.public.t (id BIGINT)");
  Execute(db, "INSERT INTO owner_member_db.public.t VALUES (1)");
  Execute(db, "ALTER TABLE owner_member_db.public.t OWNER TO owner_group");

  auto& store = hyleon::auth::RequireMetadataStore(*db.context);
  int64_t member_id = 0;
  for (const auto& role : store.ListRoles()) {
    if (role.name == "owner_member") {
      member_id = role.id;
    }
  }
  REQUIRE((member_id > 0));
  hyleon::pgwire::InstallSessionIdentity(*db.context, member_id, "owner_member", false);

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM owner_member_db.public.t") == 1));
  Execute(db, "ALTER TABLE owner_member_db.public.t ADD COLUMN label VARCHAR");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM owner_member_db.public.t") == 1));
}
