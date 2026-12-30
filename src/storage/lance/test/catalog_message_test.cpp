#include "catch.hpp"

#include <functional>
#include <string>
#include <vector>

#include "../catalog/detail/namespace_create_seam.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "hyleon/metadata/metadata_types.hpp"

using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::index {}
using namespace duckdb::hyleon::storage::lance::index;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::metadata;

namespace {

using duckdb::string;
using ::duckdb::hyleon::storage::lance::LanceNamespaceTableDescription;

}

TEST_CASE("a version conflict names the table and the statement to run again",
          "[catalog_message]") {
  REQUIRE((LanceRegistryUpdateOutcome(TableUpdateResult::Updated, "events",
                                      "ALTER TABLE ... SWAP WITH") == TableUpdateResult::Updated));
  REQUIRE(
      (LanceRegistryUpdateOutcome(TableUpdateResult::NameTaken, "events",
                                  "ALTER TABLE ... SWAP WITH") == TableUpdateResult::NameTaken));
  REQUIRE((LanceRegistryUpdateOutcome(TableUpdateResult::NotFound, "events",
                                      "ALTER TABLE ... SWAP WITH") == TableUpdateResult::NotFound));
  REQUIRE_THROWS_AS(LanceRegistryUpdateOutcome(TableUpdateResult::VersionConflict, "events",
                                               "ALTER TABLE ... SET SCHEMA"),
                    duckdb::SerializationException);
  try {
    LanceRegistryUpdateOutcome(TableUpdateResult::VersionConflict, "events",
                               "ALTER TABLE ... SET SCHEMA");
    FAIL("a version conflict has to throw");
  } catch (const duckdb::SerializationException& error) {
    const string message = error.what();
    REQUIRE((message.find("Table events was changed concurrently: the version this statement "
                          "read is not the one the registry now holds; run ALTER TABLE ... SET "
                          "SCHEMA again") != string::npos));
  }
}

TEST_CASE("a tombstone names the DROP, RESTORE and PURGE that end it", "[catalog_message]") {
  const string database = LanceTombstoneExistsMessage(
      "database", "still owns the datasets below the storage location", "analytics");
  REQUIRE((database ==
           "database \"analytics\" already exists: DROP DATABASE left a tombstone that still owns "
           "the datasets below the storage location. RESTORE DATABASE analytics brings it back; "
           "PURGE DATABASE analytics ends it before a new database can take the name"));
  const string schema =
      LanceTombstoneExistsMessage("schema", "records the schema and its tables", "public");
  REQUIRE((schema ==
           "schema \"public\" already exists: DROP SCHEMA left a tombstone that records the schema "
           "and its tables. RESTORE SCHEMA public brings it back; PURGE SCHEMA public ends it "
           "before a new schema can take the name"));
  const string table = LanceTombstoneExistsMessage(
      "table", "records the dataset at \"public/events.lance\"", "events");
  REQUIRE((table ==
           "table \"events\" already exists: DROP TABLE left a tombstone that records the dataset "
           "at \"public/events.lance\". RESTORE TABLE events brings it back; PURGE TABLE events "
           "ends it before a new table can take the name"));
  REQUIRE_THROWS_AS(ThrowLanceTombstoneExists("table", "records the dataset at \"/d\"", "events"),
                    duckdb::CatalogException);
}

void RequireCatalogMessageContains(const std::function<void()>& thrower, const string& fragment) {
  try {
    thrower();
    FAIL("the helper has to throw a CatalogException");
  } catch (const duckdb::CatalogException& error) {
    REQUIRE((string(error.what()).find(fragment) != string::npos));
  }
}

TEST_CASE("a missing or duplicate index names the index and the statement outcome",
          "[catalog_message]") {
  REQUIRE((LanceIndexMissingMessage("idx_events_id") ==
           "Index with name \"idx_events_id\" does not exist"));
  REQUIRE((LanceIndexExistsMessage("idx_events_id") ==
           "Index with name \"idx_events_id\" already exists"));
  const string escaped_missing = R"(Index with name \"idx_events_id\" does not exist)";
  const string escaped_exists = R"(Index with name \"idx_events_id\" already exists)";
  RequireCatalogMessageContains([] { ThrowLanceIndexMissing("idx_events_id"); }, escaped_missing);
  RequireCatalogMessageContains([] { ThrowLanceIndexExists("idx_events_id"); }, escaped_exists);
}

void RequireIOExceptionContains(const std::function<void()>& thrower, const string& fragment) {
  try {
    thrower();
    FAIL("the helper has to throw an IOException");
  } catch (const duckdb::IOException& error) {
    REQUIRE((string(error.what()).find(fragment) != string::npos));
  }
}

