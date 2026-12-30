#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"

#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"

#include <string>
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

void CreateMemWalSearchTable(duckdb::Connection& db, const std::string& quoted,
                             const std::string& table_sql) {
  Execute(db,
          R"(COPY (
  SELECT 1::BIGINT AS id, [0.0, 0.0, 0.0, 0.0]::FLOAT[4] AS vec, 'puppy one'::VARCHAR AS text
  UNION ALL
  SELECT 2::BIGINT AS id, [1.0, 0.0, 0.0, 0.0]::FLOAT[4] AS vec, 'kitten two'::VARCHAR AS text
  UNION ALL
  SELECT 3::BIGINT AS id, [0.0, 1.0, 0.0, 0.0]::FLOAT[4] AS vec, 'puppy three'::VARCHAR AS text
) TO )" + quoted +
              PlanFixture::LanceWriteOptions("overwrite"));
  const auto path = quoted.substr(1, quoted.size() - 2);
  auto* dataset = lance_open_dataset(path.c_str());
  REQUIRE((dataset != nullptr));
  const auto nullable_rc = lance_dataset_alter_columns_set_nullable(dataset, "id", 0);
  REQUIRE((nullable_rc == 0));
  const auto rc = lance_dataset_mem_wal_initialize(
      dataset, R"({"sharding":{"kind":"bucket","column":"id","num_buckets":16},)"
               R"("primary_key_columns":["id"],"writer_config_defaults":{"durable_write":false,)"
               R"("max_wal_flush_interval_ms":10}})");
  lance_close_dataset(dataset);
  REQUIRE((rc == 0));
  Execute(db, table_sql);
}

}

TEST_CASE("MemWAL tables support vector, full-text and hybrid search and row counts",
          "[search_mem_wal]") {
  PlanFixture fixture("search_mem_wal");
  auto& db = fixture.Db();
  fixture.CreateRegistryDatabase("search_mem_wal_db");
  const auto dataset = fixture.Quoted("lake/search_mem_wal.lance");
  CreateMemWalSearchTable(db, dataset,
                          "CREATE TABLE search_mem_wal_db.public.t LOCATION " + dataset);

  REQUIRE((ScalarCount(db, "SELECT count(*) FROM search_mem_wal_db.public.t") == 3));
  RequireRows(db,
              "SELECT id FROM lance_vector_search(" + dataset +
                  ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 3, use_index = false)"
                  " ORDER BY id",
              {"1", "2", "3"});
  RequireRows(db, "SELECT id FROM lance_fts(" + dataset + ", 'text', 'puppy', k = 10) ORDER BY id",
              {"1", "3"});
  RequireRows(db,
              "SELECT id FROM lance_hybrid_search(" + dataset +
                  ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy', k = 3,"
                  " use_index = false) ORDER BY id",
              {"1", "2", "3"});

  Execute(db,
          "INSERT INTO search_mem_wal_db.public.t VALUES "
          "(4, [0.1, 0.0, 0.0, 0.0]::FLOAT[4], 'puppy four')");
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM search_mem_wal_db.public.t") == 4));
  RequireRows(db,
              "SELECT id FROM lance_vector_search(" + dataset +
                  ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 4, use_index = false)"
                  " ORDER BY id",
              {"1", "2", "3", "4"});
  RequireRows(db,
              "SELECT id FROM lance_vector_search(" + dataset +
                  ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 1, prefilter = true,"
                  " use_index = false) WHERE id = 4 ORDER BY id",
              {"4"});
  RequireRows(db, "SELECT id FROM lance_fts(" + dataset + ", 'text', 'puppy', k = 10) ORDER BY id",
              {"1", "3", "4"});
  RequireRows(db,
              "SELECT id FROM lance_fts(" + dataset +
                  ", 'text', 'puppy', k = 10, prefilter = true)"
                  " WHERE id >= 3 ORDER BY id",
              {"3", "4"});
  RequireRows(db,
              "SELECT id FROM lance_hybrid_search(" + dataset +
                  ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy', k = 4,"
                  " use_index = false) ORDER BY id",
              {"1", "2", "3", "4"});
  REQUIRE((ScalarCount(db, "SELECT count(*) FROM (SELECT id FROM lance_hybrid_search(" + dataset +
                               ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], 'text', 'puppy',"
                               " k = 2, use_index = false))") == 2));

  const auto plan =
      ExplainPlan(db, PlanKind::Physical,
                  "SELECT id FROM lance_vector_search(" + dataset +
                      ", 'vec', [0.0, 0.0, 0.0, 0.0]::FLOAT[4], k = 2, use_index = false,"
                      " explain_verbose = true)");
  REQUIRE(!PlanField(db, plan, "Lance Plan (Bind)").empty());

  const auto table_plan =
      ExplainPlan(db, PlanKind::Physical, "SELECT id FROM search_mem_wal_db.public.t");
  REQUIRE((PlanField(db, table_plan, "Lance MemWAL") == "true"));
}
