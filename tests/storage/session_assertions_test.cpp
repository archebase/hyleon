#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/registry.hpp"
#include "hyleon/storage/index/column_stats.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
#include "hyleon/storage/transaction/insert.hpp"
#include "hyleon/testing/lance_column_stats_probe.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace hyleon::storage;
using namespace hyleon::sql;
using namespace ::hyleon::common;
using namespace ::hyleon::metadata;
using namespace ::hyleon::testing;

namespace {

using duckdb::Exception;
using duckdb::ExceptionType;
using duckdb::InterruptException;
using ::hyleon::common::HyleonClassifyExceptionMessage;

void RequireContains(const std::string& error, const std::string& fragment) {
  INFO("error: " << error);
  REQUIRE((error.find(fragment) != std::string::npos));
}

void RequireInOrder(const std::string& text, const std::vector<std::string>& fragments) {
  INFO("text: " << text);
  size_t position = 0;
  for (const auto& fragment : fragments) {
    INFO("expected in order: " << fragment);
    const auto found = text.find(fragment, position);
    REQUIRE((found != std::string::npos));
    position = found + fragment.size();
  }
}

int64_t GlobCount(duckdb::Connection& connection, const std::string& pattern) {
  return ScalarCount(connection, "SELECT count(*) FROM glob(" + SqlLiteral(pattern) + ")");
}

void RequireDatasetVersion(duckdb::Connection& connection, const std::string& dataset_directory,
                           int64_t data_files, int64_t manifests) {
  INFO("dataset: " << dataset_directory);
  REQUIRE((GlobCount(connection, dataset_directory + "/data/*.lance") == data_files));
  REQUIRE((GlobCount(connection, dataset_directory + "/_versions/*.manifest") == manifests));
}

std::string Joined(std::initializer_list<std::string> parts) {
  std::string sql;
  for (const auto& part : parts) {
    sql += part;
  }
  return sql;
}

std::vector<::hyleon::metadata::StatisticsInfo> StatisticsOf(duckdb::Connection& connection,
                                                             const std::string& catalog_name,
                                                             const std::string& schema_name,
                                                             const std::string& table_name) {
  std::vector<::hyleon::metadata::StatisticsInfo> statistics;
  connection.context->RunFunctionInTransaction([&]() {
    auto& store = hyleon::storage::GetMetadataStore(*connection.context);
    ::hyleon::metadata::CatalogInfo catalog;
    if (!store.GetCatalog(catalog_name, catalog)) {
      return;
    }
    ::hyleon::metadata::SchemaInfo schema;
    if (!store.GetSchema(catalog.id, schema_name, schema)) {
      return;
    }
    ::hyleon::metadata::TableInfo table;
    if (!store.GetTable(schema.id, table_name, table)) {
      return;
    }
    statistics = store.ListStatistics(table.id);
  });
  return statistics;
}

duckdb::shared_ptr<::hyleon::storage::LanceDatasetCacheEntry> OpenDatasetEntry(
    duckdb::Connection& connection, const std::string& path, bool* out_cache_hit = nullptr) {
  duckdb::shared_ptr<::hyleon::storage::LanceDatasetCacheEntry> entry;
  connection.context->RunFunctionInTransaction([&]() {
    entry = hyleon::storage::LanceGetOrOpenDatasetEntry(*connection.context, path, out_cache_hit);
  });
  return entry;
}

bool OpenedDatasetHasCause(duckdb::ClientContext& context, const std::string& path) {
  bool caused = false;
  context.RunFunctionInTransaction([&]() {
    const auto options = hyleon::storage::LanceResolvedStorageOptions(context, "file://" + path);
    const ::hyleon::storage::LanceDatasetHandle dataset = hyleon::storage::LanceOpenResolvedDataset(
        context, options.OpenPath(), options.Keys(), options.Values());
    if (!dataset) {
      caused =
          hyleon::storage::LanceErrorText(hyleon::storage::LanceConsumeLastError()).find(path) !=
          std::string::npos;
    }
  });
  return caused;
}

bool LanceBoundIsIdle(duckdb::Connection& connection, const std::string& catalog_name) {
  bool idle = false;
  connection.context->RunFunctionInTransaction([&]() {
    auto& catalog =
        duckdb::Catalog::GetCatalog(*connection.context, duckdb::Identifier(catalog_name));
    auto& manager = duckdb::DuckTransactionManager::Get(catalog.GetAttached());
    idle = manager.LowestVisibilityBound() == duckdb::VisibilityBound::AllCommitted();
  });
  return idle;
}

struct StatementTally {
  std::atomic<int> completed{0};
  std::atomic<int> refused{0};
};

void RunMaybe(duckdb::Connection& connection, const std::string& sql, StatementTally& tally) {
  try {
    auto result = connection.Query(sql);
    if (result->HasError()) {
      tally.refused++;
      return;
    }
    tally.completed++;
  } catch (const std::exception&) {
    tally.refused++;
  }
}

void RunFourWorkers(duckdb::DuckDB& database,
                    const std::function<void(duckdb::Connection&, int)>& work) {
  constexpr int kWorkers = 4;
  std::vector<std::thread> workers;
  workers.reserve(kWorkers);
  for (int worker = 0; worker < kWorkers; worker++) {
    workers.emplace_back([&database, &work, worker]() {
      duckdb::Connection session(database);
      Execute(session, "SET active_grammar_extensions = ['hyleon']");
      work(session, worker);
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
}

TEST_CASE("a replacement whose registration cannot be removed fails before the dataset changes",
          "[session_assertions]") {
  PlanFixture fixture("write_finalize_failure");
  auto& db = fixture.Db();
  const auto namespace_directory = fixture.Path("finalize_failure_ns");

  Execute(db, "ATTACH " + SqlLiteral(namespace_directory) + " AS ff (TYPE LANCE)");
  Execute(db, "CREATE TABLE ff.public.victim AS SELECT 1::BIGINT AS a");
  RequireDatasetVersion(db, namespace_directory + "/victim.lance", 1, 2);

  Execute(db, "SET hyleon_metadata_path=" +
                  SqlLiteral(fixture.Path("finalize_failure_meta/missing/meta.duckdb")));

  const auto replace_with_query_error =
      ExecuteExpectError(db, "CREATE OR REPLACE TABLE ff.public.victim AS SELECT 42::BIGINT AS a");
  RequireContains(replace_with_query_error, "Cannot open the metadata store");
  RequireRows(db, "SELECT a FROM ff.public.victim", {"1"});
  RequireDatasetVersion(db, namespace_directory + "/victim.lance", 1, 2);

  const auto create_error =
      ExecuteExpectError(db, "CREATE OR REPLACE TABLE ff.public.victim (a BIGINT)");
  RequireContains(create_error, "Cannot open the metadata store");
  REQUIRE((GlobCount(db, namespace_directory + "/victim.lance/data/*.lance") == 1));

  Execute(db, "DETACH ff");
}

TEST_CASE("ADD PARTITION creates a hidden leaf and metadata row", "[session_assertions]") {
  PlanFixture fixture("add_partition_hidden_leaf");
  const auto db_path = fixture.Path("partition.db");
  const auto metadata = fixture.Path("partition_metadata.duckdb");
  const auto location = fixture.Path("partition_lake");
  fixture.Reopen(db_path);
  Execute(fixture.Db(), "SET hyleon_metadata_path = " + SqlLiteral(metadata));
  Execute(fixture.Db(), "CREATE DATABASE rw LOCATION " + SqlLiteral(location));
  Execute(fixture.Db(),
          "CREATE TABLE rw.events (event_id BIGINT, payload VARCHAR) "
          "PARTITIONED BY (event_id)");
  Execute(fixture.Db(),
          "ALTER TABLE rw.events ADD PARTITION p_0_100 "
          "VALUES FROM (0) TO (100)");
  Execute(fixture.Db(),
          "ALTER TABLE rw.events ADD PARTITION p_100_200 "
          "VALUES FROM (100) TO (200)");
  REQUIRE((GlobCount(fixture.Db(), location + "/events.lance/**") > 0));
  RequireRows(fixture.Db(), "SELECT count(*) FROM rw.events", {"0"});
  auto explain = fixture.Db().Query("EXPLAIN SELECT * FROM rw.events WHERE event_id = 150");
  RequireNoError(*explain, "partitioned scan explain failed");
  const auto explain_text = explain->ToString();
  REQUIRE((explain_text.find("Partition") != std::string::npos));
  REQUIRE((explain_text.find("Selected") != std::string::npos));
  REQUIRE((explain_text.find("Pruned") != std::string::npos));
  Execute(fixture.Db(),
          "PREPARE partition_query AS SELECT count(*) FROM rw.events WHERE event_id = ?");
  RequireRows(fixture.Db(), "EXECUTE partition_query(150)", {"0"});
}

TEST_CASE("ADD PARTITION refuses a partition name that escapes the hidden leaf directory",
          "[session_assertions]") {
  PlanFixture fixture("add_partition_unsafe_name");
  const auto db_path = fixture.Path("unsafe_partition.db");
  const auto metadata = fixture.Path("unsafe_partition_metadata.duckdb");
  const auto location = fixture.Path("unsafe_partition_lake");
  fixture.Reopen(db_path);
  Execute(fixture.Db(), "SET hyleon_metadata_path = " + SqlLiteral(metadata));
  Execute(fixture.Db(), "CREATE DATABASE rw LOCATION " + SqlLiteral(location));
  Execute(fixture.Db(),
          "CREATE TABLE rw.events (event_id BIGINT, payload VARCHAR) "
          "PARTITIONED BY (event_id)");
  const std::string partitions = location + "/events.lance/__partitions";
  const std::vector<std::string> refused = {
      R"(ALTER TABLE rw.events ADD PARTITION ".." VALUES FROM (0) TO (100))",
      R"(ALTER TABLE rw.events ADD PARTITION "." VALUES FROM (100) TO (200))",
      R"(ALTER TABLE rw.events ADD PARTITION "../escape" VALUES FROM (200) TO (300))",
      R"(ALTER TABLE rw.events ADD PARTITION "../../escape" VALUES FROM (300) TO (400))",
      R"(ALTER TABLE rw.events ADD PARTITION "a/b" VALUES FROM (400) TO (500))",
      R"(ALTER TABLE rw.events ADD PARTITION "a\b" VALUES FROM (500) TO (600))",
  };
  for (const auto& sql : refused) {
    INFO("sql: " << sql);
    RequireContains(ExecuteExpectError(fixture.Db(), sql), "Unsafe Lance partition name");
  }
  const std::vector<std::string> strays = {
      location + "/escape", location + "/events.lance/escape", location + "/events.lance/data",
      partitions + "/a",    partitions + "/_versions",         partitions + "/_transactions"};
  for (const auto& stray : strays) {
    INFO("stray path: " << stray);
    REQUIRE((!std::filesystem::exists(stray)));
  }
  REQUIRE((!std::filesystem::exists(partitions) || std::filesystem::is_empty(partitions)));

  Execute(fixture.Db(), "ALTER TABLE rw.events ADD PARTITION p_0_100 VALUES FROM (0) TO (100)");
  REQUIRE((GlobCount(fixture.Db(), partitions + "/p_0_100/**") > 0));
  RequireRows(fixture.Db(), "SELECT count(*) FROM rw.events", {"0"});
}

TEST_CASE("CREATE SCHEMA and CREATE DATABASE refuse a name that leaves the storage root",
          "[session_assertions]") {
  PlanFixture fixture("unsafe_names");
  const auto metadata = fixture.Path("unsafe_names_metadata.duckdb");
  const auto location = fixture.Path("unsafe_names_lake");
  const auto root = fixture.Path("unsafe_names_root");
  const auto directory_namespace = fixture.Path("unsafe_names_ns");
  std::filesystem::create_directories(root);
  std::filesystem::create_directories(directory_namespace);
  Execute(fixture.Db(), "SET hyleon_metadata_backend = 'duckdb'");
  Execute(fixture.Db(), "SET hyleon_metadata_path = " + SqlLiteral(metadata));
  Execute(fixture.Db(), "CREATE DATABASE rw LOCATION " + SqlLiteral(location));
  Execute(fixture.Db(), "ATTACH " + SqlLiteral(directory_namespace) + " AS ns (TYPE LANCE)");

  const std::vector<std::string> refused = {
      R"(CREATE SCHEMA rw."..")",
      R"(CREATE SCHEMA rw.".")",
      R"(CREATE SCHEMA rw."../escape_schema")",
      R"(CREATE SCHEMA rw."../../escape_schema")",
      R"(CREATE SCHEMA rw."a/b")",
      R"(CREATE SCHEMA rw."a\b")",
      R"(CREATE SCHEMA ns."../escape_schema")",
      R"(CREATE SCHEMA ns."a/b")",
  };
  for (const auto& sql : refused) {
    INFO("sql: " << sql);
    RequireContains(ExecuteExpectError(fixture.Db(), sql), "Unsafe Lance schema name");
  }
  const std::vector<std::string> stray_schemas = {fixture.Path("escape_schema"), location + "/a",
                                                  directory_namespace + "/a"};
  for (const auto& stray : stray_schemas) {
    INFO("stray path: " << stray);
    REQUIRE((!std::filesystem::exists(stray)));
  }
  REQUIRE((std::filesystem::is_empty(directory_namespace)));

  Execute(fixture.Db(), "SET hyleon_default_storage_location = " + SqlLiteral(root));
  const std::vector<std::string> refused_databases = {
      R"(CREATE DATABASE "..")",
      R"(CREATE DATABASE "../escape_database")",
      R"(CREATE DATABASE "../../escape_database")",
      R"(CREATE DATABASE "a/b")",
      R"(CREATE DATABASE "a\b")",
  };
  for (const auto& sql : refused_databases) {
    INFO("sql: " << sql);
    RequireContains(ExecuteExpectError(fixture.Db(), sql), "Unsafe Lance database name");
  }
  const std::vector<std::string> stray_databases = {fixture.Path("escape_database"), root + "/a"};
  for (const auto& stray : stray_databases) {
    INFO("stray path: " << stray);
    REQUIRE((!std::filesystem::exists(stray)));
  }
  REQUIRE((std::filesystem::is_empty(root)));
  RequireRows(fixture.Db(),
              "SELECT count(*) FROM duckdb_databases() WHERE database_name LIKE '%escape%'", {"0"});

  Execute(fixture.Db(), "CREATE SCHEMA rw.safe_schema");
  Execute(fixture.Db(), "CREATE TABLE rw.safe_schema.t (id BIGINT)");
  RequireRows(fixture.Db(), "SELECT count(*) FROM rw.safe_schema.t", {"0"});
  Execute(fixture.Db(), "CREATE DATABASE safe_db");
  REQUIRE((std::filesystem::exists(root + "/safe_db")));
  Execute(fixture.Db(), "DETACH ns");
}

TEST_CASE("a catalog attached into a read only session refuses every write and changes no data",
          "[session_assertions]") {
  PlanFixture fixture("catalog_read_only_session");
  const auto engine_path = fixture.Path("read_only_session_main.db");
  const auto metadata_path = fixture.Path("read_only_session_metadata.duckdb");
  const auto location = fixture.Path("read_only_session_rw");
  const std::string location_literal = SqlLiteral(location);

  fixture.Reopen(engine_path);
  Execute(fixture.Db(), "SET hyleon_metadata_path = " + SqlLiteral(metadata_path));
  Execute(fixture.Db(), "CREATE DATABASE rw LOCATION " + location_literal);
  Execute(fixture.Db(), "CREATE TABLE rw.keep (id BIGINT)");
  Execute(fixture.Db(), "INSERT INTO rw.keep VALUES (1)");
  RequireRows(fixture.Db(), "SELECT count(*) FROM rw.keep", {"1"});

  fixture.Reopen(engine_path, duckdb::AccessMode::READ_ONLY);
  auto& session = fixture.Db();
  Execute(session, "SET hyleon_metadata_path = " + SqlLiteral(metadata_path));
  RequireRows(session, "SELECT current_setting('access_mode')", {"read_only"});

  Execute(session, "CREATE DATABASE IF NOT EXISTS rw LOCATION " + location_literal);
  RequireRows(session, "SELECT count(*) FROM rw.keep", {"1"});

  const std::vector<std::string> refused = {
      "CREATE TABLE rw.blocked (id BIGINT)",
      "INSERT INTO rw.keep VALUES (2)",
      "DELETE FROM rw.keep",
      "DROP TABLE rw.keep",
  };
  for (const auto& sql : refused) {
    RequireContains(ExecuteExpectError(session, sql), "read only");
  }

  RequireContains(ExecuteExpectError(session, "DROP DATABASE rw"), "read only session");

  RequireRows(session, "SELECT count(*) FROM rw.keep", {"1"});
  REQUIRE((GlobCount(session, location + "/keep.lance/**") > 0));
}

TEST_CASE("ATTACH resolves a registered catalog by name without a path", "[session_assertions]") {
  PlanFixture fixture("attach_registry_by_name");
  const auto engine_path = fixture.Path("attach_registry_main.db");
  const auto metadata_path = fixture.Path("attach_registry_metadata.duckdb");
  const auto location = fixture.Path("attach_registry_lake");

  fixture.Reopen(engine_path);
  Execute(fixture.Db(), "SET hyleon_metadata_path = " + SqlLiteral(metadata_path));
  Execute(fixture.Db(), "CREATE DATABASE rw LOCATION " + SqlLiteral(location));
  Execute(fixture.Db(), "CREATE TABLE rw.keep (id BIGINT)");
  Execute(fixture.Db(), "INSERT INTO rw.keep VALUES (1)");

  fixture.Reopen(engine_path);
  auto& session = fixture.Db();
  Execute(session, "SET hyleon_metadata_path = " + SqlLiteral(metadata_path));
  Execute(session,
          "ATTACH '' AS rw_alias (TYPE LANCE, READ_ONLY false, LANCE_READ_ONLY false, "
          "HYLEON_CATALOG_NAME 'rw')");
  RequireRows(session, "SELECT count(*) FROM rw_alias.keep", {"1"});

  const auto missing = ExecuteExpectError(session,
                                          "ATTACH '' AS missing_alias (TYPE LANCE, "
                                          "HYLEON_CATALOG_NAME 'missing_catalog')");
  RequireContains(missing, "not in the metadata store");
}

TEST_CASE("a write through one connection is visible to a connection that cached the dataset first",
          "[session_assertions]") {
  PlanFixture fixture("dataset_cache_cross_connection");
  auto& db = fixture.Db();
  auto peer = fixture.PeerConnection();
  const auto dataset = fixture.Quoted("shared.lance");

  Execute(db, "COPY (SELECT 1::BIGINT AS id) TO " + dataset +
                  PlanFixture::LanceWriteOptions("overwrite"));
  RequireRows(peer, "SELECT count(*) FROM " + dataset, {"1"});

  Execute(db,
          "COPY (SELECT 2::BIGINT AS id) TO " + dataset + PlanFixture::LanceWriteOptions("append"));
  RequireRows(peer, "SELECT count(*), sum(id) FROM " + dataset, {"2|3"});

  Execute(peer,
          "COPY (SELECT 3::BIGINT AS id) TO " + dataset + PlanFixture::LanceWriteOptions("append"));
  RequireRows(db, "SELECT count(*), sum(id) FROM " + dataset, {"3|6"});

  Execute(db, "ATTACH " + fixture.Quoted("catalog") + " AS cc (TYPE LANCE)");
  Execute(db, "CREATE TABLE cc.public.t (id BIGINT)");
  Execute(db, "INSERT INTO cc.public.t VALUES (1)");
  RequireRows(peer, "SELECT count(*) FROM cc.public.t", {"1"});

  Execute(db, "INSERT INTO cc.public.t VALUES (2)");
  RequireRows(peer, "SELECT count(*) FROM cc.public.t", {"2"});

  Execute(db, "BEGIN TRANSACTION");
  Execute(db, "INSERT INTO cc.public.t VALUES (3)");
  Execute(db, "COMMIT");
  RequireRows(peer, "SELECT count(*), sum(id) FROM cc.public.t", {"3|6"});

  Execute(db, "DETACH cc");
}

TEST_CASE(
    "a transaction that writes three datasets commits the first and names what it left behind",
    "[session_assertions]") {
  PlanFixture fixture("dml_transaction_partial_commit");
  auto& db = fixture.Db();
  auto writer = fixture.PeerConnection();
  auto intruder = fixture.PeerConnection();
  auto fresh = fixture.PeerConnection();

  Execute(db, "ATTACH " + fixture.Quoted("partial_commit") + " AS pc (TYPE LANCE)");
  Execute(db, "CREATE TABLE pc.public.a (x BIGINT)");
  Execute(db, "CREATE TABLE pc.public.b (x BIGINT)");
  Execute(db, "CREATE TABLE pc.public.c (x BIGINT)");

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO pc.public.a VALUES (1)");
  Execute(writer, "INSERT INTO pc.public.b VALUES (2)");
  Execute(writer, "INSERT INTO pc.public.c VALUES (3)");

  Execute(intruder, "DROP TABLE pc.public.b");

  RequireInOrder(ExecuteExpectError(writer, "COMMIT"),
                 {"Failed to commit Lance append transaction for", "b.lance",
                  "Committed:", "a.lance", "Not committed:", "b.lance", "c.lance"});

  RequireRows(writer, "SELECT count(*) FROM pc.public.a", {"1"});
  RequireRows(fresh, "SELECT count(*) FROM pc.public.a", {"1"});
  RequireRows(fresh, "SELECT count(*) FROM pc.public.c", {"0"});

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO pc.public.a VALUES (4)");
  Execute(writer, "INSERT INTO pc.public.c VALUES (5)");
  Execute(writer, "COMMIT");
  RequireRows(writer, "SELECT count(*), sum(x) FROM pc.public.a", {"2|5"});
  RequireRows(writer, "SELECT count(*), sum(x) FROM pc.public.c", {"1|5"});
  RequireRows(fresh, "SELECT count(*), sum(x) FROM pc.public.a", {"2|5"});
  RequireRows(fresh, "SELECT count(*), sum(x) FROM pc.public.c", {"1|5"});

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO pc.public.a VALUES (6)");
  Execute(writer, "COMMIT");
  RequireRows(fresh, "SELECT count(*), sum(x) FROM pc.public.a", {"3|11"});

  Execute(db, "DETACH pc");
}

TEST_CASE("finishing a Lance append separates a refused call from a missing transaction",
          "[session_assertions]") {
  const std::string dataset = "/tmp/never-written.lance";

  int refused_sentinel = 0;
  const auto refused =
      hyleon::storage::FinishLanceAppend(-1, &refused_sentinel, dataset, "append", "");
  REQUIRE((!refused.Pending()));
  REQUIRE((refused.transaction == nullptr));
  RequireContains(refused.error, "Failed to finish Lance append transaction for");
  REQUIRE((refused.error.find("no pending transaction") == std::string::npos));

  const auto missing = hyleon::storage::FinishLanceAppend(0, nullptr, dataset, "MERGE", "");
  REQUIRE((!missing.Pending()));
  REQUIRE((missing.transaction == nullptr));
  RequireContains(missing.error, "no pending transaction");

  int transaction_sentinel = 0;
  void* const transaction = &transaction_sentinel;
  const auto finished =
      hyleon::storage::FinishLanceAppend(0, transaction, dataset, "DELETE", " (3 rows deleted)");
  REQUIRE((finished.Pending()));
  REQUIRE((finished.transaction == transaction));
  REQUIRE((finished.error.empty()));
}

TEST_CASE("a failed Lance commit leaves a rollback path and a clean transaction state behind",
          "[session_assertions]") {
  PlanFixture fixture("dml_transaction_failed_commit_rollback_state");
  auto& db = fixture.Db();
  auto writer = fixture.PeerConnection();
  auto intruder = fixture.PeerConnection();
  auto fresh = fixture.PeerConnection();

  Execute(db, "ATTACH " + fixture.Quoted("failed_commit_state") + " AS fcs (TYPE LANCE)");
  Execute(db, "CREATE TABLE fcs.public.a (x BIGINT)");
  Execute(db, "CREATE TABLE fcs.public.b (x BIGINT)");

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO fcs.public.a VALUES (1)");
  Execute(writer, "INSERT INTO fcs.public.b VALUES (2)");
  Execute(intruder, "DROP TABLE fcs.public.b");

  RequireInOrder(
      ExecuteExpectError(writer, "COMMIT"),
      {"Failed to commit Lance append transaction for", "b.lance", "Committed:", "a.lance"});

  REQUIRE((LanceBoundIsIdle(writer, "fcs")));

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "ROLLBACK");
  RequireRows(writer, "SELECT count(*) FROM fcs.public.a", {"1"});
  REQUIRE((LanceBoundIsIdle(writer, "fcs")));

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO fcs.public.a VALUES (7)");
  Execute(writer, "COMMIT");
  RequireRows(fresh, "SELECT count(*), sum(x) FROM fcs.public.a", {"2|8"});

  Execute(db, "CREATE TABLE fcs.public.d (x BIGINT)");
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO fcs.public.d VALUES (8)");
  Execute(writer, "COMMIT");
  RequireRows(fresh, "SELECT count(*), sum(x) FROM fcs.public.d", {"1|8"});

  Execute(db, "DETACH fcs");
}

TEST_CASE("autocommit writes commit each Lance dataset without leaving work for a transaction",
          "[session_assertions]") {
  PlanFixture fixture("dml_autocommit_write_paths");
  auto& db = fixture.Db();
  auto fresh = fixture.PeerConnection();

  Execute(db, "ATTACH " + fixture.Quoted("autocommit_paths") + " AS ac (TYPE LANCE)");
  Execute(db, "CREATE TABLE ac.public.t (id BIGINT, v BIGINT)");

  Execute(db, "INSERT INTO ac.public.t VALUES (1, 10)");
  RequireRows(fresh, "SELECT count(*), sum(v) FROM ac.public.t", {"1|10"});

  const auto* const source = " (SELECT 2::BIGINT AS id, 20::BIGINT AS v) ";
  Execute(db, Joined({"MERGE INTO ac.public.t USING", source, "AS s ON ac.public.t.id = s.id ",
                      "WHEN MATCHED THEN UPDATE SET v = s.v ",
                      "WHEN NOT MATCHED THEN INSERT (id, v) VALUES (s.id, s.v)"}));
  RequireRows(fresh, "SELECT count(*), sum(v) FROM ac.public.t", {"2|30"});

  const auto* const update_source = " (SELECT 1::BIGINT AS id, 11::BIGINT AS v) ";
  Execute(db, Joined({"MERGE INTO ac.public.t USING", update_source,
                      "AS s ON ac.public.t.id = s.id ", "WHEN MATCHED THEN UPDATE SET v = s.v"}));
  RequireRows(fresh, "SELECT count(*), sum(v) FROM ac.public.t", {"2|31"});

  Execute(db, "UPDATE ac.public.t SET v = v + 1 WHERE id = 2");
  RequireRows(fresh, "SELECT count(*), sum(v) FROM ac.public.t", {"2|32"});

  Execute(db, "DELETE FROM ac.public.t WHERE id = 1");
  RequireRows(fresh, "SELECT count(*), sum(v) FROM ac.public.t", {"1|21"});

  Execute(db, "BEGIN TRANSACTION");
  Execute(db, "INSERT INTO ac.public.t VALUES (3, 30)");
  Execute(db, "COMMIT");
  RequireRows(fresh, "SELECT count(*), sum(v) FROM ac.public.t", {"2|51"});

  Execute(db, "DETACH ac");
}

TEST_CASE("concurrent writers leave the dataset queryable, its rows conserved and its index listed",
          "[session_assertions]") {
  PlanFixture fixture("maintenance_concurrency");
  auto& db = fixture.Db();
  const std::string table = "maintenance_cc.public.maintenance_concurrency";

  Execute(db, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("metadata.duckdb")));
  Execute(db, "CREATE DATABASE maintenance_cc LOCATION " + SqlLiteral(fixture.Path("lake")));
  Execute(db, "CREATE TABLE " + table + " (id BIGINT, name VARCHAR, age BIGINT, score DOUBLE)");
  Execute(db, "INSERT INTO " + table + " SELECT * FROM " +
                  SqlLiteral(LanceTestData("test_data.lance")));
  Execute(db, Joined({"CREATE INDEX id_idx_cc ON ", table, " USING BTREE (id)"}));

  const int64_t initial_rows = ScalarCount(db, "SELECT count(*) FROM " + table);
  REQUIRE((initial_rows > 0));
  constexpr int kWorkers = 4;
  constexpr int kRounds = 8;
  const int64_t inserted_at_most = static_cast<int64_t>(kWorkers) * kRounds;
  const int64_t deleted_at_most = static_cast<int64_t>(kWorkers) * kRounds;

  StatementTally appends;
  RunFourWorkers(fixture.Database(), [&](duckdb::Connection& session, int worker) {
    for (int round = 0; round < kRounds; round++) {
      const auto id = std::to_string(100000 + worker * 1000 + round);
      RunMaybe(session,
               Joined({"INSERT INTO ", table, " VALUES (", id, ", 'worker', ",
                       std::to_string(round), ", ", std::to_string(round), "::DOUBLE)"}),
               appends);
      RunMaybe(session, Joined({"OPTIMIZE ", table, " WITH (target_rows_per_fragment = 64)"}),
               appends);
    }
  });
  REQUIRE((appends.completed > 0));

  StatementTally rewrites;
  RunFourWorkers(fixture.Database(), [&](duckdb::Connection& session, int worker) {
    for (int round = 0; round < kRounds; round++) {
      const auto id = std::to_string(100000 + worker * 1000 + round);
      RunMaybe(
          session,
          Joined({"UPDATE ", table, " SET age = age + 1 WHERE id % 8 = ", std::to_string(round)}),
          rewrites);
      RunMaybe(session, Joined({"DELETE FROM ", table, " WHERE id = ", id}), rewrites);
      RunMaybe(session,
               "VACUUM " + table +
                   " WITH (older_than_seconds = 0, delete_unverified = false,"
                   " error_if_tagged_old_versions = true, retain_n_versions = 2)",
               rewrites);
    }
  });

  StatementTally index_maintenance;
  RunFourWorkers(fixture.Database(), [&](duckdb::Connection& session, int) {
    for (int round = 0; round < kRounds; round++) {
      RunMaybe(session, Joined({"CREATE INDEX id_idx_cc WITH (mode = 'append')"}),
               index_maintenance);
      RunMaybe(session, Joined({"OPTIMIZE ", table, " WITH (target_rows_per_fragment = 128)"}),
               index_maintenance);
    }
  });

  INFO("statements that completed: appends="
       << appends.completed << " rewrites=" << rewrites.completed
       << " index_maintenance=" << index_maintenance.completed);
  INFO("statements the engine refused: appends="
       << appends.refused << " rewrites=" << rewrites.refused
       << " index_maintenance=" << index_maintenance.refused);
  const int64_t rows = ScalarCount(db, "SELECT count(*) FROM " + table);
  REQUIRE((rows > 0));
  REQUIRE((rows >= initial_rows - deleted_at_most));
  REQUIRE((rows <= initial_rows + inserted_at_most));
  RequireRows(db, "SELECT count(*) = count(DISTINCT id) FROM " + table, {"true"});

  const auto indexes = ShowIndexes(db, table);
  REQUIRE((IndexNames(indexes) == std::vector<std::string>{"id_idx_cc"}));
  REQUIRE((::hyleon::common::UnfoldAscii(indexes[0].type) == "BTREE"));
  REQUIRE((indexes[0].fields == "id"));
  RequireIndexDetailsObject(indexes[0]);

  Execute(db, "DETACH maintenance_cc");
  Execute(db, "CREATE DATABASE IF NOT EXISTS maintenance_cc LOCATION " +
                  SqlLiteral(fixture.Path("lake")));
  RequireRows(db, "SELECT count(*) FROM " + table, {std::to_string(rows)});
  Execute(db, "DETACH maintenance_cc");
}

TEST_CASE("concurrent autocommit MemWAL inserts and updates commit without conflicts",
          "[session_assertions]") {
  PlanFixture fixture("si_concurrent_memwal_writes");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("metadata.duckdb")));
  Execute(db, "CREATE DATABASE si_cc LOCATION " + SqlLiteral(fixture.Path("lake")));
  const std::string table = "si_cc.public.si_concurrent";
  Execute(db, "CREATE TABLE " + table + " (id BIGINT PRIMARY KEY, v BIGINT)");
  Execute(db, "INSERT INTO " + table + " SELECT id, 0 FROM range(64) t(id)");

