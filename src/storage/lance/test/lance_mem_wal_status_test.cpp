#include "catch.hpp"

#include <cstdint>
#include <string>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mem_wal_test_sync.hpp"
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using duckdb::IOException;
using ::hyleon::testing::Execute;
using ::hyleon::testing::PlanFixture;

void CreateDatasetWithAnOrdinaryMemWalNamedIndex(PlanFixture& fixture) {
  auto& db = fixture.Db();
  fixture.CreateCatalog("mem_wal_status_db",
                        "CREATE TABLE mem_wal_status_db.public.t (id BIGINT, tag VARCHAR)");
  {
    auto* dataset = lance_open_dataset(fixture.Path("lake/t.lance").c_str());
    REQUIRE((dataset != nullptr));
    REQUIRE((lance_dataset_mem_wal_detach(dataset) == 0));
    const int64_t version = lance_dataset_version(dataset);
    lance_close_dataset(dataset);
    ::hyleon::testing::PublishExternalDatasetVersion(db, "mem_wal_status_db", "public", "t",
                                                     fixture.Path("lake/t.lance"), version);
  }
  Execute(db, "INSERT INTO mem_wal_status_db.public.t VALUES (1, 'x'), (2, 'y')");
  Execute(db, "CREATE INDEX __lance_mem_wal ON mem_wal_status_db.public.t USING BTREE (id)");
}

}

TEST_CASE("the MemWAL status of an uncorrupted dataset reports whether MemWAL is enabled",
          "[lance_mem_wal_status]") {
  REQUIRE(!LanceDatasetMemWalEnabled(nullptr));

  PlanFixture fixture("lance_mem_wal_status_enabled");
  fixture.CreateCatalog("mem_wal_status_db",
                        "CREATE TABLE mem_wal_status_db.public.t (id BIGINT, tag VARCHAR, "
                        "PRIMARY KEY (id))");
  Execute(fixture.Db(), "INSERT INTO mem_wal_status_db.public.t VALUES (1, 'x'), (2, 'y')");
  auto* dataset = lance_open_dataset(fixture.Path("lake/t.lance").c_str());
  REQUIRE((dataset != nullptr));
  REQUIRE((LanceDatasetMemWalEnabled(dataset)));
  REQUIRE((lance_dataset_mem_wal_detach(dataset) == 0));
  REQUIRE((!LanceDatasetMemWalEnabled(dataset)));
  lance_close_dataset(dataset);
}

TEST_CASE("a dataset whose MemWAL status cannot be read reports the failure",
          "[lance_mem_wal_status]") {
  PlanFixture fixture("lance_mem_wal_status_failure");
  CreateDatasetWithAnOrdinaryMemWalNamedIndex(fixture);

  auto* dataset = lance_open_dataset(fixture.Path("lake/t.lance").c_str());
  REQUIRE((dataset != nullptr));
  char* json = nullptr;
  REQUIRE((lance_dataset_mem_wal_status(dataset, &json) != 0));
  REQUIRE((json == nullptr));
  try {
    static_cast<void>(LanceDatasetMemWalEnabled(dataset));
    FAIL("a failed MemWAL status came back as MemWAL disabled");
  } catch (const IOException& error) {
    const std::string message(error.what());
    INFO("status error: " << message);
    REQUIRE((message.find("Failed to read the MemWAL status of the Lance dataset") !=
             std::string::npos));
    REQUIRE((message.find("Lance error: ") != std::string::npos));
    REQUIRE((message.find("Index details") != std::string::npos));
  }
  lance_close_dataset(dataset);

  fixture.Reopen();
  auto& reopened = fixture.Db();
  Execute(reopened,
          "ATTACH " + SqlLiteral(fixture.Path("lake")) + " AS mem_wal_status_db (TYPE LANCE)");
  const auto error =
      ExecuteExpectError(reopened, "SELECT count(*) FROM mem_wal_status_db.public.t");
  INFO("scan error: " << error);
  REQUIRE(
      (error.find("Failed to read the MemWAL status of the Lance dataset") != std::string::npos));
}
