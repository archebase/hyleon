#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb.hpp"
#include "duckdb/hyleon/functions/ai/ai_options.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_options.hpp"
#include "duckdb/hyleon/functions/library/library_path.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_chunk_cache.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_options.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <cstdint>
#include <exception>
#include <functional>
#include <string>
#include <string_view>
#include <vector>
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;
namespace duckdb::hyleon::functions::algorithm {}
using namespace duckdb::hyleon::functions::algorithm;
namespace duckdb::hyleon::functions::library {}
using namespace duckdb::hyleon::functions::library;
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::Execute;
using ::hyleon::testing::PlanFixture;
using ::hyleon::testing::QueryRowsAsText;
using ::hyleon::testing::SqlLiteral;

using duckdb::hyleon::extension::SessionOptionSpec;

std::vector<SessionOptionSpec> AllSessionOptions() {
  std::vector<SessionOptionSpec> options;
  const auto append = [&options](const auto& table) {
    for (const auto& option : table) {
      options.push_back(option);
    }
  };
  append(duckdb::hyleon::functions::ai::AI_OPTIONS());
  append(duckdb::hyleon::functions::algorithm::ALGORITHM_OPTIONS());
  append(duckdb::hyleon::functions::mcap::MCAP_OPTIONS());
  append(duckdb::hyleon::storage::lance::LANCE_OPTIONS());
  append(duckdb::hyleon::storage::lance::sql::HYLEON_METADATA_OPTIONS());
  append(duckdb::hyleon::functions::library::HYLEON_FUNCTION_OPTIONS());
  return options;
}

std::string CurrentSetting(duckdb::Connection& db, std::string_view name) {
  const auto rows =
      QueryRowsAsText(db, "SELECT current_setting(" + SqlLiteral(std::string(name)) + ")");
  INFO("current_setting(" << name << ") returned " << rows.size() << " rows");
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0].find('\n') == std::string::npos));
  return rows[0];
}

void RequireUnbounded(duckdb::Connection& db, std::string_view name) {
  const auto sql = "SET " + std::string(name) + " = NULL";
  INFO("statement: " << sql);
  const auto result = db.Query(sql);
  INFO("error: " << (result->HasError() ? result->GetError() : "none"));
  REQUIRE_FALSE((result->HasError()));
  INFO("reading: " << CurrentSetting(db, name));
  REQUIRE((CurrentSetting(db, name) == "NULL"));
}

void RequireBounded(duckdb::Connection& db, std::string_view name, uint64_t lowest,
                    uint64_t highest, const std::function<int64_t(duckdb::ClientContext&)>& read) {
  for (const auto& out_of_range : {std::to_string(lowest - 1), std::to_string(highest + 1)}) {
    const auto reset = [&] { Execute(db, "RESET " + std::string(name)); };
    const auto sql = "SET " + std::string(name) + " = " + out_of_range;
    INFO("statement: " << sql);
    Execute(db, sql);
    const auto error = [&] {
      try {
        read(*db.context);
      } catch (const std::exception& failure) {
        return std::string(failure.what());
      }
      return std::string();
    }();
    INFO("error: " << error);
    REQUIRE((error.find(std::string(name)) != std::string::npos));
    REQUIRE((error.find("must be between") != std::string::npos));
    REQUIRE((error.find(std::to_string(lowest) + " and " + std::to_string(highest)) !=
             std::string::npos));
    REQUIRE((CurrentSetting(db, name) == out_of_range));
    reset();
  }
}

void RequireSignedOutOfRange(duckdb::Connection& db, std::string_view name, int64_t out_of_range,
                             int64_t lowest, int64_t highest,
                             const std::function<int64_t(duckdb::ClientContext&)>& read) {
  const auto reset = [&] { Execute(db, "RESET " + std::string(name)); };
  const auto rendered = std::to_string(out_of_range);
  const auto sql = "SET " + std::string(name) + " = " + rendered;
  INFO("statement: " << sql);
  Execute(db, sql);
  const auto error = [&] {
    try {
      read(*db.context);
    } catch (const std::exception& failure) {
      return std::string(failure.what());
    }
    return std::string();
  }();
  INFO("error: " << error);
  REQUIRE((error.find(std::string(name)) != std::string::npos));
  REQUIRE((error.find("must be between") != std::string::npos));
  REQUIRE((error.find(std::to_string(lowest) + " and " + std::to_string(highest)) !=
           std::string::npos));
  REQUIRE((CurrentSetting(db, name) == rendered));
  reset();
}