  StatementTally updates;
  RunFourWorkers(fixture.Database(), [&](duckdb::Connection& session, int worker) {
    for (int round = 1; round <= 8; round++) {
      const auto id = std::to_string(worker * 16 + round);
      RunMaybe(session,
               Joined({"UPDATE ", table, " SET v = ", std::to_string(round), " WHERE id = ", id}),
               updates);
    }
  });
  REQUIRE((updates.refused == 0));
  REQUIRE((updates.completed == 32));
  RequireRows(db, "SELECT count(*), sum(v) FROM " + table, {"64|144"});

  StatementTally inserts;
  RunFourWorkers(fixture.Database(), [&](duckdb::Connection& session, int worker) {
    for (int round = 1; round <= 8; round++) {
      const auto id = std::to_string(1000 + worker * 16 + round);
      RunMaybe(session,
               Joined({"INSERT INTO ", table, " (id, v) VALUES (", id, ", ", std::to_string(round),
                       ")"}),
               inserts);
    }
  });
  REQUIRE((inserts.refused == 0));
  REQUIRE((inserts.completed == 32));
  RequireRows(db, "SELECT count(*), sum(v) FROM " + table, {"96|288"});

  StatementTally explicit_updates;
  RunFourWorkers(fixture.Database(), [&](duckdb::Connection& session, int worker) {
    for (int round = 1; round <= 4; round++) {
      const auto id = std::to_string(worker * 16 + round);
      try {
        Execute(session, "BEGIN TRANSACTION");
        Execute(session, Joined({"UPDATE ", table, " SET v = ", std::to_string(round + 10),
                                 " WHERE id = ", id}));
        Execute(session, "COMMIT");
        explicit_updates.completed++;
      } catch (const std::exception&) {
        explicit_updates.refused++;
        (void)session.Query("ROLLBACK");
      }
    }
  });
  REQUIRE((explicit_updates.refused == 0));
  REQUIRE((explicit_updates.completed == 16));
  RequireRows(db, "SELECT count(*), sum(v) FROM " + table, {"96|448"});
  Execute(db, "DETACH si_cc");
}

