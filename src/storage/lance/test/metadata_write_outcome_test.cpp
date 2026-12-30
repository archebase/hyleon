#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "hyleon/metadata/metadata_store.hpp"

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

#include "catch.hpp"

#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "lance_test_support.hpp"
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::Execute;
using ::hyleon::testing::PlanFixture;

void PurgeOnce(duckdb::Connection& connection, const std::string& table) {
  Execute(connection, "PURGE TABLE " + table);
}

bool TableRowExists(duckdb::Connection& connection, const std::string& catalog_name,
                    const std::string& schema_name, const std::string& table_name) {
  bool exists = false;
  connection.context->RunFunctionInTransaction([&]() {
    auto& store = duckdb::hyleon::storage::lance::sql::GetMetadataStore(*connection.context);
    auto name_matches = [&](const ::hyleon::metadata::TableInfo& table) {
      return table.name == table_name;
    };
    auto scan_schema = [&](int64_t schema_id) {
      for (auto& table : store.ListTables(schema_id)) {
        if (name_matches(table)) {
          exists = true;
        }
      }
      for (auto& table : store.ListDroppedTables(schema_id)) {
        if (name_matches(table)) {
          exists = true;
        }
      }
    };
    ::hyleon::metadata::CatalogInfo catalog;
    if (!store.GetCatalog(catalog_name, catalog)) {
      return;
    }
    ::hyleon::metadata::SchemaInfo schema;
    if (store.GetSchema(catalog.id, schema_name, schema)) {
      scan_schema(schema.id);
      return;
    }
    for (auto& dropped : store.ListDroppedSchemas(catalog.id)) {
      if (dropped.name == schema_name) {
        scan_schema(dropped.id);
      }
    }
  });
  return exists;
}

}

TEST_CASE("purging a dropped table twice reports the row as gone", "[metadata_write_outcome]") {
  PlanFixture fixture("metadata_purge_twice");
  auto& db = fixture.Db();
  fixture.CreateCatalog("purge_twice", "CREATE TABLE purge_twice.public.events (id BIGINT)");
  Execute(db, "INSERT INTO purge_twice.public.events VALUES (1), (2)");
  Execute(db, "DROP TABLE purge_twice.public.events");

  PurgeOnce(db, "purge_twice.public.events");
  ExecuteExpectErrorContaining(db, "PURGE TABLE purge_twice.public.events", "does not exist");
}

TEST_CASE("a purged row is gone rather than a tombstone that cannot be dropped",
          "[metadata_write_outcome]") {
  PlanFixture fixture("metadata_purge_absent");
  auto& db = fixture.Db();
  fixture.CreateCatalog("purge_absent", "CREATE TABLE purge_absent.public.events (id BIGINT)");

  Execute(db, "DROP TABLE purge_absent.public.events");
  PurgeOnce(db, "purge_absent.public.events");

  REQUIRE((!TableRowExists(db, "purge_absent", "public", "events")));
}

TEST_CASE("dropping a database detaches it, keeps its datasets and restores both",
          "[metadata_write_outcome]") {
  PlanFixture fixture("metadata_drop_database");
  auto& db = fixture.Db();
  fixture.CreateCatalog("drop_db", "CREATE TABLE drop_db.public.events (id BIGINT)");
  Execute(db, "INSERT INTO drop_db.public.events VALUES (1)");

  Execute(db, "DROP DATABASE drop_db");

  const auto attached =
      Scalar(db, "SELECT count(*) FROM duckdb_databases() WHERE database_name = 'drop_db'");
  REQUIRE((attached == "0"));
  ExecuteExpectErrorContaining(db, "SELECT count(*) FROM drop_db.public.events", "does not exist");
  REQUIRE((std::filesystem::exists(fixture.Path("lake/events.lance"))));

  Execute(db, "RESTORE DATABASE drop_db");
  REQUIRE((Scalar(db, "SELECT count(*) FROM drop_db.public.events") == "1"));

  Execute(db, "DROP DATABASE drop_db");
  Execute(db, "PURGE DATABASE drop_db");
  REQUIRE((!std::filesystem::exists(fixture.Path("lake/events.lance"))));
}

TEST_CASE("a restored table reports the name as taken instead of missing",
          "[metadata_write_outcome]") {
  PlanFixture fixture("metadata_restore_live");
  auto& db = fixture.Db();
  fixture.CreateCatalog("restore_live", "CREATE TABLE restore_live.public.events (id BIGINT)");

  ExecuteExpectErrorContaining(db, "RESTORE TABLE restore_live.public.events", "already exists");
}

TEST_CASE("a tombstoned name is not a create's to take", "[metadata_write_outcome]") {
  PlanFixture fixture("metadata_tombstone_taken");
  auto& db = fixture.Db();
  fixture.CreateCatalog("tombstone_taken",
                        "CREATE TABLE tombstone_taken.public.events (id BIGINT)");
  Execute(db, "INSERT INTO tombstone_taken.public.events VALUES (7)");
  Execute(db, "DROP TABLE tombstone_taken.public.events");

  ExecuteExpectErrorContaining(db, "CREATE TABLE tombstone_taken.public.events (id BIGINT)",
                               "already exists");

  Execute(db, "RESTORE TABLE tombstone_taken.public.events");
  REQUIRE((Scalar(db, "SELECT sum(id) FROM tombstone_taken.public.events") == "7"));
}
