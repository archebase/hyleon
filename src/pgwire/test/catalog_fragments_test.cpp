#include "duckdb/hyleon/storage/lance/catalog/display_cache.hpp"
#include "hyleon/common/detail/internal_names.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/pgwire/catalog_internal.hpp"

#include "hyleon/pgwire/catalog_display.hpp"
#include "pg_compat_fixture.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/hyleon/storage/lance/catalog/display.hpp"
#include "hyleon/metadata/metadata_store.hpp"
using namespace ::hyleon::common::detail;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;

namespace {

using ::duckdb::hyleon::storage::lance::catalog::FragmentCacheWriteOutcome;
using ::duckdb::hyleon::storage::lance::catalog::WriteFragmentCacheWithCas;
using ::hyleon::metadata::CatalogInfo;
using ::hyleon::metadata::CatalogOwnership;
using ::hyleon::metadata::CatalogStorage;
using ::hyleon::metadata::MetadataBackend;
using ::hyleon::metadata::MetadataConfig;
using ::hyleon::metadata::MetadataStore;
using ::hyleon::metadata::SchemaInfo;
using ::hyleon::metadata::TableInfo;
using ::hyleon::metadata::WriteResult;
using ::hyleon::pgwire::CatalogDisplaySource;
using ::hyleon::pgwire::FragmentDisplay;

duckdb::unique_ptr<duckdb::QueryResult> RunSql(duckdb::Connection& connection,
                                               const std::string& sql) {
  auto result = connection.Query(::hyleon::common::detail::QualifyHelperSql(sql));
  if (result == nullptr || result->HasError()) {
    FAIL("statement failed: " << sql << ": "
                              << (result == nullptr ? std::string("no result")
                                                    : result->GetError()));
  }
  return result;
}

std::string ScalarText(duckdb::Connection& connection, const std::string& sql) {
  auto result = RunSql(connection, sql);
  REQUIRE((result->RowCount() == 1));
  auto value = result->Collection().GetValue(0, 0);
  return value.IsNull() ? std::string() : value.ToString();
}

std::vector<FragmentDisplay> ListFragments(duckdb::Connection& connection,
                                           CatalogDisplaySource& source, int64_t relation_oid) {
  std::vector<FragmentDisplay> rows;
  connection.context->RunFunctionInTransaction(
      [&]() { rows = source.ListFragments(*connection.context, relation_oid); });
  return rows;
}

std::vector<FragmentDisplay> ListFragments(duckdb::Connection& connection,
                                           CatalogDisplaySource& source,
                                           const std::string& relation_name,
                                           const std::string& default_database) {
  std::vector<FragmentDisplay> rows;
  connection.context->RunFunctionInTransaction(
      [&]() { rows = source.ListFragments(*connection.context, relation_name, default_database); });
  return rows;
}

struct FragmentsFixture {
  FragmentsFixture() {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory, error);
    MetadataConfig config;
    config.backend = MetadataBackend::Duckdb;
    config.path = (directory / "metadata.duckdb").string();
    store = ::hyleon::metadata::CreateMetadataStore(config);
    store->Initialize();
    RunSql(connection(),
           "SET hyleon_metadata_path = '" + (directory / "metadata.duckdb").string() + "'");
  }

  ~FragmentsFixture() {
    ::hyleon::pgwire::SetCatalogDisplaySource(nullptr);
    store.reset();
    std::error_code error;
    std::filesystem::remove_all(directory, error);
  }

  FragmentsFixture(const FragmentsFixture&) = delete;
  FragmentsFixture& operator=(const FragmentsFixture&) = delete;
  FragmentsFixture(FragmentsFixture&&) = delete;
  FragmentsFixture& operator=(FragmentsFixture&&) = delete;

  duckdb::Connection& connection() {
    return compat.connection;
  }

  void CreateTable(CatalogOwnership ownership, const std::string& catalog_name,
                   TableInfo& table) const {
    CatalogInfo catalog;
    REQUIRE(
        (store->CreateCatalog(catalog_name, (directory / "lake").string(), CatalogStorage::Local,
                              ownership, "", catalog) == WriteResult::Changed));
    SchemaInfo schema;
    REQUIRE((store->CreateSchema(catalog.id, "main", "main", schema) == WriteResult::Changed));
    const std::string dataset = (std::filesystem::path(HYLEON_TEST_SOURCE_DIR) /
                                 "src/storage/lance/test/data/test_data.lance")
                                    .string();
    REQUIRE(
        (store->CreateTable(schema.id, "events", dataset, "s1", table) == WriteResult::Changed));
  }

  ::hyleon::testing::CatalogCompatFixture compat;
  std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon_pgwire_catalog_fragments_test";
  std::unique_ptr<MetadataStore> store;
};

}