TEST_CASE("DDL rejects active writers instead of orphaning their commits", "[session_assertions]") {
  PlanFixture fixture("ddl_writer_conflict");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("metadata.duckdb")));
  Execute(db, "CREATE DATABASE ddl_cc LOCATION " + SqlLiteral(fixture.Path("lake")));
  Execute(db, "CREATE SCHEMA ddl_cc.s1");
  Execute(db, "CREATE TABLE ddl_cc.s1.t (id BIGINT PRIMARY KEY, v BIGINT)");
  Execute(db, "INSERT INTO ddl_cc.s1.t VALUES (1, 10)");

  auto writer = fixture.PeerConnection();
  auto ddl = fixture.PeerConnection();
  Execute(ddl, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(ddl, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("metadata.duckdb")));
  const auto require_conflict = [&](const std::string& sql) {
    INFO("DDL statement: " << sql);
    ExecuteExpectErrorContaining(
        ddl, sql, std::vector<std::string>{"Cross-dataset transaction conflict", "40001"});
  };

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO ddl_cc.s1.t VALUES (2, 20)");
  require_conflict("DROP TABLE ddl_cc.s1.t");
  Execute(writer, "COMMIT");
  RequireRows(db, "SELECT count(*), sum(v) FROM ddl_cc.s1.t", {"2|30"});

  Execute(db, "CREATE TABLE ddl_cc.s1.t_mod (id BIGINT PRIMARY KEY, v BIGINT)");
  Execute(db, "INSERT INTO ddl_cc.s1.t_mod VALUES (1, 10), (2, 20)");
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "UPDATE ddl_cc.s1.t_mod SET v = v + 1 WHERE id = 1");
  require_conflict("DROP TABLE ddl_cc.s1.t_mod");
  Execute(writer, "COMMIT");
  RequireRows(db, "SELECT id, v FROM ddl_cc.s1.t_mod ORDER BY id", {"1|11", "2|20"});

  Execute(db, "CREATE SCHEMA ddl_cc.s2");
  Execute(db, "CREATE TABLE ddl_cc.s2.t (id BIGINT PRIMARY KEY)");
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO ddl_cc.s2.t VALUES (1)");
  require_conflict("DROP SCHEMA ddl_cc.s2");
  Execute(writer, "COMMIT");
  RequireRows(db, "SELECT count(*) FROM ddl_cc.s2.t", {"1"});

  Execute(db, "CREATE TABLE ddl_cc.s1.t_idx (id BIGINT PRIMARY KEY, v BIGINT)");
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO ddl_cc.s1.t_idx VALUES (1, 10)");
  require_conflict("CREATE INDEX idx_t_ddl ON ddl_cc.s1.t_idx USING BTREE (id)");
  Execute(writer, "COMMIT");
  Execute(ddl, "CREATE INDEX idx_t_ddl ON ddl_cc.s1.t_idx USING BTREE (id)");
  RequireRows(db, "SELECT count(*) FROM ddl_cc.s1.t_idx", {"1"});
  REQUIRE(
      (IndexNames(ShowIndexes(db, "ddl_cc.s1.t_idx")) == std::vector<std::string>{"idx_t_ddl"}));
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "UPDATE ddl_cc.s1.t_idx SET v = 20 WHERE id = 1");
  require_conflict("DROP INDEX idx_t_ddl");
  Execute(writer, "COMMIT");
  Execute(ddl, "DROP INDEX idx_t_ddl");
  RequireRows(db, "SELECT id, v FROM ddl_cc.s1.t_idx", {"1|20"});

  Execute(db, "CREATE TABLE ddl_cc.s1.t_rep (id BIGINT PRIMARY KEY, v BIGINT)");
  Execute(db, "INSERT INTO ddl_cc.s1.t_rep VALUES (1, 10)");
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO ddl_cc.s1.t_rep VALUES (2, 20)");
  require_conflict("CREATE OR REPLACE TABLE ddl_cc.s1.t_rep (id BIGINT PRIMARY KEY, v BIGINT)");
  Execute(writer, "COMMIT");
  RequireRows(db, "SELECT count(*), sum(v) FROM ddl_cc.s1.t_rep", {"2|30"});
  Execute(ddl, "CREATE OR REPLACE TABLE ddl_cc.s1.t_rep (id BIGINT PRIMARY KEY, v BIGINT)");
  RequireRows(db, "SELECT count(*) FROM ddl_cc.s1.t_rep", {"0"});

  Execute(db, "CREATE TABLE ddl_cc.s1.t_ren (id BIGINT PRIMARY KEY)");
  Execute(db, "INSERT INTO ddl_cc.s1.t_ren VALUES (1)");
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO ddl_cc.s1.t_ren VALUES (2)");
  require_conflict("ALTER TABLE ddl_cc.s1.t_ren RENAME TO t_ren2");
  Execute(writer, "COMMIT");
  RequireRows(db, "SELECT count(*) FROM ddl_cc.s1.t_ren", {"2"});
  Execute(ddl, "ALTER TABLE ddl_cc.s1.t_ren RENAME TO t_ren2");
  RequireRows(db, "SELECT count(*) FROM ddl_cc.s1.t_ren2", {"2"});

  Execute(db, "CREATE DATABASE ddl_cc_drop LOCATION " + SqlLiteral(fixture.Path("lake_drop")));
  Execute(db, "CREATE TABLE ddl_cc_drop.public.t_drop (id BIGINT PRIMARY KEY)");
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO ddl_cc_drop.public.t_drop VALUES (1)");
  require_conflict("DROP DATABASE ddl_cc_drop");
  Execute(writer, "COMMIT");
  RequireRows(db, "SELECT count(*) FROM ddl_cc_drop.public.t_drop", {"1"});
  Execute(ddl, "DROP DATABASE ddl_cc_drop");

  Execute(db, "DETACH ddl_cc");
}