TEST_CASE("a namespace CREATE TABLE failure carries the namespace reason or the empty location",
          "[catalog_message]") {
  LanceNamespaceTableDescription failed;
  failed.error = "table already exists in the namespace";
  RequireIOExceptionContains([&failed] { ThrowLanceNamespaceCreateTable(failed); },
                             "Failed to create Lance table via namespace: table already exists "
                             "in the namespace");
  const LanceNamespaceTableDescription empty_location;
  RequireIOExceptionContains([&empty_location] { ThrowLanceNamespaceCreateTable(empty_location); },
                             "Failed to create Lance table via namespace: empty location");
}

TEST_CASE("a namespace CREATE TABLE retries a rejected prefixed id with the leaf id",
          "[catalog_message]") {
  std::vector<string> attempted;
  auto created =
      ::duckdb::hyleon::storage::lance::catalog::detail::LanceCreateRestNamespaceTableSeam(
          {"ns1", "/", "events", "ns1/events"},
          [&](const string& table_id, LanceNamespaceTableDescription& out) {
            attempted.push_back(table_id);
            if (table_id == "ns1/events") {
              out.error = "table id must not carry the namespace prefix";
              return false;
            }
            out.location = "s3://bucket/ns1/events";
            out.option_keys.push_back("k");
            out.option_values.push_back("v");
            return true;
          });
  REQUIRE((attempted.size() == 2));
  REQUIRE((attempted[0] == "ns1/events"));
  REQUIRE((attempted[1] == "events"));
  REQUIRE((created.table_id == "events"));
  REQUIRE((created.location == "s3://bucket/ns1/events"));
  REQUIRE((created.option_keys.size() == 1));
  REQUIRE((created.option_values.size() == 1));
}

TEST_CASE("a namespace CREATE TABLE keeps the first attempt when the server accepts the id",
          "[catalog_message]") {
  std::vector<string> attempted;
  auto created =
      ::duckdb::hyleon::storage::lance::catalog::detail::LanceCreateRestNamespaceTableSeam(
          {"ns1", "/", "events", "ns1/events"},
          [&](const string& table_id, LanceNamespaceTableDescription& out) {
            attempted.push_back(table_id);
            out.location = "s3://bucket/ns1/events";
            return true;
          });
  REQUIRE((attempted.size() == 1));
  REQUIRE((attempted[0] == "ns1/events"));
  REQUIRE((created.table_id == "ns1/events"));
}

TEST_CASE("a namespace CREATE TABLE with no prefixed fallback reports the server reason",
          "[catalog_message]") {
  std::vector<string> attempted;
  RequireIOExceptionContains(
      [&] {
        static_cast<void>(
            ::duckdb::hyleon::storage::lance::catalog::detail::LanceCreateRestNamespaceTableSeam(
                {"ns1", "/", "events", "events"},
                [&](const string& table_id, LanceNamespaceTableDescription& out) {
                  attempted.push_back(table_id);
                  out.error = "namespace is read only";
                  return false;
                }));
      },
      "Failed to create Lance table via namespace: namespace is read only");
  REQUIRE((attempted.size() == 1));
}

TEST_CASE("a namespace CREATE TABLE reports the fallback failure when the leaf id is refused",
          "[catalog_message]") {
  std::vector<string> attempted;
  RequireIOExceptionContains(
      [&] {
        static_cast<void>(
            ::duckdb::hyleon::storage::lance::catalog::detail::LanceCreateRestNamespaceTableSeam(
                {"ns1", "/", "events", "ns1/events"},
                [&](const string& table_id, LanceNamespaceTableDescription& out) {
                  attempted.push_back(table_id);
                  out.error = table_id == "ns1/events" ? "missing prefix" : "already exists";
                  return false;
                }));
      },
      "Failed to create Lance table via namespace: already exists");
  REQUIRE((attempted.size() == 2));
}

TEST_CASE("a namespace CREATE TABLE refuses a successful answer with an empty location",
          "[catalog_message]") {
  RequireIOExceptionContains(
      [] {
        static_cast<void>(
            ::duckdb::hyleon::storage::lance::catalog::detail::LanceCreateRestNamespaceTableSeam(
                {"ns1", "/", "events", "ns1/events"},
                [](const string&, LanceNamespaceTableDescription&) { return true; }));
      },
      "Failed to create Lance table via namespace: empty location");
}

TEST_CASE("a namespace DROP or DESCRIBE failure keeps its phrase and falls back to unknown error",
          "[catalog_message]") {
  RequireIOExceptionContains(
      [] { ThrowLanceNamespaceDropTable("table does not exist in the namespace"); },
      "Failed to drop Lance table via namespace: table does not exist in the namespace");
  RequireIOExceptionContains([] { ThrowLanceNamespaceDropTable(""); },
                             "Failed to drop Lance table via namespace: unknown error");
  RequireIOExceptionContains([] { ThrowLanceNamespaceDescribeTable("namespace is unreachable"); },
                             "Failed to describe Lance table via namespace: namespace is "
                             "unreachable");
  RequireIOExceptionContains([] { ThrowLanceNamespaceDescribeTable(""); },
                             "Failed to describe Lance table via namespace: unknown error");
}
