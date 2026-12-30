#include <utility>
#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <string>
#include <vector>
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;

template <typename Callback>
void InTransaction(PlanFixture& fixture, Callback&& callback) {
  auto& connection = fixture.Db();
  connection.context->RunFunctionInTransaction([&]() {
    std::forward<Callback>(callback)(
        duckdb::hyleon::storage::lance::sql::GetMetadataStore(*connection.context));
  });
}

::hyleon::metadata::TableInfo TableRow(::hyleon::metadata::MetadataStore& store,
                                       const std::string& database, const std::string& table_name) {
  ::hyleon::metadata::CatalogInfo catalog;
  REQUIRE(store.GetCatalog(database, catalog));
  ::hyleon::metadata::SchemaInfo schema;
  REQUIRE(store.GetSchema(catalog.id, "public", schema));
  ::hyleon::metadata::TableInfo table;
  REQUIRE(store.GetTable(schema.id, table_name, table));
  return table;
}

void SeedTableFragments(PlanFixture& fixture, const std::string& database,
                        const std::string& table_name, const std::string& fragments_json) {
  InTransaction(fixture, [&](::hyleon::metadata::MetadataStore& store) {
    const auto table = TableRow(store, database, table_name);
    REQUIRE(
        (store.UpdateTableFragments(table.id, table.dataset_version, fragments_json,
                                    table.version) == ::hyleon::metadata::WriteResult::Changed));
  });
}

void SeedIndexFragments(PlanFixture& fixture, const std::string& database,
                        const std::string& table_name, const std::string& index_name,
                        const std::string& covered_fragments_json,
                        const std::string& uncovered_fragments_json) {
  InTransaction(fixture, [&](::hyleon::metadata::MetadataStore& store) {
    const auto table = TableRow(store, database, table_name);
    ::hyleon::metadata::IndexInfo index;
    index.table_id = table.id;
    index.name = index_name;
    index.index_type = "BTREE";
    index.columns_json = R"(["id"])";
    index.params_json = "{}";
    index.details_json = "{}";
    index.covered_fragments_json = covered_fragments_json;
    index.uncovered_fragments_json = uncovered_fragments_json;
    ::hyleon::metadata::IndexInfo created;
    REQUIRE((store.CreateIndex(index, created) == ::hyleon::metadata::WriteResult::Changed));
  });
}

std::string TableFragmentIds(PlanFixture& fixture, const std::string& database) {
  auto result = fixture.Db().Query(
      "SELECT CAST(fragments AS VARCHAR) FROM test_table_list "
      "WHERE catalog_name = '" +
      database + "'");
  REQUIRE_FALSE(result->HasError());
  auto rows = ::hyleon::testing::Rows(*result);
  REQUIRE((rows.size() == 1));
  return rows[0][0];
}

std::vector<std::string> IndexFragmentIds(PlanFixture& fixture, const std::string& database,
                                          const std::string& index_name) {
  auto result = fixture.Db().Query(
      "SELECT CAST(covered_fragments AS VARCHAR), CAST(uncovered_fragments AS VARCHAR) "
      "FROM test_index_list WHERE catalog_name = '" +
      database + "' AND index_name = '" + index_name + "'");
  REQUIRE_FALSE(result->HasError());
  auto rows = ::hyleon::testing::Rows(*result);
  REQUIRE((rows.size() == 1));
  return rows[0];
}

}

TEST_CASE("the index registry view reads fragment ids from a table's fragments JSON array",
          "[index_fragment_ids]") {
  PlanFixture fixture("index_fragment_ids_reads_array");
  fixture.CreateCatalog("reg", "CREATE TABLE reg.public.events (id BIGINT, label VARCHAR)");
  fixture.InstallIndexListViews();
  Execute(fixture.Db(), "INSERT INTO reg.public.events VALUES (1, 'a'), (2, 'b')");

  SeedTableFragments(fixture, "reg", "events", R"([{"fragment_id":7,"num_rows":2}])");
  REQUIRE((TableFragmentIds(fixture, "reg") == "[7]"));

  SeedTableFragments(fixture, "reg", "events", R"([{"fragment_id":3},{"fragment_id":11}])");
  REQUIRE((TableFragmentIds(fixture, "reg") == "[3, 11]"));
}

TEST_CASE("the index registry view returns no fragment ids for empty or malformed fragments JSON",
          "[index_fragment_ids]") {
  PlanFixture fixture("index_fragment_ids_malformed");
  fixture.CreateCatalog("reg", "CREATE TABLE reg.public.events (id BIGINT, label VARCHAR)");
  fixture.InstallIndexListViews();
  Execute(fixture.Db(), "INSERT INTO reg.public.events VALUES (1, 'a')");

  SeedTableFragments(fixture, "reg", "events", "[]");
  REQUIRE((TableFragmentIds(fixture, "reg") == "[]"));

  SeedTableFragments(fixture, "reg", "events", R"([{"fragment_id":)");
  REQUIRE((TableFragmentIds(fixture, "reg") == "[]"));

  SeedTableFragments(fixture, "reg", "events", R"({"fragment_id":9})");
  REQUIRE((TableFragmentIds(fixture, "reg") == "[]"));
}

TEST_CASE("the index registry view skips object items whose fragment_id is not an integer",
          "[index_fragment_ids]") {
  PlanFixture fixture("index_fragment_ids_non_integer");
  fixture.CreateCatalog("reg", "CREATE TABLE reg.public.events (id BIGINT, label VARCHAR)");
  fixture.InstallIndexListViews();
  Execute(fixture.Db(), "INSERT INTO reg.public.events VALUES (1, 'a')");

  SeedTableFragments(fixture, "reg", "events", R"([{"fragment_id":4},{"fragment_id":"5"}])");
  REQUIRE((TableFragmentIds(fixture, "reg") == "[4]"));

  SeedTableFragments(fixture, "reg", "events", R"([{"fragment_id":4.5},{"fragment_id":7}])");
  REQUIRE((TableFragmentIds(fixture, "reg") == "[7]"));
}

TEST_CASE("the index registry view reads covered and uncovered fragment ids from number arrays",
          "[index_fragment_ids]") {
  PlanFixture fixture("index_fragment_ids_number_array");
  fixture.CreateCatalog("reg", "CREATE TABLE reg.public.events (id BIGINT, label VARCHAR)");
  fixture.InstallIndexListViews();
  Execute(fixture.Db(), "INSERT INTO reg.public.events VALUES (1, 'a')");
  SeedIndexFragments(fixture, "reg", "events", "idx", "[1, 4]", "[7]");
  const auto fragments = IndexFragmentIds(fixture, "reg", "idx");
  REQUIRE((fragments[0] == "[1, 4]"));
  REQUIRE((fragments[1] == "[7]"));
}