TEST_CASE("a variable length array column takes the list the table declares",
          "[session_assertions]") {
  PlanFixture fixture("variable_length_array_insert");
  auto& db = fixture.Db();

  Execute(db, "ATTACH " + fixture.Quoted("arrays") + " AS arr (TYPE LANCE)");
  Execute(db, "CREATE TABLE arr.public.feature_vectors (id VARCHAR, v DOUBLE[])");
  Execute(db, "INSERT INTO arr.public.feature_vectors VALUES ('a', [1.5, 2.5])");
  Execute(db, Joined({"INSERT INTO arr.public.feature_vectors ",
                      "SELECT 'b', array_agg(x) FROM (VALUES (3.5), (4.5), (5.5)) s(x)"}));
  Execute(db, "INSERT INTO arr.public.feature_vectors VALUES ('c', [6.5])");

  RequireRows(db, "SELECT typeof(v) FROM arr.public.feature_vectors LIMIT 1", {"DOUBLE[]"});
  RequireRows(db, "SELECT id, length(v), v[1] FROM arr.public.feature_vectors ORDER BY id",
              {"a|2|1.5", "b|3|3.5", "c|1|6.5"});
  RequireRows(db, "SELECT count(*) FROM arr.public.feature_vectors WHERE v[2] > 4.0", {"1"});

  Execute(db, "DETACH arr");
}

