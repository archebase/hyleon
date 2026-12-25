#include "catch.hpp"

#include <cstdint>
#include <string>

#include "lance_arrow_compat.hpp"
#include "lance_common.hpp"
#include "lance_ffi.hpp"

namespace {

using duckdb::LanceCreateStreamChecked;
using duckdb::LanceDecideFilterFallback;
using duckdb::LanceDescribeStreamCreateFailure;
using duckdb::LanceDescribeStreamNextFailure;
using duckdb::LanceExecStreamCreateMessage;
using duckdb::LanceIsFilterPushdownUnsupported;
using duckdb::LanceJoinStreamCreateFailures;
using duckdb::LanceReadStreamNext;
using duckdb::LanceStreamCreateFailure;
using duckdb::LanceStreamCreateOutcomeOfRawHandle;
using duckdb::LanceStreamNextOutcome;
using duckdb::LanceStreamNextStatus;
using duckdb::LanceStreamOutcomeOfRawStatus;
using duckdb::ThrowLanceExecStreamCreateFailure;

void* FakeBatch() {
  static int fake_batch = 0;
  return &fake_batch;
}

LanceStreamCreateFailure FailureFromLastError() {
  auto error = duckdb::LanceConsumeLastError();
  LanceStreamCreateFailure failure;
  failure.code = error.code;
  failure.message = duckdb::LanceErrorText(error);
  failure.raw_message = error.raw_message;
  return failure;
}

LanceStreamCreateFailure MakeFailure(int32_t code, const std::string& message) {
  LanceStreamCreateFailure failure;
  failure.code = code;
  failure.message = message;
  failure.raw_message = message;
  return failure;
}

}

TEST_CASE("Lance stream next decodes a delivered batch as a batch", "[stream_failure_decode]") {
  const auto outcome = LanceStreamOutcomeOfRawStatus(0, FakeBatch());
  REQUIRE(outcome.IsBatch());
  REQUIRE_FALSE(outcome.IsEnd());
  REQUIRE_FALSE(outcome.IsError());
  REQUIRE((outcome.batch == FakeBatch()));
}

TEST_CASE("Lance stream next decodes the end of the stream", "[stream_failure_decode]") {
  const auto outcome = LanceStreamOutcomeOfRawStatus(1, nullptr);
  REQUIRE(outcome.IsEnd());
  REQUIRE_FALSE(outcome.IsBatch());
  REQUIRE_FALSE(outcome.IsError());
  REQUIRE((outcome.batch == nullptr));
}

TEST_CASE("Lance stream next decodes an error status as an error", "[stream_failure_decode]") {
  const auto outcome = LanceStreamOutcomeOfRawStatus(-1, nullptr);
  REQUIRE(outcome.IsError());
  REQUIRE_FALSE(outcome.IsBatch());
  REQUIRE_FALSE(outcome.IsEnd());
  const auto described = LanceDescribeStreamNextFailure(outcome);
  REQUIRE_FALSE(described.empty());
  REQUIRE((described.find("Lance error code") != std::string::npos));
}

TEST_CASE("Lance stream next rejects an undocumented status and a contradictory batch",
          "[stream_failure_decode]") {
  const auto undocumented = LanceStreamOutcomeOfRawStatus(7, nullptr);
  REQUIRE(undocumented.IsError());
  REQUIRE((LanceDescribeStreamNextFailure(undocumented).find("undocumented") != std::string::npos));

  const auto missing_batch = LanceStreamOutcomeOfRawStatus(0, nullptr);
  REQUIRE(missing_batch.IsError());

  const auto batch_with_end = LanceStreamOutcomeOfRawStatus(1, FakeBatch());
  REQUIRE(batch_with_end.IsError());
  REQUIRE((batch_with_end.batch == nullptr));
  REQUIRE((batch_with_end.trailing_batches.size() == 1));
  REQUIRE((batch_with_end.trailing_batches[0] == FakeBatch()));
}

TEST_CASE("Lance stream next fails on a null stream instead of reporting a batch",
          "[stream_failure_decode]") {
  const auto outcome = LanceReadStreamNext(nullptr);
  REQUIRE(outcome.IsError());
  REQUIRE((outcome.batch == nullptr));
  REQUIRE_FALSE(LanceDescribeStreamNextFailure(outcome).empty());
}