void RequireSignedBounded(duckdb::Connection& db, std::string_view name, int64_t lowest,
                          int64_t highest,
                          const std::function<int64_t(duckdb::ClientContext&)>& read) {
  if (lowest > INT64_MIN) {
    RequireSignedOutOfRange(db, name, lowest - 1, lowest, highest, read);
  }
  if (highest < INT64_MAX) {
    RequireSignedOutOfRange(db, name, highest + 1, lowest, highest, read);
  }
}

int64_t ReadReadahead(duckdb::ClientContext& context, std::string_view name) {
  return duckdb::hyleon::extension::ReadOptionInteger(
      context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(), name);
}

std::string ReadReadaheadError(duckdb::ClientContext& context, std::string_view name) {
  try {
    ReadReadahead(context, name);
  } catch (const duckdb::InvalidInputException& failure) {
    return {failure.what()};
  }
  return {};
}

void RequireReadaheadAccepts(duckdb::Connection& db, std::string_view name, int64_t value) {
  const auto sql = "SET " + std::string(name) + " = " + std::to_string(value);
  INFO("statement: " << sql);
  Execute(db, sql);
  INFO("read back: " << ReadReadahead(*db.context, name));
  REQUIRE((ReadReadahead(*db.context, name) == value));
}

}

TEST_CASE("every session option registers a table default that RESET restores",
          "[session_option]") {
  PlanFixture fixture("session_option_defaults");
  auto& db = fixture.Db();

  const auto options = AllSessionOptions();
  REQUIRE((options.size() == 34));
  for (const auto& option : options) {
    INFO("option: " << option.name);
    Execute(db, "SET " + std::string(option.name) + " = NULL");
    const auto null_reading = CurrentSetting(db, option.name);
    INFO("reading after SET NULL: " << null_reading);
    Execute(db, "RESET " + std::string(option.name));
    const auto reset = CurrentSetting(db, option.name);
    INFO("reading after RESET: " << reset);
    REQUIRE((reset == (option.default_value.IsNull() ? std::string("NULL")
                                                     : option.default_value.ToString())));
  }
}