TEST_CASE("an array append keeps the schema the dataset already has", "[session_assertions]") {
  PlanFixture fixture("variable_length_array_append");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("arrays.lance");

  Execute(db, "COPY (SELECT 'a'::VARCHAR AS id, [1.5, 2.5]::DOUBLE[] AS v) TO " + dataset +
                  PlanFixture::LanceWriteOptions("create", false));
  Execute(db, "COPY (SELECT 'b'::VARCHAR AS id, [3.5, 4.5, 5.5]::DOUBLE[] AS v) TO " + dataset +
                  PlanFixture::LanceWriteOptions("append"));

  RequireRows(db, "SELECT count(*), sum(length(v)) FROM " + dataset, {"2|5"});
}

TEST_CASE("an unreadable dataset still names its cause after the shared open refuses it",
          "[session_assertions]") {
  PlanFixture fixture("unreadable_dataset_cause");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("unreadable_meta.duckdb")));
  Execute(db, "CREATE DATABASE unreadable_lake LOCATION " +
                  SqlLiteral(fixture.Path("unreadable_lake")));
  Execute(db, "CREATE TABLE unreadable_lake.public.events (id BIGINT)");
  Execute(db, "INSERT INTO unreadable_lake.public.events VALUES (1)");
  Execute(db, "DROP TABLE unreadable_lake.public.events");

  const auto removed = fixture.Path("unreadable_lake/events.lance");
  std::filesystem::remove_all(removed);
  REQUIRE(!std::filesystem::exists(removed));

  bool readable = true;
  db.context->RunFunctionInTransaction([&]() {
    readable = hyleon::storage::LanceRegistryDatasetReadable(*db.context, "file://" + removed);
  });
  REQUIRE(!readable);
  REQUIRE(OpenedDatasetHasCause(*db.context, removed));

  const auto error = ExecuteExpectError(db, "RESTORE TABLE unreadable_lake.public.events");
  RequireContains(error, "can no longer be opened");
  RequireContains(error, "Lance error:");
  RequireContains(error, "events.lance");
}

