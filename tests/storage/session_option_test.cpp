#include "hyleon/extension/session_option.hpp"
#include "duckdb.hpp"
#include "hyleon/sql/functions/ai_options.hpp"
#include "hyleon/sql/functions/algorithm_options.hpp"
#include "hyleon/sql/functions/library_path.hpp"
#include "hyleon/sql/functions/mcap_chunk_cache.hpp"
#include "hyleon/sql/functions/mcap_options.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <cstdint>
#include <exception>
#include <functional>
#include <string>
#include <string_view>
#include <vector>
namespace hyleon::storage {}
using namespace hyleon::storage;
namespace hyleon::extension {}
using namespace hyleon::extension;
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::sql {}
using namespace hyleon::sql;
using namespace hyleon::storage;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::Execute;
using ::hyleon::testing::PlanFixture;
using ::hyleon::testing::QueryRowsAsText;
using ::hyleon::testing::SqlLiteral;

using hyleon::extension::SessionOptionSpec;

std::vector<SessionOptionSpec> AllSessionOptions() {
  std::vector<SessionOptionSpec> options;
  const auto append = [&options](const auto& table) {
    for (const auto& option : table) {
      options.push_back(option);
    }
  };
  append(hyleon::sql::AI_OPTIONS());
  append(hyleon::sql::ALGORITHM_OPTIONS());
  append(hyleon::sql::MCAP_OPTIONS());
  append(hyleon::storage::LANCE_OPTIONS());
  append(hyleon::storage::HYLEON_METADATA_OPTIONS());
  append(hyleon::sql::HYLEON_FUNCTION_OPTIONS());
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
  return hyleon::extension::ReadOptionInteger(
      context, hyleon::storage::LANCE_OPTIONS(), name);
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

  RequireUnbounded(db, hyleon::storage::kLanceOptionDeferredMaterialization);
  REQUIRE((hyleon::extension::ReadOptionFlag(
      context, hyleon::storage::LANCE_OPTIONS(),
      hyleon::storage::kLanceOptionDeferredMaterialization)));
  Execute(db, "SET lance_deferred_materialization = false");
  REQUIRE_FALSE((hyleon::extension::ReadOptionFlag(
      context, hyleon::storage::LANCE_OPTIONS(),
      hyleon::storage::kLanceOptionDeferredMaterialization)));

  RequireUnbounded(db, hyleon::storage::kLanceStrictUniqueSetting);
  REQUIRE_FALSE((hyleon::extension::ReadOptionFlag(
      context, hyleon::storage::LANCE_OPTIONS(),
      hyleon::storage::kLanceStrictUniqueSetting)));
  Execute(db, "SET hyleon_strict_unique = true");
  REQUIRE((hyleon::extension::ReadOptionFlag(
      context, hyleon::storage::LANCE_OPTIONS(),
      hyleon::storage::kLanceStrictUniqueSetting)));

  RequireUnbounded(db, hyleon::storage::kHyleonMetadataOptionBackend);
  REQUIRE((hyleon::extension::ReadOptionText(
               context, hyleon::storage::HYLEON_METADATA_OPTIONS(),
               hyleon::storage::kHyleonMetadataOptionBackend) == "duckdb"));
  Execute(db, "SET hyleon_metadata_backend = 'postgres'");
  REQUIRE((hyleon::extension::ReadOptionText(
               context, hyleon::storage::HYLEON_METADATA_OPTIONS(),
               hyleon::storage::kHyleonMetadataOptionBackend) == "postgres"));

  RequireUnbounded(db, hyleon::storage::kLanceOptionMaxRowsPerFile);
  REQUIRE((hyleon::extension::ReadOptionCount(
               context, hyleon::storage::LANCE_OPTIONS(),
               hyleon::storage::kLanceOptionMaxRowsPerFile) == 0));

  REQUIRE((hyleon::sql::GetMcapChunkCacheBytes(context) == 0));

  RequireUnbounded(db, hyleon::sql::kAiOptionRetries);
  REQUIRE((hyleon::sql::GetAIRetries(context) == 0));
  RequireUnbounded(db, hyleon::sql::kAiOptionSecret);
  REQUIRE((hyleon::sql::GetAISecret(context) == "openai"));
  RequireUnbounded(db, hyleon::sql::kAiOptionModel);
  REQUIRE((hyleon::sql::GetAIModel(context).empty()));
  RequireUnbounded(db, hyleon::sql::kAiOptionRequestOptions);
  REQUIRE((hyleon::sql::GetAIRequestOptions(context).empty()));

  RequireUnbounded(db, hyleon::sql::kAlgorithmOptionGatewayUrl);
  REQUIRE((hyleon::sql::GetAlgorithmGatewayUrl(context) ==
           "http://127.0.0.1:8090"));
  RequireUnbounded(db, hyleon::sql::kAlgorithmOptionBatchRows);
  REQUIRE((hyleon::sql::GetAlgorithmBatchRows(context) == 512));

  RequireUnbounded(db, hyleon::sql::kHyleonFunctionOptionDynamicLibraryPath);
  REQUIRE((hyleon::sql::DynamicLibraryPath(context).empty()));
  RequireUnbounded(db, hyleon::sql::kHyleonFunctionOptionDefaultCatalog);
  REQUIRE((hyleon::extension::ReadOptionText(
               context, hyleon::sql::HYLEON_FUNCTION_OPTIONS(),
               hyleon::sql::kHyleonFunctionOptionDefaultCatalog)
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
  hyleon::sql::ReadAIProviderNames(context, secret, model);
  REQUIRE((secret == "custom"));
  REQUIRE((model == "custom-model"));

  Execute(db, "SET ai_secret = NULL");
  Execute(db, "SET ai_model = NULL");
  secret.clear();
  model.clear();
  hyleon::sql::ReadAIProviderNames(context, secret, model);
  REQUIRE((secret == "openai"));
  REQUIRE((model.empty()));

  Execute(db, "SET ai_max_images_per_call = NULL");
  REQUIRE((hyleon::sql::GetAIMaxImagesPerCall(context) ==
           hyleon::sql::kDefaultAiMaxImagesPerCall));
  Execute(db, "SET ai_http_timeout_s = NULL");
  REQUIRE((hyleon::sql::GetAIHTTPTimeoutSeconds(context) ==
           hyleon::sql::kDefaultAiHttpTimeoutSeconds));
  Execute(db, "SET ai_max_concurrency = NULL");
  REQUIRE((hyleon::sql::GetAIMaxConcurrency(context) ==
           hyleon::sql::kDefaultAiMaxConcurrency));
  Execute(db, "SET ai_retry_backoff_ms = NULL");
  REQUIRE((hyleon::sql::GetAIRetryBackoffMs(context) ==
           hyleon::sql::kDefaultAiRetryBackoffMs));

  Execute(db, "SET algorithm_timeout_ms = NULL");
  REQUIRE((hyleon::sql::GetAlgorithmTimeoutMs(context) ==
           hyleon::sql::kDefaultAlgorithmTimeoutMs));
  Execute(db, "SET algorithm_connect_timeout_ms = NULL");
  REQUIRE((hyleon::sql::GetAlgorithmConnectTimeoutMs(context) ==
           hyleon::sql::kDefaultAlgorithmConnectTimeoutMs));

  Execute(db, "SET lance_fragment_readahead = NULL");
  REQUIRE((hyleon::extension::ReadOptionInteger(
               context, hyleon::storage::LANCE_OPTIONS(),
               hyleon::storage::kLanceOptionFragmentReadahead) == 2));
  Execute(db, "SET lance_batch_readahead = NULL");
  REQUIRE((hyleon::extension::ReadOptionInteger(
               context, hyleon::storage::LANCE_OPTIONS(),
               hyleon::storage::kLanceOptionBatchReadahead) == 8));
}

TEST_CASE("a bounded option outside the bounds of its row is refused by name", "[session_option]") {
  PlanFixture fixture("session_option_bounds");
  auto& db = fixture.Db();

  RequireBounded(db, hyleon::sql::kAiOptionMaxImagesPerCall, 1,
                 hyleon::sql::kMaxAiMaxImagesPerCall,
                 [](duckdb::ClientContext& context) {
                   return hyleon::sql::GetAIMaxImagesPerCall(context);
                 });
  RequireBounded(db, hyleon::sql::kAiOptionHttpTimeoutSeconds, 1,
                 hyleon::sql::kMaxAiHttpTimeoutSeconds,
                 [](duckdb::ClientContext& context) {
                   return hyleon::sql::GetAIHTTPTimeoutSeconds(context);
                 });
  RequireBounded(db, hyleon::sql::kAiOptionMaxConcurrency, 0,
                 hyleon::sql::kMaxAiMaxConcurrency,
                 [](duckdb::ClientContext& context) {
                   return hyleon::sql::GetAIMaxConcurrency(context);
                 });
  RequireBounded(db, hyleon::sql::kAiOptionRetries, 0,
                 hyleon::sql::kMaxAiRetries, [](duckdb::ClientContext& context) {
                   return hyleon::sql::GetAIRetries(context);
                 });
  RequireBounded(db, hyleon::sql::kAiOptionRetryBackoffMs, 0,
                 hyleon::sql::kMaxAiRetryBackoffMs,
                 [](duckdb::ClientContext& context) {
                   return hyleon::sql::GetAIRetryBackoffMs(context);
                 });

  RequireBounded(db, hyleon::sql::kAlgorithmOptionTimeoutMs, 1,
                 hyleon::sql::kMaxAlgorithmTimeoutMs,
                 [](duckdb::ClientContext& context) {
                   return hyleon::sql::GetAlgorithmTimeoutMs(context);
                 });
  RequireBounded(
      db, hyleon::sql::kAlgorithmOptionConnectTimeoutMs, 1,
      hyleon::sql::kMaxAlgorithmConnectTimeoutMs,
      [](duckdb::ClientContext& context) {
        return hyleon::sql::GetAlgorithmConnectTimeoutMs(context);
      });
  RequireBounded(db, hyleon::sql::kAlgorithmOptionBatchRows, 1,
                 hyleon::sql::kMaxAlgorithmBatchRows,
                 [](duckdb::ClientContext& context) {
                   return hyleon::sql::GetAlgorithmBatchRows(context);
                 });

  RequireSignedBounded(db, hyleon::storage::kLanceOptionBatchReadahead, -1,
                       hyleon::storage::kLanceMaxReadahead,
                       [](duckdb::ClientContext& context) {
                         return hyleon::extension::ReadOptionInteger(
                             context, hyleon::storage::LANCE_OPTIONS(),
                             hyleon::storage::kLanceOptionBatchReadahead);
                       });
  RequireSignedBounded(db, hyleon::storage::kLanceOptionFragmentReadahead, -1,
                       hyleon::storage::kLanceMaxReadahead,
                       [](duckdb::ClientContext& context) {
                         return hyleon::extension::ReadOptionInteger(
                             context, hyleon::storage::LANCE_OPTIONS(),
                             hyleon::storage::kLanceOptionFragmentReadahead);
                       });
  RequireSignedBounded(db, hyleon::storage::kLanceOptionSmallFragmentReadahead, -1,
                       hyleon::storage::kLanceMaxReadahead,
                       [](duckdb::ClientContext& context) {
                         return hyleon::extension::ReadOptionInteger(
                             context, hyleon::storage::LANCE_OPTIONS(),
                             hyleon::storage::kLanceOptionSmallFragmentReadahead);
                       });

  RequireSignedBounded(
      db, hyleon::storage::kHyleonTransactionOptionTimeoutSeconds, 1,
      hyleon::storage::kHyleonTransactionMaxSeconds,
      [](duckdb::ClientContext& context) {
        return hyleon::extension::ReadOptionInteger(
            context, hyleon::storage::HYLEON_METADATA_OPTIONS(),
            hyleon::storage::kHyleonTransactionOptionTimeoutSeconds);
      });
  RequireSignedBounded(
      db, hyleon::storage::kHyleonTransactionOptionSnapshotRetentionSeconds, 0,
      hyleon::storage::kHyleonTransactionMaxSeconds,
      [](duckdb::ClientContext& context) {
        return hyleon::extension::ReadOptionInteger(
            context, hyleon::storage::HYLEON_METADATA_OPTIONS(),
            hyleon::storage::kHyleonTransactionOptionSnapshotRetentionSeconds);
      });
  RequireSignedBounded(
      db, hyleon::storage::kHyleonTransactionOptionGcTaskClaimSeconds, 1,
      hyleon::storage::kHyleonTransactionMaxSeconds,
      [](duckdb::ClientContext& context) {
        return hyleon::extension::ReadOptionInteger(
            context, hyleon::storage::HYLEON_METADATA_OPTIONS(),
            hyleon::storage::kHyleonTransactionOptionGcTaskClaimSeconds);
      });
}

TEST_CASE("a transaction timing option above the arithmetic bound is refused on read",
          "[session_option]") {
  PlanFixture fixture("session_option_transaction_bounds");
  auto& db = fixture.Db();

  const auto over =
      std::to_string(hyleon::storage::kHyleonTransactionMaxSeconds + 1);
  const auto huge = std::string("9223372036854775807");
  const auto rendered_bound =
      std::to_string(hyleon::storage::kHyleonTransactionMaxSeconds);
  for (const auto& name :
       {hyleon::storage::kHyleonTransactionOptionTimeoutSeconds,
        hyleon::storage::kHyleonTransactionOptionSnapshotRetentionSeconds,
        hyleon::storage::kHyleonTransactionOptionGcTaskClaimSeconds}) {
    INFO("option: " << name);
    for (const auto& value : {over, huge}) {
      INFO("value: " << value);
      Execute(db, "SET " + std::string(name) + " = " + value);
      const auto error = [&] {
        try {
          (void)hyleon::extension::ReadOptionInteger(
              *db.context, hyleon::storage::HYLEON_METADATA_OPTIONS(), name);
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

  for (const auto& name : {hyleon::storage::kLanceOptionBatchReadahead,
                           hyleon::storage::kLanceOptionFragmentReadahead,
                           hyleon::storage::kLanceOptionSmallFragmentReadahead}) {
    INFO("option: " << name);
    Execute(db, "SET " + std::string(name) + " = " +
                    std::to_string(hyleon::storage::kLanceMaxReadahead + 1));
    const auto error = ReadReadaheadError(*db.context, name);
    INFO("error: " << error);
    REQUIRE((error.find(std::string(name)) != std::string::npos));
    REQUIRE((error.find("must be between -1 and " +
                        std::to_string(hyleon::storage::kLanceMaxReadahead)) !=
             std::string::npos));
    Execute(db, "SET " + std::string(name) + " = NULL");
  }
}

TEST_CASE("the readahead settings accept -1 and refuse anything below it", "[session_option]") {
  PlanFixture fixture("session_option_readahead");
  auto& db = fixture.Db();

  for (const auto& name : {hyleon::storage::kLanceOptionBatchReadahead,
                           hyleon::storage::kLanceOptionFragmentReadahead}) {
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
  RequireBounded(db, hyleon::sql::kMcapOptionChunkCacheBytes, 0,
                 hyleon::sql::ChunkCache::kMaxBytes,
                 [](duckdb::ClientContext& context) {
                   return static_cast<int64_t>(
                       hyleon::sql::GetMcapChunkCacheBytes(context));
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

  const auto bound = std::to_string(hyleon::storage::kLanceMaxReadahead);
  for (const auto& out_of_range :
       {std::to_string(hyleon::storage::kLanceMaxReadahead + 1),
        std::string("9223372036854775807")}) {
    INFO("value: " << out_of_range);
    Execute(db, "SET lance_small_fragment_readahead = " + out_of_range);
    std::string refusal = hyleon::storage::kLanceOptionSmallFragmentReadahead;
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