TEST_CASE("Lance stream creation keeps the error it consumed", "[stream_failure_decode]") {
  const auto created = LanceCreateStreamChecked(nullptr);
  REQUIRE_FALSE(created.IsSuccess());
  REQUIRE(created.IsFailure());
  REQUIRE((created.stream == nullptr));
  const auto described = LanceDescribeStreamCreateFailure(created.failure);
  REQUIRE_FALSE(described.empty());
  REQUIRE((described.find("Lance error code") != std::string::npos));

  const auto injected = LanceStreamCreateOutcomeOfRawHandle(
      nullptr, MakeFailure(16, "lance_create_dataset_stream_ir: object store unreachable"));
  REQUIRE(injected.IsFailure());
  REQUIRE((injected.failure.code == 16));
  REQUIRE((LanceDescribeStreamCreateFailure(injected.failure).find("object store unreachable") !=
           std::string::npos));
}

TEST_CASE("Lance stream creation classifies only filter related failures as a fallback",
          "[stream_failure_decode]") {
  REQUIRE(LanceIsFilterPushdownUnsupported(
      MakeFailure(16, "lance_create_dataset_stream_ir: filter_ir: unsupported SQL predicate")));
  REQUIRE(LanceIsFilterPushdownUnsupported(
      MakeFailure(6, "Lance create_fragment_stream_ir: predicate not supported")));
  REQUIRE(LanceIsFilterPushdownUnsupported(
      MakeFailure(LANCE_ERROR_FILTER_IR_REJECTED, "lance_create_dataset_stream_ir: filter_ir")));
  REQUIRE(LanceIsFilterPushdownUnsupported(MakeFailure(
      LANCE_ERROR_FILTER_IR_REJECTED, "lance_create_dataset_stream_ir: filter_ir magic mismatch")));
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(
      MakeFailure(16, "lance_create_dataset_stream_ir: filter_ir: object store unreachable")));
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(
      MakeFailure(16, "lance_create_dataset_stream_ir: object store unreachable")));
  REQUIRE_FALSE(
      LanceIsFilterPushdownUnsupported(MakeFailure(7, "stream create: connection refused")));
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(
      MakeFailure(16, "unsupported compression codec in data file")));
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(MakeFailure(0, "")));
}

TEST_CASE("Lance filter fallback is decided before the retry and only for filter failures",
          "[stream_failure_decode]") {
  const auto unsupported =
      MakeFailure(16, "lance_create_dataset_stream_ir: filter_ir: unsupported SQL predicate");
  const auto rejected = LanceDecideFilterFallback(unsupported, false, false);
  REQUIRE(rejected.retry);
  REQUIRE(rejected.count_fallback);

  const auto generic = MakeFailure(16, "lance_create_dataset_stream_ir: object store unreachable");
  const auto kept = LanceDecideFilterFallback(generic, false, false);
  REQUIRE_FALSE(kept.retry);
  REQUIRE_FALSE(kept.count_fallback);

  const auto pushed_limit = LanceDecideFilterFallback(unsupported, true, false);
  REQUIRE_FALSE(pushed_limit.retry);
  REQUIRE_FALSE(pushed_limit.count_fallback);

  const auto already_downgraded = LanceDecideFilterFallback(unsupported, false, true);
  REQUIRE_FALSE(already_downgraded.retry);
  REQUIRE_FALSE(already_downgraded.count_fallback);

  const auto dataset_null =
      LanceDecideFilterFallback(MakeFailure(1, "dataset is null"), false, false);
  REQUIRE_FALSE(dataset_null.retry);
  REQUIRE_FALSE(dataset_null.count_fallback);
}