TEST_CASE("one registry CREATE TABLE resolves the storage options of its dataset once",
          "[session_assertions]") {
  PlanFixture fixture("create_table_single_resolution");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("resolution_meta.duckdb")));
  Execute(db, "CREATE DATABASE resolution_lake LOCATION " +
                  SqlLiteral(fixture.Path("resolution_lake")));

  const auto dataset = fixture.Path("resolution_lake/measured.lance");
  std::filesystem::create_directories(dataset + "/_versions");
  std::filesystem::create_directories(dataset + "/_transactions");
  Execute(db, "CREATE TABLE resolution_lake.public.measured (id BIGINT, label VARCHAR)");

  Execute(db, "CREATE OR REPLACE TABLE resolution_lake.public.measured (id BIGINT, label VARCHAR)");
  REQUIRE(!OpenedDatasetHasCause(*db.context, dataset));
  RequireRows(db, "SELECT count(*) FROM resolution_lake.public.measured", {"0"});
}

TEST_CASE("a registry CREATE TABLE refuses a location option that is not a constant",
          "[session_assertions]") {
  PlanFixture fixture("create_table_location_option_constant");
  auto& db = fixture.Db();
  const auto location = fixture.Path("location_lake");
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("location_meta.duckdb")));
  Execute(db, "CREATE DATABASE location_lake LOCATION " + SqlLiteral(location));

  const std::vector<std::string> statements = {
      "CREATE TABLE location_lake.public.events (id BIGINT) WITH (location = lower('abc'))",
      "CREATE TABLE location_lake.public.events WITH (location = lower('abc')) AS "
      "SELECT 1::BIGINT AS id"};
  for (const auto& sql : statements) {
    const auto error = ExecuteExpectError(db, sql);
    INFO("statement: " << sql);
    INFO("error: " << error);
    REQUIRE((error.find("location option must be a constant string") != std::string::npos));
    REQUIRE((error.find("INTERNAL") == std::string::npos));
  }
  RequireRows(db, "SELECT 1", {"1"});
  Execute(db, "CREATE TABLE location_lake.public.measured (id BIGINT) WITH (location = " +
                  SqlLiteral(fixture.Path("location_lake/measured.lance")) + ")");
  RequireRows(db, "SELECT count(*) FROM location_lake.public.measured", {"0"});
}

