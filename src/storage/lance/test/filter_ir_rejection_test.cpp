#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "catch.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/hyleon/storage/lance/ffi/arrow_compat.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "hyleon/testing/plan_fixture.hpp"
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::Execute;
using ::hyleon::testing::LanceTestData;
using ::hyleon::testing::PlanFixture;

void* OpenDataset(const std::string& literal) {
  const auto path = std::filesystem::path(literal.substr(1, literal.size() - 2));
  return lance_open_dataset(path.c_str());
}

std::string LineitemCopy(PlanFixture& fixture) {
  Execute(fixture.Db(), "COPY (SELECT l_orderkey AS id, l_comment AS s, l_quantity AS q FROM '" +
                            LanceTestData("tpch_sf0_01/lineitem.lance") + "' LIMIT 200) TO " +
                            fixture.Quoted("filter_rejection.lance") +
                            " (FORMAT lance, mode 'overwrite')");
  return fixture.Quoted("filter_rejection.lance");
}

void* OpenDatasetStream(void* dataset, const std::string& filter_ir) {
  const std::vector<uint8_t> bytes(filter_ir.begin(), filter_ir.end());
  return lance_create_dataset_stream_ir(dataset, nullptr, 0, bytes.data(), bytes.size(), nullptr);
}

void CloseStream(void* stream) {
  if (stream != nullptr) {
    lance_close_stream(stream);
  }
}

}

TEST_CASE("A rejected filter IR at stream creation is retried without the filter",
          "[filter_ir_rejection]") {
  PlanFixture fixture("filter_ir_rejection_checked");
  const auto path = LineitemCopy(fixture);
  auto* dataset = OpenDataset(path);
  REQUIRE((dataset != nullptr));

  const auto rejected = LanceCreateStreamChecked(OpenDatasetStream(dataset, "LFT"));
  INFO(rejected.failure.message);
  INFO(rejected.failure.raw_message);
  REQUIRE(rejected.IsFailure());
  REQUIRE((rejected.failure.code == LANCE_ERROR_FILTER_IR_REJECTED));
  REQUIRE_FALSE((rejected.failure.message.empty()));
  REQUIRE_FALSE((rejected.failure.raw_message.empty()));
  REQUIRE(LanceIsFilterPushdownUnsupported(rejected.failure));

  const auto decision = LanceDecideFilterFallback(rejected.failure, false, false);
  REQUIRE((decision.retry));
  REQUIRE((decision.count_fallback));

  const auto retried = LanceCreateStreamChecked(OpenDatasetStream(dataset, ""));
  REQUIRE(retried.IsSuccess());
  REQUIRE((retried.failure.code == 0));
  REQUIRE_FALSE((retried.IsFailure()));
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(retried.failure));
  REQUIRE_FALSE(LanceDecideFilterFallback(retried.failure, false, false).retry);
  CloseStream(retried.stream);

  lance_close_dataset(dataset);
}

TEST_CASE("A rejected filter IR payload keeps its own code", "[filter_ir_rejection]") {
  PlanFixture fixture("filter_ir_rejection_payload");
  const auto path = LineitemCopy(fixture);
  auto* dataset = OpenDataset(path);
  REQUIRE((dataset != nullptr));

  const auto rejected = LanceCreateStreamChecked(OpenDatasetStream(dataset, "LFT1\x02"));
  REQUIRE(rejected.IsFailure());
  REQUIRE((rejected.failure.code == LANCE_ERROR_FILTER_IR_REJECTED));
  REQUIRE(LanceIsFilterPushdownUnsupported(rejected.failure));
  REQUIRE(LanceDecideFilterFallback(rejected.failure, false, false).retry);
  const auto first = LanceConsumeLastError();
  REQUIRE((first.code == LANCE_ERROR_FILTER_IR_REJECTED));
  REQUIRE_FALSE(first.message.empty());
  const auto second = LanceConsumeLastError();
  REQUIRE((second.code == LANCE_ERROR_FILTER_IR_REJECTED));
  REQUIRE((second.message == first.message));

  lance_close_dataset(dataset);
}