TEST_CASE("an option read through the table falls back to its default when it is NULL",
          "[session_option]") {
  PlanFixture fixture("session_option_readers");
  auto& db = fixture.Db();
  auto& context = *db.context;

  RequireUnbounded(db, duckdb::hyleon::storage::lance::kLanceOptionDeferredMaterialization);
  REQUIRE((duckdb::hyleon::extension::ReadOptionFlag(
      context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
      duckdb::hyleon::storage::lance::kLanceOptionDeferredMaterialization)));
  Execute(db, "SET lance_deferred_materialization = false");
  REQUIRE_FALSE((duckdb::hyleon::extension::ReadOptionFlag(
      context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
      duckdb::hyleon::storage::lance::kLanceOptionDeferredMaterialization)));

  RequireUnbounded(db, duckdb::hyleon::storage::lance::kLanceStrictUniqueSetting);
  REQUIRE_FALSE((duckdb::hyleon::extension::ReadOptionFlag(
      context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
      duckdb::hyleon::storage::lance::kLanceStrictUniqueSetting)));
  Execute(db, "SET hyleon_strict_unique = true");
  REQUIRE((duckdb::hyleon::extension::ReadOptionFlag(
      context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
      duckdb::hyleon::storage::lance::kLanceStrictUniqueSetting)));

  RequireUnbounded(db, duckdb::hyleon::storage::lance::sql::kHyleonMetadataOptionBackend);
  REQUIRE((duckdb::hyleon::extension::ReadOptionText(
               context, duckdb::hyleon::storage::lance::sql::HYLEON_METADATA_OPTIONS(),
               duckdb::hyleon::storage::lance::sql::kHyleonMetadataOptionBackend) == "duckdb"));
  Execute(db, "SET hyleon_metadata_backend = 'postgres'");
  REQUIRE((duckdb::hyleon::extension::ReadOptionText(
               context, duckdb::hyleon::storage::lance::sql::HYLEON_METADATA_OPTIONS(),
               duckdb::hyleon::storage::lance::sql::kHyleonMetadataOptionBackend) == "postgres"));

  RequireUnbounded(db, duckdb::hyleon::storage::lance::kLanceOptionMaxRowsPerFile);
  REQUIRE((duckdb::hyleon::extension::ReadOptionCount(
               context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
               duckdb::hyleon::storage::lance::kLanceOptionMaxRowsPerFile) == 0));

  REQUIRE((duckdb::hyleon::functions::mcap::GetMcapChunkCacheBytes(context) == 0));

  RequireUnbounded(db, duckdb::hyleon::functions::ai::kAiOptionRetries);
  REQUIRE((duckdb::hyleon::functions::ai::GetAIRetries(context) == 0));
  RequireUnbounded(db, duckdb::hyleon::functions::ai::kAiOptionSecret);
  REQUIRE((duckdb::hyleon::functions::ai::GetAISecret(context) == "openai"));
  RequireUnbounded(db, duckdb::hyleon::functions::ai::kAiOptionModel);
  REQUIRE((duckdb::hyleon::functions::ai::GetAIModel(context).empty()));
  RequireUnbounded(db, duckdb::hyleon::functions::ai::kAiOptionRequestOptions);
  REQUIRE((duckdb::hyleon::functions::ai::GetAIRequestOptions(context).empty()));

  RequireUnbounded(db, duckdb::hyleon::functions::algorithm::kAlgorithmOptionGatewayUrl);
  REQUIRE((duckdb::hyleon::functions::algorithm::GetAlgorithmGatewayUrl(context) ==
           "http://127.0.0.1:8090"));
  RequireUnbounded(db, duckdb::hyleon::functions::algorithm::kAlgorithmOptionBatchRows);
  REQUIRE((duckdb::hyleon::functions::algorithm::GetAlgorithmBatchRows(context) == 512));

  RequireUnbounded(db, duckdb::hyleon::functions::library::kHyleonFunctionOptionDynamicLibraryPath);
  REQUIRE((duckdb::hyleon::functions::library::DynamicLibraryPath(context).empty()));
  RequireUnbounded(db, duckdb::hyleon::functions::library::kHyleonFunctionOptionDefaultCatalog);
  REQUIRE((duckdb::hyleon::extension::ReadOptionText(
               context, duckdb::hyleon::functions::library::HYLEON_FUNCTION_OPTIONS(),
               duckdb::hyleon::functions::library::kHyleonFunctionOptionDefaultCatalog)
               .empty()));
}

TEST_CASE("an option whose value is NULL reads as the default it was registered with",
          "[session_option]") {
  PlanFixture fixture("session_option_null_readers");
  auto& db = fixture.Db();
  auto& context = *db.context;

  Execute(db, "SET ai_secret = 'custom'");
  Execute(db, "SET ai_model = 'custom-model'");
  std::string secret;
  std::string model;
  duckdb::hyleon::functions::ai::ReadAIProviderNames(context, secret, model);
  REQUIRE((secret == "custom"));
  REQUIRE((model == "custom-model"));

  Execute(db, "SET ai_secret = NULL");
  Execute(db, "SET ai_model = NULL");
  secret.clear();
  model.clear();
  duckdb::hyleon::functions::ai::ReadAIProviderNames(context, secret, model);
  REQUIRE((secret == "openai"));
  REQUIRE((model.empty()));

  Execute(db, "SET ai_max_images_per_call = NULL");
  REQUIRE((duckdb::hyleon::functions::ai::GetAIMaxImagesPerCall(context) ==
           duckdb::hyleon::functions::ai::kDefaultAiMaxImagesPerCall));
  Execute(db, "SET ai_http_timeout_s = NULL");
  REQUIRE((duckdb::hyleon::functions::ai::GetAIHTTPTimeoutSeconds(context) ==
           duckdb::hyleon::functions::ai::kDefaultAiHttpTimeoutSeconds));
  Execute(db, "SET ai_max_concurrency = NULL");
  REQUIRE((duckdb::hyleon::functions::ai::GetAIMaxConcurrency(context) ==
           duckdb::hyleon::functions::ai::kDefaultAiMaxConcurrency));
  Execute(db, "SET ai_retry_backoff_ms = NULL");
  REQUIRE((duckdb::hyleon::functions::ai::GetAIRetryBackoffMs(context) ==
           duckdb::hyleon::functions::ai::kDefaultAiRetryBackoffMs));

  Execute(db, "SET algorithm_timeout_ms = NULL");
  REQUIRE((duckdb::hyleon::functions::algorithm::GetAlgorithmTimeoutMs(context) ==
           duckdb::hyleon::functions::algorithm::kDefaultAlgorithmTimeoutMs));
  Execute(db, "SET algorithm_connect_timeout_ms = NULL");
  REQUIRE((duckdb::hyleon::functions::algorithm::GetAlgorithmConnectTimeoutMs(context) ==
           duckdb::hyleon::functions::algorithm::kDefaultAlgorithmConnectTimeoutMs));

  Execute(db, "SET lance_fragment_readahead = NULL");
  REQUIRE((duckdb::hyleon::extension::ReadOptionInteger(
               context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
               duckdb::hyleon::storage::lance::kLanceOptionFragmentReadahead) == 2));
  Execute(db, "SET lance_batch_readahead = NULL");
  REQUIRE((duckdb::hyleon::extension::ReadOptionInteger(
               context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
               duckdb::hyleon::storage::lance::kLanceOptionBatchReadahead) == 8));
}