TEST_CASE("a registry CREATE TABLE words an empty or non-constant option error by option name",
          "[session_assertions]") {
  PlanFixture fixture("create_table_option_errors");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("option_meta.duckdb")));
  Execute(db, "CREATE DATABASE option_lake LOCATION " + SqlLiteral(fixture.Path("option_lake")));

  const std::vector<std::pair<std::string, std::string>> cases = {
      {"CREATE TABLE option_lake.public.empty_location (id BIGINT) WITH (location = '  ')",
       "location option cannot be empty"},
      {"CREATE TABLE option_lake.public.not_constant_location (id BIGINT) WITH (location = "
       "lower('abc'))",
       "location option must be a constant string"},
      {"CREATE TABLE option_lake.public.empty_version (id BIGINT) WITH (data_storage_version = '')",
       "data_storage_version option cannot be empty"},
      {"CREATE TABLE option_lake.public.not_constant_version (id BIGINT) WITH "
       "(data_storage_version = lower('v2'))",
       "data_storage_version option must be a constant string"}};
  for (const auto& [sql, expected] : cases) {
    const auto error = ExecuteExpectError(db, sql);
    INFO("statement: " << sql);
    INFO("error: " << error);
    REQUIRE((error.find(expected) != std::string::npos));
    REQUIRE((error.find("INTERNAL") == std::string::npos));
  }
  RequireRows(db, "SELECT 1", {"1"});
}

TEST_CASE("every open of a dataset returns a fresh handle and reports no cache hit",
          "[session_assertions]") {
  PlanFixture fixture("dataset_no_cache_session");
  auto& db = fixture.Db();
  const auto dataset = fixture.Path("fresh.lance");
  Execute(db, "COPY (SELECT 1::BIGINT AS id) TO " + SqlLiteral(dataset) +
                  PlanFixture::LanceWriteOptions("overwrite"));

  bool first_hit = true;
  bool second_hit = true;
  const auto first = OpenDatasetEntry(db, dataset, &first_hit);
  const auto second = OpenDatasetEntry(db, dataset, &second_hit);
  REQUIRE((first != nullptr));
  REQUIRE((second != nullptr));
  REQUIRE(!first_hit);
  REQUIRE(!second_hit);
  REQUIRE((first->Handle() != second->Handle()));
  REQUIRE((first->DisplayUri() == second->DisplayUri()));
  REQUIRE((second->DisplayUri() == dataset));
}

TEST_CASE("invalidating a dataset opens it fresh instead of serving a retained handle",
          "[session_assertions]") {
  PlanFixture fixture("dataset_invalidation_no_cache");
  auto& db = fixture.Db();
  auto peer = fixture.PeerConnection();
  const auto dataset = fixture.Path("reopened.lance");
  Execute(db, "COPY (SELECT 1::BIGINT AS id) TO " + SqlLiteral(dataset) +
                  PlanFixture::LanceWriteOptions("overwrite"));

  bool first_hit = true;
  const auto before = OpenDatasetEntry(peer, dataset, &first_hit);
  REQUIRE((before != nullptr));
  REQUIRE(!first_hit);

  hyleon::storage::LanceInvalidateDatasetCacheForPath(*peer.context, dataset);

  bool reopened_hit = true;
  const auto after = OpenDatasetEntry(peer, dataset, &reopened_hit);
  REQUIRE((after != nullptr));
  REQUIRE(!reopened_hit);
  REQUIRE((before->Handle() != after->Handle()));
  REQUIRE((after->DisplayUri() == dataset));
}

TEST_CASE("column statistics answer only for the version and columns they were collected from",
          "[session_assertions]") {
  const std::string uri = "s3://bucket/column_stats_identity.lance";
  hyleon::storage::LanceTableStats stats;
  stats.emplace_back();
  stats.front().distinct_count = 3;
  hyleon::storage::StoreLanceColumnStats(uri, 7, {"id", "label"}, stats);

  const auto key = hyleon::storage::LanceColumnStatsKey(uri, 7);
  auto cached = hyleon::storage::LookupLanceColumnStats(key);
  REQUIRE((cached != nullptr));
  REQUIRE((cached->column_names == std::vector<std::string>{"id", "label"}));
  REQUIRE((cached->stats.size() == 1));
  REQUIRE((cached->stats.front().distinct_count == 3));

  REQUIRE((hyleon::storage::LookupLanceColumnStats(hyleon::storage::LanceColumnStatsKey(uri, 8)) ==
           nullptr));

  hyleon::storage::LanceInvalidateColumnStatsForPath(uri);
  REQUIRE((hyleon::storage::LookupLanceColumnStats(key) == nullptr));
}

TEST_CASE("removing one dataset leaves the column statistics of another dataset alone",
          "[session_assertions]") {
  const std::string removed = "s3://bucket/column_stats_removed.lance";
  const std::string kept = "s3://bucket/column_stats_kept.lance";
  hyleon::storage::LanceTableStats stats;
  stats.emplace_back();
  hyleon::storage::StoreLanceColumnStats(removed, 1, {"id"}, stats);
  hyleon::storage::StoreLanceColumnStats(kept, 1, {"id"}, stats);

  const auto stale_key = hyleon::storage::LanceColumnStatsKey(removed, 1);
  hyleon::storage::LanceInvalidateColumnStatsForPath(removed);
  REQUIRE((hyleon::storage::LookupLanceColumnStats(stale_key) == nullptr));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(hyleon::storage::LanceColumnStatsKey(kept, 1)) !=
           nullptr));

  hyleon::storage::StoreLanceColumnStats(removed, 1, {"id"}, stats);
  REQUIRE((hyleon::storage::LanceColumnStatsKey(removed, 1) != stale_key));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(stale_key) == nullptr));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(
               hyleon::storage::LanceColumnStatsKey(removed, 1)) != nullptr));
}

TEST_CASE("the column statistics cache evicts the oldest entry only when it is full",
          "[session_assertions]") {
  const auto capacity = ::hyleon::testing::ColumnStatsCacheCapacity();
  REQUIRE((capacity > 1));
  hyleon::storage::LanceTableStats stats;
  stats.emplace_back();
  const auto uri_at = [](std::size_t index) {
    return "s3://bucket/column_stats_threshold_" + std::to_string(index) + ".lance";
  };
  ::hyleon::testing::DrainColumnStatsCache();

  for (std::size_t index = 0; index < capacity; index++) {
    hyleon::storage::StoreLanceColumnStats(uri_at(index), 1, {"id"}, stats);
  }
  REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() == capacity));

  hyleon::storage::StoreLanceColumnStats(uri_at(capacity), 1, {"id"}, stats);
  REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() == capacity));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(
               hyleon::storage::LanceColumnStatsKey(uri_at(0), 1)) == nullptr));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(
               hyleon::storage::LanceColumnStatsKey(uri_at(1), 1)) != nullptr));
  REQUIRE((hyleon::storage::LookupLanceColumnStats(
               hyleon::storage::LanceColumnStatsKey(uri_at(capacity), 1)) != nullptr));

  for (std::size_t index = 1; index <= capacity; index++) {
    hyleon::storage::LanceInvalidateColumnStatsForPath(uri_at(index));
  }
  REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() == 0));
}

