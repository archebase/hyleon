#include "duckdb.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "lance_test_support.hpp"
#include "mem_wal_test_sync.hpp"

#include <cstdint>
#include <string>
#include <vector>

#include "catch.hpp"
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::duckdb::hyleon::storage::lance::kLanceFieldPrimaryKeyPositionMetadataKey;
using ::duckdb::hyleon::storage::lance::LanceParseMetadataTsv;
using ::hyleon::testing::PlanFixture;

std::string MemWalStatus(void* dataset) {
  char* json = nullptr;
  REQUIRE((lance_dataset_mem_wal_status(dataset, &json) == 0));
  REQUIRE((json != nullptr));
  return duckdb::hyleon::storage::lance::LanceTakeFfiString(json);
}

std::string PrimaryKeyPosition(void* dataset, const std::string& column) {
  const auto metadata =
      LanceParseMetadataTsv(lance_dataset_list_field_metadata(dataset, column.c_str()),
                            "field metadata of column \"" + column + "\"");
  const auto entry = metadata.find(kLanceFieldPrimaryKeyPositionMetadataKey);
  REQUIRE((entry != metadata.end()));
  return entry->second;
}
}

TEST_CASE("composite primary key tables store all key metadata and support DML",
          "[composite_primary_key]") {
  PlanFixture fixture("composite_primary_key_dml");
  auto& db = fixture.Db();
  fixture.CreateCatalog("cpk_db",
                        "CREATE TABLE cpk_db.public.t (a BIGINT, b VARCHAR, v BIGINT, "
                        "PRIMARY KEY (a, b))");
  RequireRows(db,
              "SELECT constraint_type FROM information_schema.table_constraints "
              "WHERE table_name = 't' AND constraint_type = 'PRIMARY KEY'",
              {"PRIMARY KEY"});
  RequireRows(db,
              "SELECT column_name FROM information_schema.key_column_usage "
              "WHERE table_name = 't' ORDER BY ordinal_position",
              {"a", "b"});
  auto* dataset = lance_open_dataset(fixture.Path("lake/t.lance").c_str());
  REQUIRE((dataset != nullptr));
  const auto status = MemWalStatus(dataset);
  REQUIRE((status.find("\"primary_key_columns\":[\"a\",\"b\"]") != std::string::npos));
  REQUIRE((status.find("\"transform\":\"bucket\"") != std::string::npos));
  REQUIRE((status.find("\"num_buckets\":\"16\"") != std::string::npos));
  REQUIRE((PrimaryKeyPosition(dataset, "a") == "1"));
  REQUIRE((PrimaryKeyPosition(dataset, "b") == "2"));
  lance_close_dataset(dataset);

  Execute(db, "INSERT INTO cpk_db.public.t VALUES (1, 'x', 10), (1, 'y', 20), (2, 'x', 30)");
  RequireRows(db, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b",
              {"1|x|10", "1|y|20", "2|x|30"});
  Execute(db, "INSERT INTO cpk_db.public.t VALUES (1, 'x', 11)");
  RequireRows(db, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b",
              {"1|x|11", "1|y|20", "2|x|30"});
  Execute(db, "UPDATE cpk_db.public.t SET v = v + 100 WHERE a = 1 AND b = 'y'");
  RequireRows(db, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b",
              {"1|x|11", "1|y|120", "2|x|30"});
  Execute(db, "UPDATE cpk_db.public.t SET b = 'z', v = 7 WHERE a = 1 AND b = 'y'");
  RequireRows(db, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b",
              {"1|x|11", "1|z|7", "2|x|30"});
  Execute(db, "UPDATE cpk_db.public.t SET b = b WHERE a = 2 AND b = 'x'");
  RequireRows(db, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b",
              {"1|x|11", "1|z|7", "2|x|30"});
  Execute(db, "DELETE FROM cpk_db.public.t WHERE a = 1 AND b = 'x'");
  RequireRows(db, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b", {"1|z|7", "2|x|30"});
  Execute(db, "DELETE FROM cpk_db.public.t WHERE a = 1 AND b = 'missing'");
  RequireRows(db, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b", {"1|z|7", "2|x|30"});

  fixture.Reopen();
  auto& reopened = fixture.Db();
  Execute(reopened, "ATTACH " + SqlLiteral(fixture.Path("lake")) + " AS cpk_db (TYPE LANCE)");
  RequireRows(reopened, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b", {"1|z|7", "2|x|30"});
  Execute(reopened, "UPDATE cpk_db.public.t SET v = 70 WHERE a = 1 AND b = 'z'");
  Execute(reopened, "DELETE FROM cpk_db.public.t WHERE a = 2 AND b = 'x'");
  Execute(reopened, "OPTIMIZE TABLE cpk_db.public.t");
  RequireRows(reopened, "SELECT a, b, v FROM cpk_db.public.t ORDER BY a, b", {"1|z|70"});
}

TEST_CASE("MemWAL migration supports composite primary keys and rejects duplicate tuples",
          "[composite_primary_key]") {
  PlanFixture fixture("composite_primary_key_migration");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("cpk_mig");
  Execute(db,
          "CREATE TABLE cpk_mig.public.hist (a BIGINT, b VARCHAR, v BIGINT, "
          "PRIMARY KEY (a, b))");
  auto* dataset = lance_open_dataset(fixture.Path("lake/hist.lance").c_str());
  REQUIRE((dataset != nullptr));
  REQUIRE((lance_dataset_mem_wal_detach(dataset) == 0));
  const int64_t hist_version = lance_dataset_version(dataset);
  lance_close_dataset(dataset);
  ::hyleon::testing::PublishExternalDatasetVersion(db, "cpk_mig", "public", "hist",
                                                   fixture.Path("lake/hist.lance"), hist_version);
  Execute(db, "INSERT INTO cpk_mig.public.hist VALUES (1, 'x', 10), (1, 'y', 20), (2, 'x', 30)");
  Execute(db, "ALTER TABLE cpk_mig.public.hist ENABLE MEM_WAL");
  Execute(db, "INSERT INTO cpk_mig.public.hist VALUES (1, 'x', 11)");
  RequireRows(db, "SELECT a, b, v FROM cpk_mig.public.hist ORDER BY a, b",
              {"1|x|11", "1|y|20", "2|x|30"});

  Execute(db,
          "CREATE TABLE cpk_mig.public.dups (a BIGINT, b VARCHAR, v BIGINT, "
          "PRIMARY KEY (a, b))");
  dataset = lance_open_dataset(fixture.Path("lake/dups.lance").c_str());
  REQUIRE((dataset != nullptr));
  REQUIRE((lance_dataset_mem_wal_detach(dataset) == 0));
  const int64_t dups_version = lance_dataset_version(dataset);
  lance_close_dataset(dataset);
  ::hyleon::testing::PublishExternalDatasetVersion(db, "cpk_mig", "public", "dups",
                                                   fixture.Path("lake/dups.lance"), dups_version);
  Execute(db,
          "INSERT INTO cpk_mig.public.dups VALUES (1, 'x', 1), (1, 'y', 2), (1, 'x', 3), "
          "(2, 'x', 4)");
  const auto duplicate = EnableMemWal(fixture, "cpk_mig.public.dups");
  REQUIRE((duplicate.find("primary key column contains duplicate rows") != std::string::npos));
  REQUIRE((duplicate.find("resolve duplicates before enabling MemWAL") != std::string::npos));
  REQUIRE((EnableMemWal(fixture, "cpk_mig.public.dups") == duplicate));
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM cpk_mig.public.dups") == 4));
}

TEST_CASE("MemWAL search and row counts work with composite primary keys",
          "[composite_primary_key]") {
  PlanFixture fixture("composite_primary_key_search");
  auto& db = fixture.Db();
  fixture.CreateCatalog("cpk_search",
                        "CREATE TABLE cpk_search.public.t (a BIGINT, b VARCHAR, v BIGINT, "
                        "vec FLOAT[4], text VARCHAR, PRIMARY KEY (a, b))");
  Execute(db,
          "INSERT INTO cpk_search.public.t VALUES "
          "(1, 'x', 10, [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'puppy one'), "
          "(1, 'y', 20, [1.0, 0.0, 0.0, 0.0]::FLOAT[4], 'kitten two'), "
          "(2, 'x', 30, [0.0, 1.0, 0.0, 0.0]::FLOAT[4], 'puppy three')");
  const auto dataset = fixture.Quoted("lake/t.lance");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM cpk_search.public.t") == 3));
  RequireRows(db,
              "SELECT a, b FROM lance_vector_search(" + dataset +
                  ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 3, use_index = false) "
                  "ORDER BY a, b",
              {"1|x", "1|y", "2|x"});
  RequireRows(db,
              "SELECT a, b FROM lance_fts(" + dataset +
                  ", 'text', 'puppy', k = 10) "
                  "ORDER BY a, b",
              {"1|x", "2|x"});
  RequireRows(db,
              "SELECT a, b FROM lance_hybrid_search(" + dataset +
                  ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy', k = 3, "
                  "use_index = false) ORDER BY a, b",
              {"1|x", "1|y", "2|x"});
  Execute(db,
          "INSERT INTO cpk_search.public.t VALUES "
          "(1, 'x', 11, [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'puppy four')");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM cpk_search.public.t") == 3));
  RequireRows(db, "SELECT a, b, v FROM cpk_search.public.t ORDER BY a, b",
              {"1|x|11", "1|y|20", "2|x|30"});
  Execute(db, "OPTIMIZE TABLE cpk_search.public.t");
  RequireRows(db, "SELECT a, b, v FROM cpk_search.public.t ORDER BY a, b",
              {"1|x|11", "1|y|20", "2|x|30"});
}