TEST_CASE("a bounded option outside the bounds of its row is refused by name", "[session_option]") {
  PlanFixture fixture("session_option_bounds");
  auto& db = fixture.Db();

  RequireBounded(db, duckdb::hyleon::functions::ai::kAiOptionMaxImagesPerCall, 1,
                 duckdb::hyleon::functions::ai::kMaxAiMaxImagesPerCall,
                 [](duckdb::ClientContext& context) {
                   return duckdb::hyleon::functions::ai::GetAIMaxImagesPerCall(context);
                 });
  RequireBounded(db, duckdb::hyleon::functions::ai::kAiOptionHttpTimeoutSeconds, 1,
                 duckdb::hyleon::functions::ai::kMaxAiHttpTimeoutSeconds,
                 [](duckdb::ClientContext& context) {
                   return duckdb::hyleon::functions::ai::GetAIHTTPTimeoutSeconds(context);
                 });
  RequireBounded(db, duckdb::hyleon::functions::ai::kAiOptionMaxConcurrency, 0,
                 duckdb::hyleon::functions::ai::kMaxAiMaxConcurrency,
                 [](duckdb::ClientContext& context) {
                   return duckdb::hyleon::functions::ai::GetAIMaxConcurrency(context);
                 });
  RequireBounded(db, duckdb::hyleon::functions::ai::kAiOptionRetries, 0,
                 duckdb::hyleon::functions::ai::kMaxAiRetries, [](duckdb::ClientContext& context) {
                   return duckdb::hyleon::functions::ai::GetAIRetries(context);
                 });
  RequireBounded(db, duckdb::hyleon::functions::ai::kAiOptionRetryBackoffMs, 0,
                 duckdb::hyleon::functions::ai::kMaxAiRetryBackoffMs,
                 [](duckdb::ClientContext& context) {
                   return duckdb::hyleon::functions::ai::GetAIRetryBackoffMs(context);
                 });

  RequireBounded(db, duckdb::hyleon::functions::algorithm::kAlgorithmOptionTimeoutMs, 1,
                 duckdb::hyleon::functions::algorithm::kMaxAlgorithmTimeoutMs,
                 [](duckdb::ClientContext& context) {
                   return duckdb::hyleon::functions::algorithm::GetAlgorithmTimeoutMs(context);
                 });
  RequireBounded(
      db, duckdb::hyleon::functions::algorithm::kAlgorithmOptionConnectTimeoutMs, 1,
      duckdb::hyleon::functions::algorithm::kMaxAlgorithmConnectTimeoutMs,
      [](duckdb::ClientContext& context) {
        return duckdb::hyleon::functions::algorithm::GetAlgorithmConnectTimeoutMs(context);
      });
  RequireBounded(db, duckdb::hyleon::functions::algorithm::kAlgorithmOptionBatchRows, 1,
                 duckdb::hyleon::functions::algorithm::kMaxAlgorithmBatchRows,
                 [](duckdb::ClientContext& context) {
                   return duckdb::hyleon::functions::algorithm::GetAlgorithmBatchRows(context);
                 });

  RequireSignedBounded(db, duckdb::hyleon::storage::lance::kLanceOptionBatchReadahead, -1,
                       duckdb::hyleon::storage::lance::kLanceMaxReadahead,
                       [](duckdb::ClientContext& context) {
                         return duckdb::hyleon::extension::ReadOptionInteger(
                             context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
                             duckdb::hyleon::storage::lance::kLanceOptionBatchReadahead);
                       });
  RequireSignedBounded(db, duckdb::hyleon::storage::lance::kLanceOptionFragmentReadahead, -1,
                       duckdb::hyleon::storage::lance::kLanceMaxReadahead,
                       [](duckdb::ClientContext& context) {
                         return duckdb::hyleon::extension::ReadOptionInteger(
                             context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
                             duckdb::hyleon::storage::lance::kLanceOptionFragmentReadahead);
                       });
  RequireSignedBounded(db, duckdb::hyleon::storage::lance::kLanceOptionSmallFragmentReadahead, -1,
                       duckdb::hyleon::storage::lance::kLanceMaxReadahead,
                       [](duckdb::ClientContext& context) {
                         return duckdb::hyleon::extension::ReadOptionInteger(
                             context, duckdb::hyleon::storage::lance::LANCE_OPTIONS(),
                             duckdb::hyleon::storage::lance::kLanceOptionSmallFragmentReadahead);
                       });

  RequireSignedBounded(
      db, duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionTimeoutSeconds, 1,
      duckdb::hyleon::storage::lance::sql::kHyleonTransactionMaxSeconds,
      [](duckdb::ClientContext& context) {
        return duckdb::hyleon::extension::ReadOptionInteger(
            context, duckdb::hyleon::storage::lance::sql::HYLEON_METADATA_OPTIONS(),
            duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionTimeoutSeconds);
      });
  RequireSignedBounded(
      db, duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionSnapshotRetentionSeconds, 0,
      duckdb::hyleon::storage::lance::sql::kHyleonTransactionMaxSeconds,
      [](duckdb::ClientContext& context) {
        return duckdb::hyleon::extension::ReadOptionInteger(
            context, duckdb::hyleon::storage::lance::sql::HYLEON_METADATA_OPTIONS(),
            duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionSnapshotRetentionSeconds);
      });
  RequireSignedBounded(
      db, duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionGcTaskClaimSeconds, 1,
      duckdb::hyleon::storage::lance::sql::kHyleonTransactionMaxSeconds,
      [](duckdb::ClientContext& context) {
        return duckdb::hyleon::extension::ReadOptionInteger(
            context, duckdb::hyleon::storage::lance::sql::HYLEON_METADATA_OPTIONS(),
            duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionGcTaskClaimSeconds);
      });
}