TEST_CASE("the column statistics cache is usable from many threads at once",
          "[session_assertions]") {
  constexpr int kWorkers = 8;
  std::atomic<int> ready{0};
  std::atomic<int> failures{0};
  hyleon::storage::LanceTableStats stats;
  stats.emplace_back();
  std::vector<std::thread> workers;
  workers.reserve(kWorkers);
  for (int worker = 0; worker < kWorkers; worker++) {
    workers.emplace_back([&, worker]() {
      const auto uri = "s3://bucket/column_stats_order_" + std::to_string(worker) + ".lance";
      ready.fetch_add(1);
      while (ready.load() < kWorkers) {
      }
      for (int round = 0; round < 32; round++) {
        hyleon::storage::StoreLanceColumnStats(uri, 1, {"id"}, stats);
        if (hyleon::storage::LookupLanceColumnStats(hyleon::storage::LanceColumnStatsKey(uri, 1)) ==
            nullptr) {
          failures.fetch_add(1);
        }
        if ((round % 8) == 7) {
          hyleon::storage::LanceInvalidateColumnStatsForPath(uri);
        }
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
  REQUIRE((failures.load() == 0));
  for (int worker = 0; worker < kWorkers; worker++) {
    hyleon::storage::LanceInvalidateColumnStatsForPath("s3://bucket/column_stats_order_" +
                                                       std::to_string(worker) + ".lance");
  }
}

TEST_CASE("the column statistics cache keeps a bounded number of entries", "[session_assertions]") {
  const auto capacity = ::hyleon::testing::ColumnStatsCacheCapacity();
  REQUIRE((capacity > 1));
  hyleon::storage::LanceTableStats stats;
  stats.emplace_back();

  for (std::size_t index = 0; index < capacity + 2; index++) {
    hyleon::storage::StoreLanceColumnStats(
        "s3://bucket/column_stats_bounded_" + std::to_string(index) + ".lance", 1, {"id"}, stats);
    REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() <= capacity));
  }

  const auto newest = "s3://bucket/column_stats_bounded_" + std::to_string(capacity + 1) + ".lance";
  REQUIRE((hyleon::storage::LookupLanceColumnStats(
               hyleon::storage::LanceColumnStatsKey(newest, 1)) != nullptr));

  for (std::size_t index = 0; index < capacity + 2; index++) {
    hyleon::storage::LanceInvalidateColumnStatsForPath("s3://bucket/column_stats_bounded_" +
                                                       std::to_string(index) + ".lance");
  }
  REQUIRE((::hyleon::testing::ColumnStatsCacheEntryCount() < capacity));

  const auto invalidations = ::hyleon::testing::ColumnStatsInvalidationCapacity();
  REQUIRE((invalidations > 1));
  for (std::size_t index = 0; index < invalidations + 2; index++) {
    hyleon::storage::LanceInvalidateColumnStatsForPath("s3://bucket/column_stats_invalidated_" +
                                                       std::to_string(index) + ".lance");
    REQUIRE((::hyleon::testing::ColumnStatsInvalidationCount() <= invalidations));
  }
}

TEST_CASE("ANALYZE TABLE stores only the version summary", "[session_assertions]") {
  PlanFixture fixture("analyze_summary_only");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("analyze_meta.duckdb")));
  Execute(db, "CREATE DATABASE an LOCATION " + SqlLiteral(fixture.Path("analyze_db")));
  Execute(db, "COPY (SELECT 1::BIGINT AS id, 'only'::VARCHAR AS label) TO " +
                  SqlLiteral(fixture.Path("events.lance")) + " (FORMAT lance, mode 'create')");
  Execute(db, "CREATE TABLE an.public.events LOCATION " + SqlLiteral(fixture.Path("events.lance")));
  Execute(db, "ANALYZE TABLE an.public.events");

  const auto statistics = StatisticsOf(db, "an", "public", "events");
  REQUIRE((statistics.size() == 1));
  REQUIRE((statistics.front().row_count == 1));
  REQUIRE((statistics.front().columns_json == "[]"));

  RequireContains(ExecuteExpectError(db, "ANALYZE TABLE an.public.events WITH (scan = true)"),
                  "syntax error at or near");
}

TEST_CASE("a bare table name in ANALYZE TABLE and OPTIMIZE resolves through the session schema",
          "[session_assertions]") {
  PlanFixture fixture("maintenance_session_schema");
  auto& db = fixture.Db();
  Execute(db, "SET hyleon_metadata_path = " + SqlLiteral(fixture.Path("schema_meta.duckdb")));
  Execute(db, "CREATE DATABASE an LOCATION " + SqlLiteral(fixture.Path("schema_db")));
  Execute(db, "CREATE SCHEMA an.other");
  Execute(db, "COPY (SELECT 1::BIGINT AS id) TO " +
                  SqlLiteral(fixture.Path("public_events.lance")) +
                  " (FORMAT lance, mode 'create')");
  Execute(db, "COPY (SELECT * FROM (VALUES (1::BIGINT), (2::BIGINT)) t(id)) TO " +
                  SqlLiteral(fixture.Path("other_events.lance")) +
                  " (FORMAT lance, mode 'create')");
  Execute(db, "CREATE TABLE an.public.events LOCATION " +
                  SqlLiteral(fixture.Path("public_events.lance")));
  Execute(db, "CREATE TABLE an.other.events LOCATION " +
                  SqlLiteral(fixture.Path("other_events.lance")));
  Execute(db, "USE an");
  Execute(db, "SET schema = 'other'");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM events") == 2));

  Execute(db, "ANALYZE TABLE events");
  const auto statistics = StatisticsOf(db, "an", "other", "events");
  REQUIRE((statistics.size() == 1));
  REQUIRE((statistics.front().row_count == 2));
  REQUIRE((StatisticsOf(db, "an", "public", "events").empty()));

  const auto optimized = QueryRowsAsText(db, "OPTIMIZE events");
  REQUIRE((optimized.size() == 1));
  RequireContains(optimized.front(), "other_events.lance");
}

TEST_CASE("a cancelled replaced-version cleanup keeps the query cancelled",
          "[session_assertions]") {
  REQUIRE_THROWS_AS(
      [] {
        try {
          throw InterruptException();
        } catch (const std::exception& error) {
          ::hyleon::common::HyleonRethrowIfFatal(error);
        }
      }(),
      InterruptException);
}

TEST_CASE("a Lance DELETE whose transaction cannot be finished reports the failure, not zero rows",
          "[session_assertions]") {
  PlanFixture fixture("delete_transaction_failure");
  auto& db = fixture.Db();
  Execute(db, "ATTACH " + fixture.Quoted("lake") + " AS del_fail (TYPE LANCE)");
  Execute(db, "CREATE TABLE del_fail.public.t (id BIGINT)");
  Execute(db, "INSERT INTO del_fail.public.t VALUES (1), (2), (3)");
  RequireRows(db, "SELECT count(*) FROM del_fail.public.t", {"3"});

  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(fixture.Path("lake/t.lance"))) {
    if (entry.is_regular_file() && entry.path().extension() == ".lance") {
      std::filesystem::remove(entry.path());
    }
  }

  const auto error = ExecuteExpectError(db, "DELETE FROM del_fail.public.t WHERE id = 1");
  INFO("delete error: " << error);
  RequireContains(error, "Failed to finish Lance DELETE transaction for");
}

TEST_CASE("a failed replaced-version cleanup keeps an ordinary failure ordinary",
          "[session_assertions]") {
  const auto classified = [] {
    try {
      throw Exception(ExceptionType::IO, "the object store refused the delete");
    } catch (const std::exception& error) {
      ::hyleon::common::HyleonRethrowIfFatal(error);
      return HyleonClassifyExceptionMessage(error.what());
    }
  }();
  REQUIRE(classified.parsed);
  REQUIRE((classified.type == ExceptionType::IO));
  REQUIRE((classified.message == "the object store refused the delete"));
}

TEST_CASE("a database export from a Lance catalog imports into another database",
          "[session_assertions]") {
  PlanFixture fixture("export_import_database");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("export_source");
  Execute(db, "CREATE TABLE export_source.public.export_events (id BIGINT, label VARCHAR)");
  Execute(db, "INSERT INTO export_source.public.export_events VALUES (1, 'alpha'), (2, 'beta')");

  const auto directory = fixture.Path("export");
  Execute(db, "EXPORT DATABASE export_source TO " + SqlLiteral(directory) + " (FORMAT csv)");
  std::ifstream schema(std::filesystem::path(directory) / "schema.sql");
  REQUIRE(schema.good());
  const std::string schema_text((std::istreambuf_iterator<char>(schema)),
                                std::istreambuf_iterator<char>());
  INFO(schema_text);
  REQUIRE((schema_text.find("CREATE SCHEMA IF NOT EXISTS public;") != std::string::npos));

  Execute(db, "CREATE DATABASE import_target LOCATION " + fixture.Quoted("import_target_lake"));
  Execute(db, "USE import_target");
  Execute(db, "IMPORT DATABASE " + SqlLiteral(directory));
  RequireRows(db, "SELECT id, label FROM import_target.public.export_events ORDER BY id",
              {"1|alpha", "2|beta"});
}

}