TEST_CASE("the metadata display caches fragments and rebuilds on version change",
          "[pgwire_catalog_compat]") {
  FragmentsFixture fixture;
  TableInfo table;
  fixture.CreateTable(CatalogOwnership::Managed, "fragments_catalog", table);
  auto source = duckdb::hyleon::storage::lance::catalog::CreateMetadataCatalogDisplaySource();
  ::hyleon::pgwire::SetCatalogDisplaySource(source);

  auto rebuilt = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE(!rebuilt.empty());
  TableInfo cached;
  REQUIRE(fixture.store->GetTableById(table.id, cached));
  REQUIRE((cached.fragments_version > 0));
  REQUIRE((cached.catalog_fragments_json == ::hyleon::pgwire::SerializeFragmentsJson(rebuilt)));
  const int64_t latest = cached.fragments_version;

  const std::string sentinel = R"([{"fragment_id":42,"num_rows":7,"disk_bytes":99}])";
  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, sentinel, latest, latest) ==
           WriteResult::Changed));
  auto hit = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE((hit.size() == 1));
  REQUIRE((hit[0].fragment_id == 42));
  REQUIRE((hit[0].num_rows == 7));
  REQUIRE((hit[0].disk_bytes == 99));
  REQUIRE((ScalarText(fixture.connection(), "SELECT __hyleon_relation_fragments_json(" +
                                                std::to_string(table.id) +
                                                ", current_database())") == sentinel));
  TableInfo after_hit;
  REQUIRE(fixture.store->GetTableById(table.id, after_hit));
  REQUIRE((after_hit.catalog_fragments_json == sentinel));
  REQUIRE((after_hit.fragments_version == latest));

  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, sentinel, latest - 1, latest) ==
           WriteResult::Changed));
  auto rebuilt_again = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE((rebuilt_again.size() != 1 || rebuilt_again[0].fragment_id != 42));
  TableInfo after_rebuild;
  REQUIRE(fixture.store->GetTableById(table.id, after_rebuild));
  REQUIRE((after_rebuild.fragments_version == latest));
  REQUIRE((after_rebuild.catalog_fragments_json != sentinel));
  REQUIRE((after_rebuild.catalog_fragments_json ==
           ::hyleon::pgwire::SerializeFragmentsJson(rebuilt_again)));

  const std::string unknown = R"([{"fragment_id":7,"num_rows":null,"disk_bytes":null}])";
  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, unknown, latest, latest) ==
           WriteResult::Changed));
  auto unknown_rows = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE((unknown_rows.size() == 1));
  REQUIRE((unknown_rows[0].fragment_id == 7));
  REQUIRE((unknown_rows[0].num_rows == -1));
  REQUIRE((unknown_rows[0].disk_bytes == -1));
  REQUIRE((ScalarText(fixture.connection(), "SELECT __hyleon_relation_fragments_json(" +
                                                std::to_string(table.id) +
                                                ", current_database())") == unknown));

  REQUIRE((fixture.store->RenameTable(table.id, "renamed", table.version) ==
           TableUpdateResult::Updated));
  REQUIRE((ScalarText(fixture.connection(),
                      "SELECT __hyleon_relation_fragments_json("
                      "'fragments_catalog.main.renamed', 'other_database')") == unknown));
  auto by_name = ListFragments(fixture.connection(), *source, "main.renamed", "fragments_catalog");
  REQUIRE((by_name.size() == 1));
  REQUIRE((by_name[0].fragment_id == 7));
  REQUIRE((by_name[0].disk_bytes == -1));
  auto old_name =
      ListFragments(fixture.connection(), *source, "fragments_catalog.main.events", "other");
  REQUIRE(old_name.empty());
  REQUIRE(ScalarText(fixture.connection(),
                     "SELECT __hyleon_relation_fragments_json("
                     "'fragments_catalog.main.events', 'other_database')")
              .empty());

  TableInfo read_only_table;
  fixture.CreateTable(CatalogOwnership::ReadOnly, "fragments_read_only", read_only_table);
  auto read_only_rows = ListFragments(fixture.connection(), *source, read_only_table.id);
  REQUIRE(!read_only_rows.empty());
  TableInfo read_only_cached;
  REQUIRE(fixture.store->GetTableById(read_only_table.id, read_only_cached));
  REQUIRE(read_only_cached.catalog_fragments_json.empty());
  REQUIRE((read_only_cached.fragments_version == 0));
}