TEST_CASE("a transaction timing option above the arithmetic bound is refused on read",
          "[session_option]") {
  PlanFixture fixture("session_option_transaction_bounds");
  auto& db = fixture.Db();

  const auto over =
      std::to_string(duckdb::hyleon::storage::lance::sql::kHyleonTransactionMaxSeconds + 1);
  const auto huge = std::string("9223372036854775807");
  const auto rendered_bound =
      std::to_string(duckdb::hyleon::storage::lance::sql::kHyleonTransactionMaxSeconds);
  for (const auto& name :
       {duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionTimeoutSeconds,
        duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionSnapshotRetentionSeconds,
        duckdb::hyleon::storage::lance::sql::kHyleonTransactionOptionGcTaskClaimSeconds}) {
    INFO("option: " << name);
    for (const auto& value : {over, huge}) {
      INFO("value: " << value);
      Execute(db, "SET " + std::string(name) + " = " + value);
      const auto error = [&] {
        try {
          (void)duckdb::hyleon::extension::ReadOptionInteger(
              *db.context, duckdb::hyleon::storage::lance::sql::HYLEON_METADATA_OPTIONS(), name);
        } catch (const std::exception& failure) {
          return std::string(failure.what());
        }
        return std::string();
      }();
      INFO("error: " << error);
      REQUIRE((error.find(std::string(name) + " must be between ") != std::string::npos));
      REQUIRE((error.find(rendered_bound) != std::string::npos));
      Execute(db, "RESET " + std::string(name));
    }
  }
}