TEST_CASE("Lance filter fallback reads the classification code before any text",
          "[stream_failure_decode]") {
  REQUIRE(LanceIsFilterPushdownUnsupported(MakeFailure(
      LANCE_ERROR_FILTER_IR_REJECTED,
      "lance_create_dataset_stream_ir: filter_ir: malformed predicate the encoder declined")));
  REQUIRE(LanceIsFilterPushdownUnsupported(
      MakeFailure(LANCE_ERROR_FILTER_IR_REJECTED, "the Lance layer reported an error")));
  const auto by_code =
      LanceDecideFilterFallback(MakeFailure(LANCE_ERROR_FILTER_IR_REJECTED, ""), false, false);
  REQUIRE(by_code.retry);
  REQUIRE(by_code.count_fallback);
  REQUIRE_FALSE(
      LanceDecideFilterFallback(MakeFailure(LANCE_ERROR_FILTER_IR_REJECTED, ""), true, false)
          .retry);
  REQUIRE_FALSE(
      LanceDecideFilterFallback(MakeFailure(LANCE_ERROR_FILTER_IR_REJECTED, ""), false, true)
          .retry);
}

TEST_CASE("Lance stream creation classifies a real rejected filter IR as a fallback",
          "[stream_failure_decode]") {
  const auto created = LanceCreateStreamChecked(nullptr);
  REQUIRE(created.IsFailure());
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(created.failure));
  REQUIRE_FALSE(LanceDecideFilterFallback(created.failure, false, false).retry);

  const auto empty = FailureFromLastError();
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(empty));
  REQUIRE_FALSE(LanceDecideFilterFallback(empty, false, false).retry);
}

TEST_CASE("Lance filter fallback classifies a stripped observation as no filter failure",
          "[stream_failure_decode]") {
  const auto observed = FailureFromLastError();
  const auto again = FailureFromLastError();
  REQUIRE((observed.code == again.code));
  REQUIRE((observed.message == again.message));
  REQUIRE_FALSE(LanceDecideFilterFallback(again, false, false).retry);
}

TEST_CASE("Lance filter fallback still recognises a filter the engine refused",
          "[stream_failure_decode]") {
  const auto rejected = MakeFailure(
      7,
      "stream create: Query Execution error: LIKE does not support escape_char other than the "
      "backslash (\\)");
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(rejected));
  const auto unsupported = MakeFailure(
      7, "stream create: Query Execution error: this predicate is not supported in a pushdown");
  REQUIRE(LanceIsFilterPushdownUnsupported(unsupported));
}

TEST_CASE("Lance filter fallback matches filter markers without regard to case",
          "[stream_failure_decode]") {
  REQUIRE(LanceIsFilterPushdownUnsupported(
      MakeFailure(7, "stream create: this PREDICATE is NOT SUPPORTED in a pushdown")));
  REQUIRE(
      LanceIsFilterPushdownUnsupported(MakeFailure(7, "stream create: the FILTER is Unsupported")));
  REQUIRE_FALSE(LanceIsFilterPushdownUnsupported(
      MakeFailure(7, "stream create: this predicate is accepted")));
}

TEST_CASE("Lance filter fallback reporting keeps both attempts", "[stream_failure_decode]") {
  const auto joined = LanceJoinStreamCreateFailures(
      MakeFailure(16, "filter expression is not supported"), MakeFailure(57, "bucket not found"));
  REQUIRE((joined.find("first attempt") != std::string::npos));
  REQUIRE((joined.find("filter expression is not supported") != std::string::npos));
  REQUIRE((joined.find("retry without the pushed-down filter") != std::string::npos));
  REQUIRE((joined.find("bucket not found") != std::string::npos));
}

TEST_CASE("Lance stream outcomes start in a state that cannot pass as data",
          "[stream_failure_decode]") {
  const LanceStreamNextOutcome empty;
  REQUIRE(empty.IsError());
  REQUIRE((empty.status == LanceStreamNextStatus::ERROR));
  REQUIRE((empty.batch == nullptr));
  REQUIRE(empty.trailing_batches.empty());
}

TEST_CASE("a Lance exec stream failure keeps its phrase", "[stream_failure_decode]") {
  REQUIRE((LanceExecStreamCreateMessage("dataset is unreadable") ==
           "Failed to create Lance exec stream: dataset is unreadable"));
  REQUIRE((LanceExecStreamCreateMessage("") == "Failed to create Lance exec stream: "));
  const std::string phrase = "Failed to create Lance exec stream: bucket not found";
  try {
    ThrowLanceExecStreamCreateFailure("bucket not found");
    FAIL("a failed exec stream has to throw");
  } catch (const duckdb::IOException& error) {
    REQUIRE((std::string(error.what()).find(phrase) != std::string::npos));
  }
}
