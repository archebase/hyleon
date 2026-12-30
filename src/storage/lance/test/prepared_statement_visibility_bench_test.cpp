#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "duckdb/main/connection.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/testing/test_config.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "lance_test_support.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <ratio>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::pgwire;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::pgwire::BindMessage;
using ::hyleon::pgwire::Buffer;
using ::hyleon::pgwire::ExecuteMessage;
using ::hyleon::pgwire::MessageSink;
using ::hyleon::pgwire::ParseMessage;
using ::hyleon::pgwire::Session;
using ::hyleon::pgwire::SessionOptions;

class Sink final : public MessageSink {
public:
  void Send(Buffer& messages) override {
    messages.Clear();
  }
};

using ::hyleon::testing::ExecuteSql;
using ::hyleon::testing::SqlLiteral;

double MillisSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
      .count();
}

std::unique_ptr<Session> StartSession(const duckdb::shared_ptr<duckdb::DuckDB>& database,
                                      const std::string& catalog, Sink& sink) {
  SessionOptions options;
  options.catalog = catalog;
  options.user = "hyleon";
  options.timezone = "UTC";
  auto session = std::make_unique<Session>(database, options);
  REQUIRE((session->Start("prepared_visibility_bench", sink)));
  return session;
}

struct BenchFixture {
  BenchFixture() {
    directory = std::filesystem::temp_directory_path() / "hyleon_prepared_visibility_bench";
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory, error);
    database = duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr, &config);
    database->LoadStaticExtension<duckdb::HyleonExtension>();
    connection = std::make_unique<duckdb::Connection>(*database);
    ExecuteSql(*connection, "SET active_grammar_extensions = ['hyleon']");
    ExecuteSql(*connection, "SET hyleon_metadata_backend = 'duckdb'");
    ExecuteSql(*connection, "SET hyleon_metadata_path = " +
                                SqlLiteral((directory / "metadata.duckdb").string()));
    ExecuteSql(*connection,
               "CREATE DATABASE bench_db LOCATION " + SqlLiteral((directory / "lake").string()));
    ExecuteSql(*connection,
               "CREATE TABLE bench_db.public.t AS SELECT range::BIGINT AS id, range::DOUBLE AS v"
               " FROM range(200000)");
    const auto dataset = SqlLiteral((directory / "search.lance").string());
    ExecuteSql(
        *connection,
        "COPY (SELECT range::BIGINT AS id, [range::DOUBLE / 200000.0, 0.0, 0.0, 0.0]::FLOAT[4]"
        " AS vec, 'puppy ' || range::VARCHAR AS text FROM range(20000)) TO " +
            dataset + " (FORMAT lance, mode 'overwrite')");
    search_dataset = dataset;
  }

  duckdb::shared_ptr<duckdb::DuckDB> database;
  std::filesystem::path directory;
  duckdb::DBConfig config;
  std::unique_ptr<duckdb::Connection> connection;
  std::string search_dataset;
};

struct ExtendedRunner {
  ExtendedRunner(Session& session, std::string statement, std::string portal_p)
      : session_(&session), statement_(std::move(statement)), portal_prefix_(std::move(portal_p)) {}

  void Prepare() const {
    Sink sink;
    ParseMessage message;
    message.name = "s";
    message.sql = statement_;
    session_->Parse(message, sink);
  }

  void Run(int iterations) const {
    for (int i = 0; i < iterations; i++) {
      Sink sink;
      BindMessage bind;
      bind.portal = portal_prefix_ + std::to_string(i);
      bind.statement = "s";
      session_->Bind(bind, sink);
      ExecuteMessage execute;
      execute.portal = bind.portal;
      session_->Execute(execute, sink);
      session_->Sync(sink);
    }
  }

  Session* session_;
  std::string statement_;
  std::string portal_prefix_;
};

}

TEST_CASE("prepared statement visibility benchmark", "[session_prepared_visibility_bench]") {
  if (!::hyleon::testing::TestConfigBool("prepared_statement_visibility_benchmark", "enabled")
           .value_or(false)) {
    WARN(
        "set prepared_statement_visibility_benchmark.enabled = true in test-config.toml to run "
        "the prepared statement benchmark");
    return;
  }
  BenchFixture const fixture;
  const std::string scan = "SELECT id FROM bench_db.public.t WHERE id > 199990 ORDER BY id";
  const std::string count = "SELECT count(*) FROM bench_db.public.t";
  const std::string search = "SELECT id FROM lance_vector_search(" + fixture.search_dataset +
                             ", 'vec', [0.5, 0.0, 0.0, 0.0]::FLOAT[4], k = 10, use_index = false)"
                             " ORDER BY id";

  Sink sink;
  auto session = StartSession(fixture.database, "bench_db", sink);

  const std::vector<std::pair<std::string, std::string>> statements = {
      {"scan", scan}, {"count", count}, {"search", search}};
  constexpr int kIterations = 200;

  for (const auto& [label, sql] : statements) {
    const auto adhoc_start = std::chrono::steady_clock::now();
    for (int i = 0; i < kIterations; i++) {
      session->SimpleQuery(sql, sink);
    }
    const double adhoc_ms = MillisSince(adhoc_start);

    ExtendedRunner const extended(*session, sql, "ep_");
    extended.Prepare();
    const auto ext_start = std::chrono::steady_clock::now();
    extended.Run(kIterations);
    const double extended_ms = MillisSince(ext_start);

    const std::string prepared_name = "p_" + label;
    std::string prepare_sql = "PREPARE ";
    prepare_sql += prepared_name;
    prepare_sql += " AS ";
    prepare_sql += sql;
    session->SimpleQuery(prepare_sql, sink);
    const auto sql_start = std::chrono::steady_clock::now();
    std::string execute_sql = "EXECUTE ";
    execute_sql += prepared_name;
    for (int i = 0; i < kIterations; i++) {
      session->SimpleQuery(execute_sql, sink);
    }
    const double sql_ms = MillisSince(sql_start);

    REQUIRE((fprintf(stderr, "[BENCH] %s adhoc_total_ms=%.3f per_query_us=%.1f\n", label.c_str(),
                     adhoc_ms, adhoc_ms * 1000.0 / kIterations) >= 0));
    REQUIRE((fprintf(stderr, "[BENCH] %s extended_total_ms=%.3f per_execute_us=%.1f\n",
                     label.c_str(), extended_ms, extended_ms * 1000.0 / kIterations) >= 0));
    REQUIRE((fprintf(stderr, "[BENCH] %s sql_prepare_total_ms=%.3f per_execute_us=%.1f\n",
                     label.c_str(), sql_ms, sql_ms * 1000.0 / kIterations) >= 0));
  }
}
