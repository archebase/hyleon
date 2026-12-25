#include "catalog_internal.hpp"
#include "fragment_cache_internal.hpp"
#include "pg_compat_fixture.hpp"
#include "pgwire/catalog_display.hpp"
#include "pgwire/fragment_cache_metrics.hpp"

#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "catch.hpp"

#include "duckdb.hpp"
#include "metadata/metadata_store.hpp"

namespace {

using hyleon::metadata::CatalogInfo;
using hyleon::metadata::CatalogOwnership;
using hyleon::metadata::CatalogStorage;
using hyleon::metadata::MetadataBackend;
using hyleon::metadata::MetadataConfig;
using hyleon::metadata::MetadataStore;
using hyleon::metadata::SchemaInfo;
using hyleon::metadata::TableInfo;
using hyleon::metadata::TableUpdateResult;
using hyleon::metadata::WriteResult;
using hyleon::pgwire::CatalogDisplaySource;
using hyleon::pgwire::FragmentCacheWriteOutcome;
using hyleon::pgwire::FragmentDisplay;
using hyleon::pgwire::WriteFragmentCacheWithCas;

duckdb::unique_ptr<duckdb::QueryResult> RunSql(duckdb::Connection& connection,
                                               const std::string& sql) {
  auto result = connection.Query(sql);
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
    store = hyleon::metadata::CreateMetadataStore(config);
    store->Initialize();
    RunSql(connection(),
           "SET hyleon_metadata_path = '" + (directory / "metadata.duckdb").string() + "'");
  }

  ~FragmentsFixture() {
    hyleon::pgwire::SetCatalogDisplaySource(nullptr);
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
                                 "src/physical_ai/lance/test/data/test_data.lance")
                                    .string();
    REQUIRE(
        (store->CreateTable(schema.id, "events", dataset, "s1", table) == WriteResult::Changed));
  }

  hyleon::pgwire::testing::CatalogCompatFixture compat;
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
  auto source = hyleon::pgwire::CreateMetadataCatalogDisplaySource();
  hyleon::pgwire::SetCatalogDisplaySource(source);

  auto rebuilt = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE(!rebuilt.empty());
  TableInfo cached;
  REQUIRE(fixture.store->GetTableById(table.id, cached));
  REQUIRE((cached.fragments_version > 0));
  REQUIRE((cached.catalog_fragments_json == hyleon::pgwire::SerializeFragmentsJson(rebuilt)));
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
           hyleon::pgwire::SerializeFragmentsJson(rebuilt_again)));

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

struct MetricValue {
  std::string kind;
  double value = 0.0;
  std::string details;
};

MetricValue ReadMetric(duckdb::Connection& connection, const std::string& metric) {
  auto result =
      RunSql(connection,
             "SELECT kind, value, details FROM pg_catalog.hyleon_fragment_cache_metrics() "
             "WHERE metric = '" +
                 metric + "'");
  REQUIRE((result->RowCount() == 1));
  MetricValue value;
  value.kind = result->Collection().GetValue(0, 0).ToString();
  value.value = result->Collection().GetValue(1, 0).GetValue<double>();
  value.details = result->Collection().GetValue(2, 0).ToString();
  return value;
}

TEST_CASE("fragment cache metrics are exposed as a table function", "[pgwire_catalog_compat]") {
  hyleon::pgwire::ResetFragmentCacheMetrics();
  FragmentsFixture fixture;
  TableInfo table;
  fixture.CreateTable(CatalogOwnership::Managed, "metrics_catalog", table);
  auto source = hyleon::pgwire::CreateMetadataCatalogDisplaySource();
  hyleon::pgwire::SetCatalogDisplaySource(source);

  auto all = RunSql(fixture.connection(),
                    "SELECT metric, kind, value, details FROM "
                    "pg_catalog.hyleon_fragment_cache_metrics() ORDER BY metric");
  REQUIRE((all->RowCount() == 6));
  const auto snapshot = hyleon::pgwire::FragmentCacheMetricsSnapshot();
  REQUIRE((snapshot.size() == 6));
  REQUIRE((snapshot[0].metric == "fragments_cache_hit"));
  REQUIRE((snapshot[1].metric == "fragments_cache_refresh"));
  REQUIRE((snapshot[2].metric == "fragments_cache_refresh_seconds"));
  REQUIRE((snapshot[3].metric == "fragments_json_bytes"));
  REQUIRE((snapshot[4].metric == "fragments_version_mismatch"));
  REQUIRE((snapshot[5].metric == "optimize_fragments_selected"));

  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_hit").kind == "counter"));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_hit").value == 0.0));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_hit").details == "{}"));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_refresh").value == 0.0));
  const auto initial_refresh_seconds =
      ReadMetric(fixture.connection(), "fragments_cache_refresh_seconds");
  REQUIRE((initial_refresh_seconds.kind == "histogram"));
  REQUIRE((initial_refresh_seconds.value == 0.0));
  REQUIRE((initial_refresh_seconds.details.find("\"count\":0") != std::string::npos));
  REQUIRE((initial_refresh_seconds.details.find("\"max\":") != std::string::npos));
  const auto initial_json_bytes = ReadMetric(fixture.connection(), "fragments_json_bytes");
  REQUIRE((initial_json_bytes.kind == "gauge"));
  REQUIRE((initial_json_bytes.value == 0.0));
  REQUIRE((initial_json_bytes.details.find("\"last\":0") != std::string::npos));
  REQUIRE((initial_json_bytes.details.find("\"max\":0") != std::string::npos));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_version_mismatch").value == 0.0));
  REQUIRE((ReadMetric(fixture.connection(), "optimize_fragments_selected").value == 0.0));

  auto rebuilt = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE(!rebuilt.empty());
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_hit").value == 0.0));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_refresh").value == 1.0));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_version_mismatch").value == 1.0));
  const auto refreshed_seconds =
      ReadMetric(fixture.connection(), "fragments_cache_refresh_seconds");
  REQUIRE((refreshed_seconds.value >= 0.0));
  REQUIRE((refreshed_seconds.details.find("\"count\":1") != std::string::npos));
  const auto expected_bytes = hyleon::pgwire::SerializeFragmentsJson(rebuilt).size();
  const auto refreshed_json = ReadMetric(fixture.connection(), "fragments_json_bytes");
  REQUIRE((refreshed_json.value == static_cast<double>(expected_bytes)));
  REQUIRE((refreshed_json.details.find("\"last\":" + std::to_string(expected_bytes)) !=
           std::string::npos));

  auto hit = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE((hit.size() == rebuilt.size()));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_hit").value == 1.0));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_refresh").value == 1.0));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_version_mismatch").value == 1.0));

  TableInfo cached;
  REQUIRE(fixture.store->GetTableById(table.id, cached));
  const int64_t latest = cached.fragments_version;
  REQUIRE((fixture.store->UpdateTableCatalogFragments(table.id, "[]", latest - 1, latest) ==
           WriteResult::Changed));
  auto rebuilt_again = ListFragments(fixture.connection(), *source, table.id);
  REQUIRE(!rebuilt_again.empty());
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_hit").value == 1.0));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_refresh").value == 2.0));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_version_mismatch").value == 2.0));
  REQUIRE((ReadMetric(fixture.connection(), "fragments_cache_refresh_seconds")
               .details.find("\"count\":2") != std::string::npos));

  hyleon::pgwire::RecordOptimizeFragmentsSelected(3);
  REQUIRE((ReadMetric(fixture.connection(), "optimize_fragments_selected").value == 3.0));
  hyleon::pgwire::ResetFragmentCacheMetrics();
}