TEST_CASE("fragment cache CAS resolves conflicts and missing tables", "[pgwire_catalog_compat]") {
  FragmentsFixture fixture;
  TableInfo table;
  fixture.CreateTable(CatalogOwnership::Managed, "cas_catalog", table);
  const std::string initial = R"([{"fragment_id":1,"num_rows":1,"disk_bytes":1}])";
  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, initial, 5, 0) ==
           WriteResult::Changed));
  const std::string refreshed = R"([{"fragment_id":2,"num_rows":2,"disk_bytes":2}])";
  const std::vector<FragmentDisplay> manifest_rows{{2, 2, 2}};

  auto same_version = WriteFragmentCacheWithCas(*fixture.connection().context, *fixture.store,
                                                table.id, 0, refreshed, 5, manifest_rows);
  REQUIRE((same_version.outcome == FragmentCacheWriteOutcome::CacheHit));
  REQUIRE((same_version.attempts == 1));
  REQUIRE((same_version.json == initial));
  REQUIRE((same_version.fragments.size() == 1));
  REQUIRE((same_version.fragments[0].fragment_id == 1));
  TableInfo after_same;
  REQUIRE(fixture.store->GetTableById(table.id, after_same));
  REQUIRE((after_same.fragments_version == 5));
  REQUIRE((after_same.catalog_fragments_json == initial));

  auto retried = WriteFragmentCacheWithCas(*fixture.connection().context, *fixture.store, table.id,
                                           0, refreshed, 9, manifest_rows);
  REQUIRE((retried.outcome == FragmentCacheWriteOutcome::Changed));
  REQUIRE((retried.attempts == 2));
  REQUIRE((retried.json == refreshed));
  TableInfo after_retry;
  REQUIRE(fixture.store->GetTableById(table.id, after_retry));
  REQUIRE((after_retry.fragments_version == 9));
  REQUIRE((after_retry.catalog_fragments_json == refreshed));

  TableInfo dropped;
  fixture.CreateTable(CatalogOwnership::Managed, "cas_dropped_catalog", dropped);
  REQUIRE((fixture.store->DropTable(dropped.schema_id, "events") == WriteResult::Changed));
  auto missing = WriteFragmentCacheWithCas(*fixture.connection().context, *fixture.store,
                                           dropped.id, 0, refreshed, 9, manifest_rows);
  REQUIRE((missing.outcome == FragmentCacheWriteOutcome::NotFound));
  REQUIRE((missing.fragments.size() == 1));
  REQUIRE((missing.fragments[0].fragment_id == 2));
  REQUIRE((missing.json == refreshed));

  auto source = duckdb::hyleon::storage::lance::catalog::CreateMetadataCatalogDisplaySource();
  ::hyleon::pgwire::SetCatalogDisplaySource(source);
  auto manifest = ListFragments(fixture.connection(), *source, dropped.id);
  REQUIRE(!manifest.empty());
  TableInfo dropped_after;
  REQUIRE(fixture.store->GetDeletedTable(dropped.schema_id, "events", dropped_after));
  REQUIRE(dropped_after.catalog_fragments_json.empty());
  REQUIRE((dropped_after.fragments_version == 0));
}

TEST_CASE("a fragment cache entry that is not a JSON array reads as no fragments",
          "[pgwire_catalog_compat]") {
  FragmentsFixture fixture;
  TableInfo table;
  fixture.CreateTable(CatalogOwnership::Managed, "invalid_fragments_catalog", table);
  auto source = duckdb::hyleon::storage::lance::catalog::CreateMetadataCatalogDisplaySource();
  ::hyleon::pgwire::SetCatalogDisplaySource(source);
  auto rebuilt = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE(!rebuilt.empty());
  TableInfo cached;
  REQUIRE(fixture.store->GetTableById(table.id, cached));
  const int64_t latest = cached.fragments_version;

  const std::string truncated = R"([{"fragment_id":42,"num_rows":7)";
  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, truncated, latest, latest) ==
           WriteResult::Changed));
  REQUIRE(ListFragments(fixture.connection(), *source, table.id).empty());

  const std::string non_array = R"({"fragment_id":42})";
  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, non_array, latest, latest) ==
           WriteResult::Changed));
  REQUIRE(ListFragments(fixture.connection(), *source, table.id).empty());

  const std::string non_object_entry = R"([{"fragment_id":1},42])";
  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, non_object_entry, latest, latest) ==
           WriteResult::Changed));
  REQUIRE(ListFragments(fixture.connection(), *source, table.id).empty());

  const std::string negative_and_oversized =
      R"([{"fragment_id":-5,"num_rows":18446744073709551616,"disk_bytes":null}])";
  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, negative_and_oversized, latest,
                                                      latest) == WriteResult::Changed));
  auto rows = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0].fragment_id == -5));
  REQUIRE((rows[0].num_rows == -1));
  REQUIRE((rows[0].disk_bytes == -1));
}

