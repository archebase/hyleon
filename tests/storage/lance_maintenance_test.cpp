#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/auth/access_control.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "lance_test_support.hpp"
#include "mem_wal_test_sync.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "catch.hpp"

using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;

void DetachMemWal(PlanFixture& fixture, const std::string& dataset_name, const std::string& catalog,
                  const std::string& table) {
  const auto path = fixture.Path(dataset_name);
  auto* dataset = lance_open_dataset(path.c_str());
  REQUIRE((dataset != nullptr));
  const auto rc = lance_dataset_mem_wal_detach(dataset);
  const int64_t version = lance_dataset_version(dataset);
  lance_close_dataset(dataset);
  REQUIRE((rc == 0));
  ::hyleon::testing::PublishExternalDatasetVersion(fixture.Db(), catalog, "public", table, path,
                                                   version);
}

}

TEST_CASE("MemWAL migration refuses a historical table with duplicate primary keys",
          "[lance_maintenance]") {
  PlanFixture fixture("lance_maintenance_mem_wal_duplicate");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("mw_dup");
  Execute(db, "CREATE TABLE mw_dup.public.dups (id BIGINT PRIMARY KEY, payload BIGINT)");
  DetachMemWal(fixture, "lake/dups.lance", "mw_dup", "dups");
  Execute(db, "INSERT INTO mw_dup.public.dups VALUES (1, NULL), (1, NULL), (2, NULL)");

  const auto first = EnableMemWal(fixture, "mw_dup.public.dups");
  REQUIRE((first.find("primary key column contains duplicate rows") != std::string::npos));
  REQUIRE((first.find("resolve duplicates before enabling MemWAL") != std::string::npos));

  const auto second = EnableMemWal(fixture, "mw_dup.public.dups");
  REQUIRE((second == first));
  const auto count = QueryRowsAsText(db, "SELECT count(*) FROM mw_dup.public.dups");
  REQUIRE((count == std::vector<std::string>{"3"}));
}

TEST_CASE("MemWAL duplicate primary key check spills under a low memory limit",
          "[lance_maintenance]") {
  PlanFixture fixture("lance_maintenance_mem_wal_spill");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("mw_spill");
  Execute(db, "CREATE TABLE mw_spill.public.dups (id BIGINT PRIMARY KEY, payload BIGINT)");
  DetachMemWal(fixture, "lake/dups.lance", "mw_spill", "dups");
  Execute(db,
          "INSERT INTO mw_spill.public.dups "
          "SELECT CAST(i % 2000000 AS BIGINT), NULL::BIGINT FROM range(0, 4000000) t(i)");
  const auto temp = std::filesystem::path(fixture.Path("spill"));
  std::filesystem::create_directories(temp);
  Execute(db, "SET GLOBAL threads = 1");
  Execute(db, "SET GLOBAL memory_limit = '8MB'");
  Execute(db, "SET GLOBAL temp_directory = " + SqlLiteral(temp.string()));

  const auto duplicate = EnableMemWal(fixture, "mw_spill.public.dups");
  REQUIRE((duplicate.find("primary key column contains duplicate rows") != std::string::npos));
}

TEST_CASE("MemWAL duplicate primary key check fails when the spill directory is unusable",
          "[lance_maintenance]") {
  PlanFixture fixture("lance_maintenance_mem_wal_spill_failure");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("mw_spill_fail");
  Execute(db, "CREATE TABLE mw_spill_fail.public.dups (id BIGINT PRIMARY KEY, payload BIGINT)");
  DetachMemWal(fixture, "lake/dups.lance", "mw_spill_fail", "dups");
  Execute(db,
          "INSERT INTO mw_spill_fail.public.dups "
          "SELECT CAST(i % 2000000 AS BIGINT), NULL::BIGINT FROM range(0, 4000000) t(i)");
  Execute(db, "SET GLOBAL threads = 1");
  Execute(db, "SET GLOBAL memory_limit = '8MB'");
  Execute(db, "SET GLOBAL temp_directory = '/proc'");
  const auto spill_failure = EnableMemWal(fixture, "mw_spill_fail.public.dups");
  REQUIRE(!spill_failure.empty());
  REQUIRE((spill_failure.find("primary key column contains duplicate rows") == std::string::npos));
  REQUIRE((spill_failure.find("Failed to check duplicate primary key rows") != std::string::npos));
}

TEST_CASE("Maintenance names a dataset path that has no catalog table entry",
          "[lance_maintenance]") {
  PlanFixture fixture("lance_maintenance_path_target");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("ds.lance");
  Execute(db, "COPY (SELECT 1::BIGINT AS id) TO " + dataset + " (FORMAT lance, mode 'create')");
  const auto optimize = QueryRowsAsText(db, "OPTIMIZE " + dataset);
  REQUIRE((!optimize.empty()));
  REQUIRE((optimize.front().rfind("optimize|", 0) == 0));
  const auto vacuum = QueryRowsAsText(db, "VACUUM " + dataset);
  REQUIRE((!vacuum.empty()));
  REQUIRE((vacuum.front().rfind("vacuum|", 0) == 0));
}

TEST_CASE("bare OPTIMIZE processes every table past the first result batch",
          "[lance_maintenance]") {
  PlanFixture fixture("lance_maintenance_all_tables_batch");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("maint_batch");
  Execute(db, "USE maint_batch");
  Execute(db, "CREATE TABLE maint_batch.public.seed (id BIGINT)");

  auto& store = hyleon::auth::RequireMetadataStore(*db.context);
  hyleon::metadata::CatalogInfo catalog;
  REQUIRE(store.GetCatalog("maint_batch", catalog));
  hyleon::metadata::SchemaInfo schema;
  REQUIRE(store.GetSchema(catalog.id, "public", schema));
  hyleon::metadata::TableInfo seed;
  REQUIRE(store.GetTable(schema.id, "seed", seed));
  for (int index = 0; index < 2048; index++) {
    hyleon::metadata::TableInfo table;
    REQUIRE((store.CreateTable(schema.id, "batch_" + std::to_string(index), seed.location, "",
                               table) == hyleon::metadata::WriteResult::Changed));
  }

  const auto rows = QueryRowsAsText(db, "OPTIMIZE");
  REQUIRE((rows.size() == 2049));
}