TEST_CASE("a non-finite refresh duration renders as JSON null", "[pgwire_catalog_compat]") {
  hyleon::pgwire::ResetFragmentCacheMetrics();
  hyleon::pgwire::RecordFragmentsCacheRefreshSeconds(std::numeric_limits<double>::infinity());
  const auto snapshot = hyleon::pgwire::FragmentCacheMetricsSnapshot();
  REQUIRE((snapshot[2].metric == "fragments_cache_refresh_seconds"));
  REQUIRE((snapshot[2].details == "{\"count\":1,\"max\":null}"));
  hyleon::pgwire::ResetFragmentCacheMetrics();
}

TEST_CASE("fragment cache CAS resolves conflicts and missing tables", "[pgwire_catalog_compat]") {
  hyleon::pgwire::ResetFragmentCacheMetrics();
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

  auto source = hyleon::pgwire::CreateMetadataCatalogDisplaySource();
  hyleon::pgwire::SetCatalogDisplaySource(source);
  auto manifest = ListFragments(fixture.connection(), *source, dropped.id);
  REQUIRE(!manifest.empty());
  TableInfo dropped_after;
  REQUIRE(fixture.store->GetDeletedTable(dropped.schema_id, "events", dropped_after));
  REQUIRE(dropped_after.catalog_fragments_json.empty());
  REQUIRE((dropped_after.fragments_version == 0));
  hyleon::pgwire::ResetFragmentCacheMetrics();
}

TEST_CASE("a fragment cache entry that is not a JSON array reads as no fragments",
          "[pgwire_catalog_compat]") {
  FragmentsFixture fixture;
  TableInfo table;
  fixture.CreateTable(CatalogOwnership::Managed, "invalid_fragments_catalog", table);
  auto source = hyleon::pgwire::CreateMetadataCatalogDisplaySource();
  hyleon::pgwire::SetCatalogDisplaySource(source);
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
  hyleon::pgwire::ResetFragmentCacheMetrics();
}

TEST_CASE("a fragment cache refresh failure is reported", "[pgwire_catalog_compat]") {
  FragmentsFixture fixture;
  auto source = hyleon::pgwire::CreateMetadataCatalogDisplaySource();
  hyleon::pgwire::SetCatalogDisplaySource(source);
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
  auto source = hyleon::pgwire::CreateMetadataCatalogDisplaySource();
  hyleon::pgwire::SetCatalogDisplaySource(source);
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
  auto source = hyleon::pgwire::CreateMetadataCatalogDisplaySource();
  hyleon::pgwire::SetCatalogDisplaySource(source);
  TableInfo table;
  fixture.CreateTable(CatalogOwnership::Managed, "index_display_catalog", table);
  hyleon::metadata::IndexInfo index;
  index.table_id = table.id;
  index.name = "events_id_idx";
  index.index_type = "BTREE";
  index.columns_json = R"(["id"])";
  index.params_json = "{}";
  index.details_json = "{}";
  REQUIRE((fixture.store->CreateIndex(index, index) == WriteResult::Changed));
  REQUIRE((fixture.store->UpdateIndex(index.id, 42, 4096, "{}", index.version) ==
           WriteResult::Changed));
  const int64_t index_oid = hyleon::pgwire::kHyleonIndexOidBase + index.id;

  hyleon::pgwire::DatasetMeasurement by_name;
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