TEST_CASE("a fragment cache refresh failure is reported", "[pgwire_catalog_compat]") {
  FragmentsFixture fixture;
  auto source = duckdb::hyleon::storage::lance::catalog::CreateMetadataCatalogDisplaySource();
  ::hyleon::pgwire::SetCatalogDisplaySource(source);
  CatalogInfo catalog;
  REQUIRE((fixture.store->CreateCatalog("missing_catalog",
                                        (fixture.directory / "missing_lake").string(),
                                        CatalogStorage::Local, CatalogOwnership::Managed, "",
                                        catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE(
      (fixture.store->CreateSchema(catalog.id, "main", "main", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((fixture.store->CreateTable(schema.id, "events",
                                      (fixture.directory / "missing.lance").string(), "s1",
                                      table) == WriteResult::Changed));
  REQUIRE_THROWS(ListFragments(fixture.connection(), *source, table.id));
}

TEST_CASE("pg_attribute numbers the columns of a dropped table from one",
          "[pgwire_catalog_compat]") {
  FragmentsFixture fixture;
  auto source = duckdb::hyleon::storage::lance::catalog::CreateMetadataCatalogDisplaySource();
  ::hyleon::pgwire::SetCatalogDisplaySource(source);
  CatalogInfo catalog;
  REQUIRE((fixture.store->CreateCatalog("dropped_columns_catalog",
                                        (fixture.directory / "dropped_lake").string(),
                                        CatalogStorage::Local, CatalogOwnership::Managed, "",
                                        catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE(
      (fixture.store->CreateSchema(catalog.id, "main", "main", schema) == WriteResult::Changed));
  const std::string dataset = (fixture.directory / "dropped_lake" / "frames.lance").string();
  RunSql(fixture.connection(),
         "COPY (SELECT 1::INTEGER AS frame_index, 'left'::VARCHAR AS camera) "
         "TO '" +
             dataset + "' (FORMAT lance, mode 'overwrite')");
  TableInfo table;
  REQUIRE((fixture.store->CreateTable(schema.id, "frames", dataset, "s1", table) ==
           WriteResult::Changed));
  REQUIRE((fixture.store->DropTable(schema.id, "frames") == WriteResult::Changed));

  auto result = RunSql(fixture.connection(),
                       "SELECT column_index, column_name FROM pg_catalog.__hyleon_dropped_columns "
                       "WHERE catalog_name = 'dropped_columns_catalog' AND table_id = " +
                           std::to_string(table.id) + " ORDER BY column_index");
  REQUIRE((result->RowCount() == 2));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("1")));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("frame_index")));
  REQUIRE((result->Collection().GetValue(0, 1).ToString() == std::string("2")));
  REQUIRE((result->Collection().GetValue(1, 1).ToString() == std::string("camera")));
}

TEST_CASE("an index oid measures bytes only and lists no fragments", "[pgwire_catalog_compat]") {
  FragmentsFixture fixture;
  auto source = duckdb::hyleon::storage::lance::catalog::CreateMetadataCatalogDisplaySource();
  ::hyleon::pgwire::SetCatalogDisplaySource(source);
  TableInfo table;
  fixture.CreateTable(CatalogOwnership::Managed, "index_display_catalog", table);
  ::hyleon::metadata::IndexInfo index;
  index.table_id = table.id;
  index.name = "events_id_idx";
  index.index_type = "BTREE";
  index.columns_json = R"(["id"])";
  index.params_json = "{}";
  index.details_json = "{}";
  REQUIRE((fixture.store->CreateIndex(index, index) == WriteResult::Changed));
  REQUIRE((fixture.store->UpdateIndex(index.id, 42, 4096, "{}", index.version) ==
           WriteResult::Changed));
  const int64_t index_oid = ::hyleon::pgwire::kHyleonIndexOidBase + index.id;

  ::hyleon::pgwire::DatasetMeasurement by_name;
  int64_t total = 0;
  int64_t reclaimable = 0;
  std::vector<FragmentDisplay> fragments;
  std::string json;
  std::string by_name_json;
  fixture.connection().context->RunFunctionInTransaction([&]() {
    by_name = source->MeasureRelation(*fixture.connection().context, index.name, "");
    total = source->MeasureTotalBytes(*fixture.connection().context, index_oid);
    reclaimable = source->MeasureReclaimableBytes(*fixture.connection().context, index_oid);
    fragments = source->ListFragments(*fixture.connection().context, index_oid);
    json = source->FragmentsJson(*fixture.connection().context, index_oid);
    by_name_json = source->FragmentsJson(*fixture.connection().context, index.name, "");
  });

  REQUIRE((by_name.available));
  REQUIRE((by_name.bytes == 4096));
  REQUIRE((by_name.row_count == -1));
  REQUIRE((total == 4096));
  REQUIRE((reclaimable == 0));
  REQUIRE(fragments.empty());
  REQUIRE(json.empty());
  REQUIRE(by_name_json.empty());
}
