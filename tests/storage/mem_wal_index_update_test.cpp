#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"

#include <string>

using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;

}

TEST_CASE("MemWAL UPDATE works after index creation and base compaction",
          "[mem_wal_index_update]") {
  PlanFixture fixture("mem_wal_index_update");
  auto& db = fixture.Db();
  fixture.CreateCatalog("miu", "CREATE TABLE miu.public.t (id BIGINT PRIMARY KEY, v VARCHAR)");
  Execute(db, "INSERT INTO miu.public.t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
  Execute(db, "CREATE INDEX idx ON miu.public.t USING BTREE (id)");
  Execute(db, "UPDATE miu.public.t SET v = 'x' WHERE id = 2");
  RequireRows(db, "SELECT id, v FROM miu.public.t ORDER BY id", {"1|a", "2|x", "3|c"});
  Execute(db, "DROP INDEX idx");
  Execute(db, "UPDATE miu.public.t SET v = 'y' WHERE id = 3");
  RequireRows(db, "SELECT id, v FROM miu.public.t ORDER BY id", {"1|a", "2|x", "3|y"});
}

TEST_CASE("append-only MemWAL UPDATE sees WAL increments over a base dataset",
          "[mem_wal_index_update]") {
  PlanFixture fixture("mem_wal_base_wal_update");
  auto& db = fixture.Db();
  fixture.CreateCatalog("mw", "CREATE TABLE mw.public.seed (id BIGINT, v VARCHAR)");
  Execute(db,
          "COPY (SELECT 1::BIGINT AS id, 'a'::VARCHAR AS v UNION ALL SELECT 2, 'b' "
          "UNION ALL SELECT 3, 'c') TO " +
              fixture.Quoted("lake/base.lance") + " (FORMAT lance, mode 'overwrite')");
  Execute(db, "CREATE TABLE mw.public.base LOCATION " + fixture.Quoted("lake/base.lance"));
  Execute(db, "ALTER TABLE mw.public.base ENABLE MEM_WAL");
  Execute(db, "INSERT INTO mw.public.base VALUES (100, 'wal')");
  Execute(db, "UPDATE mw.public.base SET v = 'updated' WHERE id = 100");
  RequireRows(db, "SELECT id, v FROM mw.public.base WHERE id = 100", {"100|updated"});
}

TEST_CASE("append-only MemWAL UPDATE and DELETE leave another session uncommitted append out",
          "[mem_wal_index_update]") {
  PlanFixture fixture("mem_wal_append_only_uncommitted_dml");
  auto& writer = fixture.Db();
  fixture.CreateRegistryDatabase("mw");
  Execute(writer, "CREATE TABLE mw.public.t (id BIGINT, v VARCHAR)");
  Execute(writer, "INSERT INTO mw.public.t VALUES (0, 'committed')");
  auto peer = fixture.PeerConnection();
  Execute(peer, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(peer, "SET hyleon_metadata_path = " + fixture.Quoted("metadata.duckdb"));
  auto reader = fixture.PeerConnection();
  Execute(reader, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(reader, "SET hyleon_metadata_path = " + fixture.Quoted("metadata.duckdb"));

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO mw.public.t VALUES (1, 'uncommitted')");
  RequireRows(peer, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|committed"});
  Execute(peer, "UPDATE mw.public.t SET v = 'changed' WHERE id = 0");
  RequireRows(peer, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|changed"});
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|changed"});
  Execute(writer, "ROLLBACK");
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|changed"});

  Execute(peer, "INSERT INTO mw.public.t VALUES (2, 'keep')");
  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO mw.public.t VALUES (3, 'uncommitted')");
  Execute(peer, "DELETE FROM mw.public.t WHERE id = 2");
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|changed"});
  Execute(writer, "ROLLBACK");
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|changed"});

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO mw.public.t VALUES (4, 'uncommitted')");
  Execute(peer, "UPDATE mw.public.t SET v = 'latest' WHERE id = 0");
  const auto conflict = ExecuteExpectError(writer, "COMMIT");
  REQUIRE((conflict.find("40001") != std::string::npos));
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|latest"});
}
TEST_CASE("append-only MemWAL filtered CREATE INDEX leaves another session uncommitted append out",
          "[mem_wal_index_update]") {
  PlanFixture fixture("mem_wal_append_only_uncommitted_filtered_index");
  auto& writer = fixture.Db();
  fixture.CreateRegistryDatabase("mw");
  Execute(writer, "CREATE TABLE mw.public.t (id BIGINT, v VARCHAR)");
  Execute(writer, "INSERT INTO mw.public.t VALUES (0, 'committed')");
  Execute(writer, "CREATE INDEX idx ON mw.public.t USING BTREE (id)");
  auto peer = fixture.PeerConnection();
  Execute(peer, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(peer, "SET hyleon_metadata_path = " + fixture.Quoted("metadata.duckdb"));
  auto reader = fixture.PeerConnection();
  Execute(reader, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(reader, "SET hyleon_metadata_path = " + fixture.Quoted("metadata.duckdb"));

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO mw.public.t VALUES (1, 'uncommitted')");
  Execute(peer, "CREATE INDEX idx WITH (mode = 'append') FROM (SELECT 0::BIGINT AS fragment_id)");
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|committed"});
  Execute(writer, "ROLLBACK");
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|committed"});
}

TEST_CASE("append-only MemWAL OPTIMIZE leaves another session uncommitted append out",
          "[mem_wal_index_update]") {
  PlanFixture fixture("mem_wal_append_only_uncommitted_optimize");
  auto& writer = fixture.Db();
  fixture.CreateRegistryDatabase("mw");
  Execute(writer, "CREATE TABLE mw.public.t (id BIGINT, v VARCHAR)");
  Execute(writer, "INSERT INTO mw.public.t VALUES (0, 'committed')");
  auto peer = fixture.PeerConnection();
  Execute(peer, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(peer, "SET hyleon_metadata_path = " + fixture.Quoted("metadata.duckdb"));
  auto reader = fixture.PeerConnection();
  Execute(reader, "SET hyleon_metadata_backend = 'duckdb'");
  Execute(reader, "SET hyleon_metadata_path = " + fixture.Quoted("metadata.duckdb"));

  Execute(writer, "BEGIN TRANSACTION");
  Execute(writer, "INSERT INTO mw.public.t VALUES (1, 'uncommitted')");
  Execute(peer, "OPTIMIZE TABLE mw.public.t");
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|committed"});
  Execute(writer, "ROLLBACK");
  RequireRows(reader, "SELECT id, v FROM mw.public.t ORDER BY id", {"0|committed"});
}