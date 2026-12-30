#include "duckdb.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/main/connection.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include "catch.hpp"

#include "hyleon/testing/plan_fixture.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;

using duckdb::Connection;
using ::duckdb::hyleon::storage::lance::LanceStorageLocationMarkedForDeletion;

void WriteFile(const std::filesystem::path& path, const std::string& content) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path);
  out << content;
}

bool Marked(Connection& connection, const std::filesystem::path& dataset) {
  bool marked = false;
  connection.context->RunFunctionInTransaction([&]() {
    marked = LanceStorageLocationMarkedForDeletion(*connection.context, dataset.string());
  });
  return marked;
}

void Remove(Connection& connection, const std::filesystem::path& dataset) {
  connection.context->RunFunctionInTransaction([&]() {
    duckdb::hyleon::storage::lance::RemoveLanceDatasetAt(*connection.context, dataset.string());
  });
}

}

TEST_CASE("a removal that runs to the end leaves no marker behind", "[deletion_marker]") {
  PlanFixture fixture("deletion_marker_removal");
  auto& db = fixture.Db();
  fixture.CreateCatalog("marker_db", "CREATE TABLE marker_db.public.t (id BIGINT)");
  Execute(db, "INSERT INTO marker_db.public.t VALUES (1), (2)");
  const auto dataset = std::filesystem::path(fixture.Path("lake/t.lance"));
  REQUIRE(std::filesystem::is_directory(dataset));
  REQUIRE(!Marked(db, dataset));

  Remove(db, dataset);

  REQUIRE(!std::filesystem::exists(dataset));
  REQUIRE(!Marked(db, dataset));
}

TEST_CASE("a marked leftover is removed instead of being written over", "[deletion_marker]") {
  PlanFixture fixture("deletion_marker_leftover");
  auto& db = fixture.Db();
  fixture.CreateCatalog("marker_db", "CREATE TABLE marker_db.public.t (id BIGINT)");
  Execute(db, "INSERT INTO marker_db.public.t VALUES (1), (2)");
  const auto dataset = std::filesystem::path(fixture.Path("lake/t.lance"));

  WriteFile(dataset / kLanceDeletingMarkerFile, "deleting");
  const auto leftover = dataset / "data" / "leftover.bin";
  WriteFile(leftover, "not a dataset file");
  REQUIRE(Marked(db, dataset));

  Execute(db, "CREATE OR REPLACE TABLE marker_db.public.t (id BIGINT, label VARCHAR)");

  REQUIRE(!std::filesystem::exists(leftover));
  REQUIRE(!Marked(db, dataset));
  auto count = db.Query("SELECT count(*) FROM marker_db.public.t");
  REQUIRE((!count->HasError()));
  REQUIRE((count->Collection().GetValue(0, 0).GetValue<int64_t>() == 0));
}
