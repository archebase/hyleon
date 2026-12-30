#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"

#include <string>
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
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
