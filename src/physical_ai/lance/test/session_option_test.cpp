#include "session_option.hpp"
#include "ai_options.hpp"
#include "algorithm_options.hpp"
#include "duckdb.hpp"
#include "function_library/library_path.hpp"
#include "lance_common.hpp"
#include "lance_metadata_store.hpp"
#include "mcap_chunk_cache.hpp"
#include "mcap_options.hpp"
#include "physical_ai/explain/test/plan_assertions.hpp"
#include "physical_ai/test_support/plan_fixture.hpp"
#include "test_support/test_helpers.hpp"

#include <cstdint>
#include <exception>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using hyleon::testing::Execute;
using hyleon::testing::ExecuteExpectErrorContaining;
using hyleon::testing::ExplainPlan;
using hyleon::testing::PlanFixture;
using hyleon::testing::PlanKind;
using hyleon::testing::QueryRowsAsText;
using hyleon::testing::RequireField;
using hyleon::testing::SqlLiteral;

using duckdb::physical_ai::SessionOptionSpec;

std::vector<SessionOptionSpec> AllSessionOptions() {
  std::vector<SessionOptionSpec> options;
  const auto append = [&options](const auto& table) {
    for (const auto& option : table) {
      options.push_back(option);
    }
  };
  append(duckdb::AI_OPTIONS());
  append(duckdb::physical_ai::ALGORITHM_OPTIONS());
  append(duckdb::physical_ai::MCAP_OPTIONS());
  append(duckdb::LANCE_OPTIONS());
  append(duckdb::HYLEON_METADATA_OPTIONS());
  append(duckdb::function_library::HYLEON_FUNCTION_OPTIONS());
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
  return duckdb::physical_ai::ReadOptionInteger(context, duckdb::LANCE_OPTIONS(), name);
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

  RequireUnbounded(db, duckdb::LANCE_OPTION_DEFERRED_MATERIALIZATION);
  REQUIRE((duckdb::physical_ai::ReadOptionFlag(context, duckdb::LANCE_OPTIONS(),
                                               duckdb::LANCE_OPTION_DEFERRED_MATERIALIZATION)));
  Execute(db, "SET lance_deferred_materialization = false");
  REQUIRE_FALSE((duckdb::physical_ai::ReadOptionFlag(
      context, duckdb::LANCE_OPTIONS(), duckdb::LANCE_OPTION_DEFERRED_MATERIALIZATION)));

  RequireUnbounded(db, duckdb::LANCE_STRICT_UNIQUE_SETTING);
  REQUIRE_FALSE((duckdb::physical_ai::ReadOptionFlag(context, duckdb::LANCE_OPTIONS(),
                                                     duckdb::LANCE_STRICT_UNIQUE_SETTING)));
  Execute(db, "SET hyleon_strict_unique = true");
  REQUIRE((duckdb::physical_ai::ReadOptionFlag(context, duckdb::LANCE_OPTIONS(),
                                               duckdb::LANCE_STRICT_UNIQUE_SETTING)));

  RequireUnbounded(db, duckdb::HYLEON_METADATA_OPTION_BACKEND);
  REQUIRE(
      (duckdb::physical_ai::ReadOptionText(context, duckdb::HYLEON_METADATA_OPTIONS(),
                                           duckdb::HYLEON_METADATA_OPTION_BACKEND) == "duckdb"));
  Execute(db, "SET hyleon_metadata_backend = 'postgres'");
  REQUIRE(
      (duckdb::physical_ai::ReadOptionText(context, duckdb::HYLEON_METADATA_OPTIONS(),
                                           duckdb::HYLEON_METADATA_OPTION_BACKEND) == "postgres"));

  RequireUnbounded(db, duckdb::LANCE_OPTION_MAX_ROWS_PER_FILE);
  REQUIRE((duckdb::physical_ai::ReadOptionCount(context, duckdb::LANCE_OPTIONS(),
                                                duckdb::LANCE_OPTION_MAX_ROWS_PER_FILE) == 0));

  REQUIRE((duckdb::physical_ai::GetMcapChunkCacheBytes(context) == 0));

  RequireUnbounded(db, duckdb::AI_OPTION_RETRIES);
  REQUIRE((duckdb::GetAIRetries(context) == 0));
  RequireUnbounded(db, duckdb::AI_OPTION_SECRET);
  REQUIRE((duckdb::GetAISecret(context) == "openai"));
  RequireUnbounded(db, duckdb::AI_OPTION_MODEL);
  REQUIRE((duckdb::GetAIModel(context).empty()));
  RequireUnbounded(db, duckdb::AI_OPTION_REQUEST_OPTIONS);
  REQUIRE((duckdb::GetAIRequestOptions(context).empty()));

  RequireUnbounded(db, duckdb::physical_ai::ALGORITHM_OPTION_GATEWAY_URL);
  REQUIRE((duckdb::physical_ai::GetAlgorithmGatewayUrl(context) == "http://127.0.0.1:8090"));
  RequireUnbounded(db, duckdb::physical_ai::ALGORITHM_OPTION_BATCH_ROWS);
  REQUIRE((duckdb::physical_ai::GetAlgorithmBatchRows(context) == 512));

  RequireUnbounded(db, duckdb::function_library::HYLEON_FUNCTION_OPTION_DYNAMIC_LIBRARY_PATH);
  REQUIRE((duckdb::function_library::DynamicLibraryPath(context).empty()));
  RequireUnbounded(db, duckdb::function_library::HYLEON_FUNCTION_OPTION_DEFAULT_CATALOG);
  REQUIRE((duckdb::physical_ai::ReadOptionText(
               context, duckdb::function_library::HYLEON_FUNCTION_OPTIONS(),
               duckdb::function_library::HYLEON_FUNCTION_OPTION_DEFAULT_CATALOG)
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
  duckdb::ReadAIProviderNames(context, secret, model);
  REQUIRE((secret == "custom"));
  REQUIRE((model == "custom-model"));

  Execute(db, "SET ai_secret = NULL");
  Execute(db, "SET ai_model = NULL");
  secret.clear();
  model.clear();
  duckdb::ReadAIProviderNames(context, secret, model);
  REQUIRE((secret == "openai"));
  REQUIRE((model.empty()));

  Execute(db, "SET ai_max_images_per_call = NULL");
  REQUIRE((duckdb::GetAIMaxImagesPerCall(context) == duckdb::DEFAULT_AI_MAX_IMAGES_PER_CALL));
  Execute(db, "SET ai_http_timeout_s = NULL");
  REQUIRE((duckdb::GetAIHTTPTimeoutSeconds(context) == duckdb::DEFAULT_AI_HTTP_TIMEOUT_SECONDS));
  Execute(db, "SET ai_max_concurrency = NULL");
  REQUIRE((duckdb::GetAIMaxConcurrency(context) == duckdb::DEFAULT_AI_MAX_CONCURRENCY));
  Execute(db, "SET ai_retry_backoff_ms = NULL");
  REQUIRE((duckdb::GetAIRetryBackoffMs(context) == duckdb::DEFAULT_AI_RETRY_BACKOFF_MS));

  Execute(db, "SET algorithm_timeout_ms = NULL");
  REQUIRE((duckdb::physical_ai::GetAlgorithmTimeoutMs(context) ==
           duckdb::physical_ai::DEFAULT_ALGORITHM_TIMEOUT_MS));
  Execute(db, "SET algorithm_connect_timeout_ms = NULL");
  REQUIRE((duckdb::physical_ai::GetAlgorithmConnectTimeoutMs(context) ==
           duckdb::physical_ai::DEFAULT_ALGORITHM_CONNECT_TIMEOUT_MS));

  Execute(db, "SET lance_fragment_readahead = NULL");
  REQUIRE((duckdb::physical_ai::ReadOptionInteger(context, duckdb::LANCE_OPTIONS(),
                                                  duckdb::LANCE_OPTION_FRAGMENT_READAHEAD) == 2));
  Execute(db, "SET lance_batch_readahead = NULL");
  REQUIRE((duckdb::physical_ai::ReadOptionInteger(context, duckdb::LANCE_OPTIONS(),
                                                  duckdb::LANCE_OPTION_BATCH_READAHEAD) == 8));
}

TEST_CASE("a bounded option outside the bounds of its row is refused by name", "[session_option]") {
  PlanFixture fixture("session_option_bounds");
  auto& db = fixture.Db();

  RequireBounded(
      db, duckdb::AI_OPTION_MAX_IMAGES_PER_CALL, 1, duckdb::MAX_AI_MAX_IMAGES_PER_CALL,
      [](duckdb::ClientContext& context) { return duckdb::GetAIMaxImagesPerCall(context); });
  RequireBounded(
      db, duckdb::AI_OPTION_HTTP_TIMEOUT_SECONDS, 1, duckdb::MAX_AI_HTTP_TIMEOUT_SECONDS,
      [](duckdb::ClientContext& context) { return duckdb::GetAIHTTPTimeoutSeconds(context); });
  RequireBounded(
      db, duckdb::AI_OPTION_MAX_CONCURRENCY, 0, duckdb::MAX_AI_MAX_CONCURRENCY,
      [](duckdb::ClientContext& context) { return duckdb::GetAIMaxConcurrency(context); });
  RequireBounded(db, duckdb::AI_OPTION_RETRIES, 0, duckdb::MAX_AI_RETRIES,
                 [](duckdb::ClientContext& context) { return duckdb::GetAIRetries(context); });
  RequireBounded(
      db, duckdb::AI_OPTION_RETRY_BACKOFF_MS, 0, duckdb::MAX_AI_RETRY_BACKOFF_MS,
      [](duckdb::ClientContext& context) { return duckdb::GetAIRetryBackoffMs(context); });

  RequireBounded(db, duckdb::physical_ai::ALGORITHM_OPTION_TIMEOUT_MS, 1,
                 duckdb::physical_ai::MAX_ALGORITHM_TIMEOUT_MS, [](duckdb::ClientContext& context) {
                   return duckdb::physical_ai::GetAlgorithmTimeoutMs(context);
                 });
  RequireBounded(db, duckdb::physical_ai::ALGORITHM_OPTION_CONNECT_TIMEOUT_MS, 1,
                 duckdb::physical_ai::MAX_ALGORITHM_CONNECT_TIMEOUT_MS,
                 [](duckdb::ClientContext& context) {
                   return duckdb::physical_ai::GetAlgorithmConnectTimeoutMs(context);
                 });
  RequireBounded(db, duckdb::physical_ai::ALGORITHM_OPTION_BATCH_ROWS, 1,
                 duckdb::physical_ai::MAX_ALGORITHM_BATCH_ROWS, [](duckdb::ClientContext& context) {
                   return duckdb::physical_ai::GetAlgorithmBatchRows(context);
                 });

  RequireSignedBounded(db, duckdb::LANCE_OPTION_BATCH_READAHEAD, -1, duckdb::LANCE_MAX_READAHEAD,
                       [](duckdb::ClientContext& context) {
                         return duckdb::physical_ai::ReadOptionInteger(
                             context, duckdb::LANCE_OPTIONS(),
                             duckdb::LANCE_OPTION_BATCH_READAHEAD);
                       });
  RequireSignedBounded(db, duckdb::LANCE_OPTION_FRAGMENT_READAHEAD, -1, duckdb::LANCE_MAX_READAHEAD,
                       [](duckdb::ClientContext& context) {
                         return duckdb::physical_ai::ReadOptionInteger(
                             context, duckdb::LANCE_OPTIONS(),
                             duckdb::LANCE_OPTION_FRAGMENT_READAHEAD);
                       });
  RequireSignedBounded(db, duckdb::LANCE_OPTION_SMALL_FRAGMENT_READAHEAD, -1,
                       duckdb::LANCE_MAX_READAHEAD, [](duckdb::ClientContext& context) {
                         return duckdb::physical_ai::ReadOptionInteger(
                             context, duckdb::LANCE_OPTIONS(),
                             duckdb::LANCE_OPTION_SMALL_FRAGMENT_READAHEAD);
                       });

  RequireSignedBounded(db, duckdb::HYLEON_TRANSACTION_OPTION_TIMEOUT_SECONDS, 1,
                       duckdb::HYLEON_TRANSACTION_MAX_SECONDS, [](duckdb::ClientContext& context) {
                         return duckdb::physical_ai::ReadOptionInteger(
                             context, duckdb::HYLEON_METADATA_OPTIONS(),
                             duckdb::HYLEON_TRANSACTION_OPTION_TIMEOUT_SECONDS);
                       });
  RequireSignedBounded(db, duckdb::HYLEON_TRANSACTION_OPTION_SNAPSHOT_RETENTION_SECONDS, 0,
                       duckdb::HYLEON_TRANSACTION_MAX_SECONDS, [](duckdb::ClientContext& context) {
                         return duckdb::physical_ai::ReadOptionInteger(
                             context, duckdb::HYLEON_METADATA_OPTIONS(),
                             duckdb::HYLEON_TRANSACTION_OPTION_SNAPSHOT_RETENTION_SECONDS);
                       });
  RequireSignedBounded(db, duckdb::HYLEON_TRANSACTION_OPTION_GC_TASK_CLAIM_SECONDS, 1,
                       duckdb::HYLEON_TRANSACTION_MAX_SECONDS, [](duckdb::ClientContext& context) {
                         return duckdb::physical_ai::ReadOptionInteger(
                             context, duckdb::HYLEON_METADATA_OPTIONS(),
                             duckdb::HYLEON_TRANSACTION_OPTION_GC_TASK_CLAIM_SECONDS);
                       });
}

TEST_CASE("a transaction timing option above the arithmetic bound is refused on read",
          "[session_option]") {
  PlanFixture fixture("session_option_transaction_bounds");
  auto& db = fixture.Db();

  const auto over = std::to_string(duckdb::HYLEON_TRANSACTION_MAX_SECONDS + 1);
  const auto huge = std::string("9223372036854775807");
  const auto rendered_bound = std::to_string(duckdb::HYLEON_TRANSACTION_MAX_SECONDS);
  for (const auto& name : {duckdb::HYLEON_TRANSACTION_OPTION_TIMEOUT_SECONDS,
                           duckdb::HYLEON_TRANSACTION_OPTION_SNAPSHOT_RETENTION_SECONDS,
                           duckdb::HYLEON_TRANSACTION_OPTION_GC_TASK_CLAIM_SECONDS}) {
    INFO("option: " << name);
    for (const auto& value : {over, huge}) {
      INFO("value: " << value);
      Execute(db, "SET " + std::string(name) + " = " + value);
      const auto error = [&] {
        try {
          (void)duckdb::physical_ai::ReadOptionInteger(*db.context,
                                                       duckdb::HYLEON_METADATA_OPTIONS(), name);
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

  for (const auto& name :
       {duckdb::LANCE_OPTION_BATCH_READAHEAD, duckdb::LANCE_OPTION_FRAGMENT_READAHEAD,
        duckdb::LANCE_OPTION_SMALL_FRAGMENT_READAHEAD}) {
    INFO("option: " << name);
    Execute(db,
            "SET " + std::string(name) + " = " + std::to_string(duckdb::LANCE_MAX_READAHEAD + 1));
    const auto error = ReadReadaheadError(*db.context, name);
    INFO("error: " << error);
    REQUIRE((error.find(std::string(name)) != std::string::npos));
    REQUIRE((error.find("must be between -1 and " + std::to_string(duckdb::LANCE_MAX_READAHEAD)) !=
             std::string::npos));
    Execute(db, "SET " + std::string(name) + " = NULL");
  }
}

TEST_CASE("the readahead settings accept -1 and refuse anything below it", "[session_option]") {
  PlanFixture fixture("session_option_readahead");
  auto& db = fixture.Db();

  for (const auto& name :
       {duckdb::LANCE_OPTION_BATCH_READAHEAD, duckdb::LANCE_OPTION_FRAGMENT_READAHEAD}) {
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
  RequireBounded(
      db, duckdb::physical_ai::MCAP_OPTION_CHUNK_CACHE_BYTES, 0,
      duckdb::physical_ai::ChunkCache::kMaxBytes, [](duckdb::ClientContext& context) {
        return static_cast<int64_t>(duckdb::physical_ai::GetMcapChunkCacheBytes(context));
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

  const auto bound = std::to_string(duckdb::LANCE_MAX_READAHEAD);
  for (const auto& out_of_range :
       {std::to_string(duckdb::LANCE_MAX_READAHEAD + 1), std::string("9223372036854775807")}) {
    INFO("value: " << out_of_range);
    Execute(db, "SET lance_small_fragment_readahead = " + out_of_range);
    std::string refusal = duckdb::LANCE_OPTION_SMALL_FRAGMENT_READAHEAD;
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