TEST_CASE("a readahead setting above the value a scan can index is refused by name",
          "[session_option]") {
  PlanFixture fixture("session_option_readahead_upper");
  auto& db = fixture.Db();

  for (const auto& name : {duckdb::hyleon::storage::lance::kLanceOptionBatchReadahead,
                           duckdb::hyleon::storage::lance::kLanceOptionFragmentReadahead,
                           duckdb::hyleon::storage::lance::kLanceOptionSmallFragmentReadahead}) {
    INFO("option: " << name);
    Execute(db, "SET " + std::string(name) + " = " +
                    std::to_string(duckdb::hyleon::storage::lance::kLanceMaxReadahead + 1));
    const auto error = ReadReadaheadError(*db.context, name);
    INFO("error: " << error);
    REQUIRE((error.find(std::string(name)) != std::string::npos));
    REQUIRE((error.find("must be between -1 and " +
                        std::to_string(duckdb::hyleon::storage::lance::kLanceMaxReadahead)) !=
             std::string::npos));
    Execute(db, "SET " + std::string(name) + " = NULL");
  }
}

TEST_CASE("the readahead settings accept -1 and refuse anything below it", "[session_option]") {
  PlanFixture fixture("session_option_readahead");
  auto& db = fixture.Db();

  for (const auto& name : {duckdb::hyleon::storage::lance::kLanceOptionBatchReadahead,
                           duckdb::hyleon::storage::lance::kLanceOptionFragmentReadahead}) {
    INFO("option: " << name);
    RequireReadaheadAccepts(db, name, -1);
    RequireReadaheadAccepts(db, name, 0);
    RequireReadaheadAccepts(db, name, 16);

    Execute(db, "SET " + std::string(name) + " = -2");
    const auto error = ReadReadaheadError(*db.context, name);
    INFO("error: " << error);
    REQUIRE((error.find(std::string(name)) != std::string::npos));
    REQUIRE((error.find("must be between -1 and") != std::string::npos));
    REQUIRE((error.find("-2") != std::string::npos));

    Execute(db, "SET " + std::string(name) + " = NULL");
    Execute(db, "RESET " + std::string(name));
  }
  RequireBounded(db, duckdb::hyleon::functions::mcap::kMcapOptionChunkCacheBytes, 0,
                 duckdb::hyleon::functions::mcap::ChunkCache::kMaxBytes,
                 [](duckdb::ClientContext& context) {
                   return static_cast<int64_t>(
                       duckdb::hyleon::functions::mcap::GetMcapChunkCacheBytes(context));
                 });
}

TEST_CASE("the small fragment scanner refuses a readahead above the scan bound",
          "[session_option]") {
  PlanFixture fixture("session_option_small_fragment_readahead");
  auto& db = fixture.Db();
  const auto dataset = fixture.Quoted("tiny_events.lance");

  Execute(db, "SET lance_max_rows_per_file = 1");
  Execute(db, "COPY (SELECT i FROM range(1, 301) t(i)) TO " + dataset + " (FORMAT lance)");
  Execute(db, "RESET lance_max_rows_per_file");

  const auto scan_sql = "SELECT i FROM " + dataset + " WHERE i > 100";
  const auto default_plan = ExplainPlan(db, PlanKind::Analyzed, scan_sql);
  RequireField(db, default_plan, "Lance Scan Mode", "dataset");
  RequireField(db, default_plan, "Lance Fragment Readahead", "64");

  const auto bound = std::to_string(duckdb::hyleon::storage::lance::kLanceMaxReadahead);
  for (const auto& out_of_range :
       {std::to_string(duckdb::hyleon::storage::lance::kLanceMaxReadahead + 1),
        std::string("9223372036854775807")}) {
    INFO("value: " << out_of_range);
    Execute(db, "SET lance_small_fragment_readahead = " + out_of_range);
    std::string refusal = duckdb::hyleon::storage::lance::kLanceOptionSmallFragmentReadahead;
    refusal += " must be between -1 and ";
    refusal += bound;
    refusal += ", ";
    refusal += out_of_range;
    refusal += " given";
    ExecuteExpectErrorContaining(db, "EXPLAIN (ANALYZE, FORMAT JSON) " + scan_sql, refusal);
    ExecuteExpectErrorContaining(db, "SELECT sum(i) FROM " + dataset + " WHERE i > 100", refusal);
    Execute(db, "RESET lance_small_fragment_readahead");
  }

  Execute(db, "SET lance_small_fragment_readahead = " + bound);
  RequireField(db, ExplainPlan(db, PlanKind::Analyzed, scan_sql), "Lance Fragment Readahead",
               bound);
  Execute(db, "SET lance_small_fragment_readahead = 8");
  RequireField(db, ExplainPlan(db, PlanKind::Analyzed, scan_sql), "Lance Fragment Readahead", "8");
  Execute(db, "RESET lance_small_fragment_readahead");
}
