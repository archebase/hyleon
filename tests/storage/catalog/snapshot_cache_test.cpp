#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "storage/catalog/schema_entry.hpp"

#include "catch.hpp"

#include <array>
#include <filesystem>
#include <latch>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace hyleon::storage;
using namespace hyleon::testing;

namespace {

struct SnapshotSchemaFixture {
  explicit SnapshotSchemaFixture(const std::string& case_name)
      : fixture(case_name), db(fixture.Db()) {
    fixture.CreateRegistryDatabase("snapshot_lake");
    duckdb::Catalog* catalog_ptr = nullptr;
    db.context->RunFunctionInTransaction([&]() {
      auto& catalog = duckdb::Catalog::GetCatalog(*db.context, duckdb::Identifier("snapshot_lake"));
      duckdb::EntryLookupInfo const lookup(duckdb::CatalogType::SCHEMA_ENTRY,
                                           duckdb::QualifiedName(duckdb::Identifier("public")));
      auto schema_entry =
          catalog.GetSchema(*db.context, lookup, duckdb::OnEntryNotFound::RETURN_NULL);
      REQUIRE(schema_entry);
      schema = dynamic_cast<LanceSchemaEntry*>(schema_entry.get());
      REQUIRE(schema != nullptr);
      REQUIRE(schema->IsRegistryBacked());
      registry = schema->RegistryCatalog();
      REQUIRE(registry);
      REQUIRE(registry->store != nullptr);
      catalog_ptr = &catalog;
    });
    REQUIRE(catalog_ptr != nullptr);
    catalog = catalog_ptr;
  }

  void RefreshSnapshot() {
    db.context->RunFunctionInTransaction([&]() {
      snapshot_tsn = LanceEnsureTransactionSnapshot(*db.context, *catalog, *registry->store);
    });
    REQUIRE(snapshot_tsn >= 0);
  }

  LanceTableEntry* Lookup(const std::string& table) {
    LanceTableEntry* found = nullptr;
    db.context->RunFunctionInTransaction([&]() {
      found = dynamic_cast<LanceTableEntry*>(
          schema->LookupRegistryTable(*db.context, table, snapshot_tsn).get());
    });
    return found;
  }

  PlanFixture fixture;
  duckdb::Connection& db;
  duckdb::Catalog* catalog = nullptr;
  LanceSchemaEntry* schema = nullptr;
  duckdb::shared_ptr<LanceRegistryCatalog> registry;
  int64_t snapshot_tsn = 0;
};

}

TEST_CASE("a readable registry snapshot table is cached under its name and id",
          "[catalog_snapshot_cache]") {
  SnapshotSchemaFixture fixture("snapshot_cache_readable");
  Execute(fixture.db, "CREATE TABLE snapshot_lake.public.events (id BIGINT)");
  fixture.RefreshSnapshot();

  auto* first = fixture.Lookup("events");
  REQUIRE(first != nullptr);
  REQUIRE_FALSE(first->IsUnreadableDataset());

  auto* second = fixture.Lookup("events");
  REQUIRE(second == first);
}

TEST_CASE("an unreadable registry snapshot table is cached under its name and id",
          "[catalog_snapshot_cache]") {
  SnapshotSchemaFixture fixture("snapshot_cache_unreadable");
  Execute(fixture.db, "CREATE TABLE snapshot_lake.public.broken (id BIGINT)");
  fixture.RefreshSnapshot();
  const auto dataset = fixture.fixture.Path("lake/broken.lance");
  REQUIRE(std::filesystem::exists(dataset));
  std::filesystem::remove_all(dataset);
  REQUIRE_FALSE(std::filesystem::exists(dataset));

  auto* first = fixture.Lookup("broken");
  REQUIRE(first != nullptr);
  REQUIRE(first->IsUnreadableDataset());
  REQUIRE_FALSE(first->UnreadableDatasetError().empty());

  auto* second = fixture.Lookup("broken");
  REQUIRE(second == first);
}

TEST_CASE("concurrent registry snapshot lookups share the cached entry",
          "[catalog_snapshot_cache]") {
  SnapshotSchemaFixture fixture("snapshot_cache_concurrent");
  Execute(fixture.db, "CREATE TABLE snapshot_lake.public.events (id BIGINT)");
  fixture.RefreshSnapshot();

  constexpr int kWorkers = 2;
  for (int iteration = 0; iteration < 8; iteration++) {
    fixture.schema->InvalidateSnapshotEntries();
    std::vector<std::unique_ptr<duckdb::Connection>> connections;
    for (int worker = 0; worker < kWorkers; worker++) {
      connections.push_back(std::make_unique<duckdb::Connection>(*fixture.db.context->db));
    }
    std::latch gate(kWorkers);
    std::array<LanceTableEntry*, kWorkers> results{};
    std::vector<std::thread> workers;
    for (int worker = 0; worker < kWorkers; worker++) {
      auto* connection = connections[static_cast<size_t>(worker)].get();
      workers.emplace_back([&, worker, connection] {
        gate.arrive_and_wait();
        connection->context->RunFunctionInTransaction([&]() {
          results[static_cast<size_t>(worker)] = dynamic_cast<LanceTableEntry*>(
              fixture.schema
                  ->LookupRegistryTable(*connection->context, "events", fixture.snapshot_tsn)
                  .get());
        });
      });
    }
    for (auto& worker : workers) {
      worker.join();
    }
    for (int worker = 0; worker < kWorkers; worker++) {
      REQUIRE(results[static_cast<size_t>(worker)] != nullptr);
    }
    for (int worker = 1; worker < kWorkers; worker++) {
      REQUIRE(results[static_cast<size_t>(worker)] == results[0]);
    }
  }
}
