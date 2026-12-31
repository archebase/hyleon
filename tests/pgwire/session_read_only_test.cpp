#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"

#include "duckdb.hpp"
#include "duckdb/hyleon_extension.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::testing::CatalogDeployment;
using ::hyleon::testing::Deployment;
using ::hyleon::testing::ExtendedClient;
using ::hyleon::testing::OwnTempDirectoryDeployment;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::Run;
using ::hyleon::testing::SessionOptionsFor;
using ::hyleon::testing::SqlStateOf;
using ::hyleon::testing::TextOf;

int64_t Count(Deployment& deployment, const std::string& sql) {
  duckdb::Connection connection(*deployment.database);
  auto result = connection.Query(sql);
  REQUIRE((result != nullptr));
  REQUIRE((!result->HasError()));
  return result->Collection().GetValue(0, 0).GetValue<int64_t>();
}

int64_t Rows(Deployment& deployment) {
  return Count(deployment, "SELECT count(*) FROM hyleon.main.read_only_probe");
}

std::unique_ptr<::hyleon::pgwire::Session> StartSession(
    Deployment& deployment, std::vector<std::pair<std::string, std::string>> startup_options = {}) {
  auto options = SessionOptionsFor("hyleon", "hyleon");
  options.startup_options = std::move(startup_options);
  RecordingSink sink;
  auto session = ::hyleon::testing::StartSession(deployment.database, std::move(options),
                                                 "hyleon_read_only_test", sink);
  REQUIRE((session != nullptr));
  return session;
}

}

TEST_CASE("a session validates and reports the read-only default it stores", "[pgwire_read_only]") {
  CatalogDeployment deployment;

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;

  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));
  REQUIRE((SqlStateOf(session, "SET default_transaction_read_only = 'maybe'") == "22023"));
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = 'off'").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = true").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = 0").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = 1").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = 't'").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = 'f'").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = 'yes'").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = 'no'").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));
}

TEST_CASE("a read-only default refuses the writes of the statement that follows",
          "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_probe (id INTEGER)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  REQUIRE((SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (1)") == "25006"));
  REQUIRE((SqlStateOf(session, "UPDATE hyleon.main.read_only_probe SET id = 2") == "25006"));
  REQUIRE((SqlStateOf(session, "DELETE FROM hyleon.main.read_only_probe") == "25006"));
  REQUIRE(
      (SqlStateOf(session, "CREATE TABLE hyleon.main.read_only_created (id INTEGER)") == "25006"));
  REQUIRE((SqlStateOf(session, "DROP TABLE hyleon.main.read_only_probe") == "25006"));
  REQUIRE((Rows(deployment) == 0));
  REQUIRE(
      (Count(deployment,
             "SELECT count(*) FROM duckdb_tables() WHERE table_name = 'read_only_created'") == 0));

  RecordingSink failed;
  session.SimpleQuery("INSERT INTO hyleon.main.read_only_probe VALUES (2)", failed);
  REQUIRE((failed.ErrorSqlState() == "25006"));
  REQUIRE((failed.MessageCount('C') == 0));
  REQUIRE((failed.MessageCount('D') == 0));

  REQUIRE(SqlStateOf(session, "RESET default_transaction_read_only").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));
  REQUIRE(SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (7)").empty());
  REQUIRE((Rows(deployment) == 1));
}

TEST_CASE("a read-only session accepts reads, planning and transaction control",
          "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_probe (id INTEGER)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  REQUIRE((TextOf(session, "SELECT 41") == "41"));
  REQUIRE(SqlStateOf(session, "EXPLAIN SELECT 41").empty());
  REQUIRE((SqlStateOf(session, "EXPLAIN INSERT INTO hyleon.main.read_only_probe VALUES (1)") ==
           "25006"));
  REQUIRE(
      (SqlStateOf(session, "EXPLAIN ANALYZE INSERT INTO hyleon.main.read_only_probe VALUES (1)") ==
       "25006"));
  REQUIRE(SqlStateOf(session, "BEGIN").empty());
  REQUIRE(SqlStateOf(session, "COMMIT").empty());
  REQUIRE((Rows(deployment) == 0));
}

TEST_CASE("a read-only transaction keeps the default it started with", "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_probe (id INTEGER)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  REQUIRE(SqlStateOf(session, "BEGIN").empty());
  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = off").empty());
  REQUIRE((SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (1)") == "25006"));
  REQUIRE(SqlStateOf(session, "ROLLBACK").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));
  REQUIRE((SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (2)") == "25006"));
  REQUIRE((Rows(deployment) == 0));
  REQUIRE(SqlStateOf(session, "BEGIN").empty());
  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = off").empty());
  REQUIRE((SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (2)") == "25006"));
  REQUIRE(SqlStateOf(session, "ROLLBACK").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));
  REQUIRE((Rows(deployment) == 0));
  REQUIRE(SqlStateOf(session, "RESET default_transaction_read_only").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));
  REQUIRE(SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (2)").empty());
  REQUIRE((Rows(deployment) == 1));

  REQUIRE(SqlStateOf(session, "BEGIN").empty());
  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  REQUIRE(SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (3)").empty());
  REQUIRE(SqlStateOf(session, "COMMIT").empty());
  REQUIRE((SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (4)") == "25006"));
  REQUIRE((Rows(deployment) == 2));
}

TEST_CASE("a write refused inside a read-only transaction aborts it", "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_probe (id INTEGER)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  REQUIRE(SqlStateOf(session, "BEGIN").empty());
  REQUIRE((SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (1)") == "25006"));
  REQUIRE((SqlStateOf(session, "SELECT 1") == "25P02"));
  REQUIRE(SqlStateOf(session, "ROLLBACK").empty());
  REQUIRE(SqlStateOf(session, "SELECT 1").empty());
  REQUIRE((Rows(deployment) == 0));
}

TEST_CASE("DISCARD ALL clears the read-only default", "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_probe (id INTEGER)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  REQUIRE(SqlStateOf(session, "DISCARD ALL").empty());
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));
  REQUIRE(SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (1)").empty());
  REQUIRE((Rows(deployment) == 1));
}

TEST_CASE("a read-only session refuses COPY from the client and allows COPY to it",
          "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_probe (id INTEGER)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());

  RecordingSink copy_in;
  session.SimpleQuery("COPY hyleon.main.read_only_probe FROM STDIN", copy_in);
  REQUIRE((copy_in.ErrorSqlState() == "25006"));
  REQUIRE((copy_in.MessageCount('G') == 0));
  REQUIRE((Rows(deployment) == 0));

  RecordingSink copy_out;
  session.SimpleQuery("COPY hyleon.main.read_only_probe TO STDOUT", copy_out);
  REQUIRE(copy_out.ErrorSqlState().empty());
  REQUIRE((copy_out.MessageCount('H') == 1));
}

TEST_CASE("a read-only session refuses COPY to a server file and allows COPY to STDOUT",
          "[pgwire_read_only]") {
  OwnTempDirectoryDeployment deployment("hyleon-read-only-copy-file");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_copy_file (id INTEGER)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.read_only_copy_file VALUES (1)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;
  const std::string csv = (deployment.directory / "read_only_copy.csv").string();
  const std::string binary = (deployment.directory / "read_only_copy.bin").string();
  const std::string parquet = (deployment.directory / "read_only_copy.parquet").string();

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  RecordingSink copy_csv;
  session.SimpleQuery("COPY hyleon.main.read_only_copy_file TO '" + csv + "' (FORMAT csv)",
                      copy_csv);
  INFO(copy_csv.ErrorMessage());
  REQUIRE((copy_csv.ErrorSqlState() == "25006"));
  REQUIRE_FALSE(std::filesystem::exists(csv));

  RecordingSink copy_binary;
  session.SimpleQuery("COPY hyleon.main.read_only_copy_file TO '" + binary + "' (FORMAT binary)",
                      copy_binary);
  INFO(copy_binary.ErrorMessage());
  REQUIRE((copy_binary.ErrorSqlState() == "25006"));
  REQUIRE_FALSE(std::filesystem::exists(binary));

  RecordingSink copy_parquet;
  session.SimpleQuery("COPY hyleon.main.read_only_copy_file TO '" + parquet + "' (FORMAT parquet)",
                      copy_parquet);
  INFO(copy_parquet.ErrorMessage());
  REQUIRE((copy_parquet.ErrorSqlState() == "25006"));
  REQUIRE_FALSE(std::filesystem::exists(parquet));

  RecordingSink copy_stdout;
  session.SimpleQuery("COPY hyleon.main.read_only_copy_file TO STDOUT (FORMAT csv)", copy_stdout);
  REQUIRE(copy_stdout.ErrorSqlState().empty());
  REQUIRE((copy_stdout.MessageCount('H') == 1));

  REQUIRE(SqlStateOf(session, "RESET default_transaction_read_only").empty());
  RecordingSink allowed;
  session.SimpleQuery("COPY hyleon.main.read_only_copy_file TO '" + csv + "' (FORMAT csv)",
                      allowed);
  INFO(allowed.ErrorMessage());
  REQUIRE(allowed.ErrorSqlState().empty());
  REQUIRE(std::filesystem::exists(csv));
}

TEST_CASE("a read-only transaction refuses COPY to a server file and its extended portal",
          "[pgwire_read_only]") {
  OwnTempDirectoryDeployment deployment("hyleon-read-only-copy-file-tx");
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_copy_tx (id INTEGER)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.read_only_copy_tx VALUES (1)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;
  const std::string parquet = (deployment.directory / "read_only_copy_tx.parquet").string();
  const std::string csv = (deployment.directory / "read_only_copy_tx.csv").string();

  REQUIRE(SqlStateOf(session, "BEGIN READ ONLY").empty());
  RecordingSink copy_tx;
  session.SimpleQuery("COPY hyleon.main.read_only_copy_tx TO '" + parquet + "' (FORMAT parquet)",
                      copy_tx);
  INFO(copy_tx.ErrorMessage());
  REQUIRE((copy_tx.ErrorSqlState() == "25006"));
  REQUIRE_FALSE(std::filesystem::exists(parquet));
  REQUIRE((SqlStateOf(session, "SELECT 1") == "25P02"));
  REQUIRE(SqlStateOf(session, "ROLLBACK").empty());

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  ExtendedClient client(session);
  REQUIRE(client
              .Parse("read_only_copy_csv",
                     "COPY hyleon.main.read_only_copy_tx TO '" + csv + "' (FORMAT csv)")
              .empty());
  REQUIRE(client.Bind("read_only_copy_csv_portal", "read_only_copy_csv").empty());
  REQUIRE((client.Execute("read_only_copy_csv_portal") == "25006"));
  REQUIRE_FALSE(std::filesystem::exists(csv));

  REQUIRE(client
              .Parse("read_only_copy_parquet",
                     "COPY hyleon.main.read_only_copy_tx TO '" + parquet + "' (FORMAT parquet)")
              .empty());
  REQUIRE(client.Bind("read_only_copy_parquet_portal", "read_only_copy_parquet").empty());
  REQUIRE((client.Execute("read_only_copy_parquet_portal") == "25006"));
  REQUIRE_FALSE(std::filesystem::exists(parquet));
}

TEST_CASE("an extended protocol write is refused when it executes", "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_probe (id INTEGER)"));

  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;

  ExtendedClient client(session);
  REQUIRE(client.Parse("read_only_insert", "INSERT INTO hyleon.main.read_only_probe VALUES (1)")
              .empty());
  REQUIRE(client.Bind("read_only_portal", "read_only_insert").empty());

  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());
  REQUIRE((client.Execute("read_only_portal") == "25006"));
  REQUIRE((Rows(deployment) == 0));

  REQUIRE(client.Parse("read_only_insert_two", "INSERT INTO hyleon.main.read_only_probe VALUES (2)")
              .empty());
  REQUIRE(client.Bind("read_only_portal_two", "read_only_insert_two").empty());
  REQUIRE((client.Execute("read_only_portal_two") == "25006"));
  REQUIRE((Rows(deployment) == 0));

  REQUIRE(SqlStateOf(session, "RESET default_transaction_read_only").empty());
  REQUIRE(
      client.Parse("read_only_insert_three", "INSERT INTO hyleon.main.read_only_probe VALUES (3)")
          .empty());
  REQUIRE(client.Bind("read_only_portal_three", "read_only_insert_three").empty());
  REQUIRE(client.Execute("read_only_portal_three").empty());
  REQUIRE((Rows(deployment) == 1));
}

TEST_CASE("a read-only startup option refuses writes from the first statement",
          "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_probe (id INTEGER)"));

  const auto session_owner = StartSession(deployment, {{"default_transaction_read_only", "on"}});
  auto& session = *session_owner;

  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));
  REQUIRE((SqlStateOf(session, "INSERT INTO hyleon.main.read_only_probe VALUES (1)") == "25006"));
  REQUIRE((Rows(deployment) == 0));
}

TEST_CASE("a read-only session refuses a statement that expands into several",
          "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_import_source (id INTEGER)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.read_only_import_source VALUES (1), (2)"));
  REQUIRE(Run(deployment, "ATTACH ':memory:' AS read_only_import_target"));
  const auto directory = std::filesystem::temp_directory_path() / "hyleon_read_only_import_test";
  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
  REQUIRE(Run(deployment, "EXPORT DATABASE hyleon TO '" + directory.string() + "' (FORMAT csv)"));

  auto options = SessionOptionsFor("hyleon", "read_only_import_target");
  options.startup_options = {{"default_transaction_read_only", "on"}};
  RecordingSink sink;
  const auto session_owner = ::hyleon::testing::StartSession(
      deployment.database, std::move(options), "hyleon_read_only_import_test", sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  REQUIRE((SqlStateOf(session, "IMPORT DATABASE '" + directory.string() + "'") == "25006"));
  REQUIRE((SqlStateOf(session, "PRAGMA import_database('" + directory.string() + "')") == "25006"));
  REQUIRE((SqlStateOf(session, "COPY FROM DATABASE hyleon TO read_only_import_target") == "25006"));
  REQUIRE((SqlStateOf(session, "PRAGMA copy_database('hyleon', 'read_only_import_target')") ==
           "25006"));
  REQUIRE((Count(deployment,
                 "SELECT count(*) FROM duckdb_tables() WHERE table_name = "
                 "'read_only_import_source' AND database_name = 'read_only_import_target'") == 0));
  REQUIRE((SqlStateOf(session, "SELECT 1").empty()));
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("an extended protocol statement that expands into several is refused when read-only",
          "[pgwire_read_only]") {
  CatalogDeployment deployment;
  REQUIRE(Run(deployment, "CREATE TABLE hyleon.main.read_only_import_source (id INTEGER)"));
  REQUIRE(Run(deployment, "INSERT INTO hyleon.main.read_only_import_source VALUES (1), (2)"));
  REQUIRE(Run(deployment, "ATTACH ':memory:' AS read_only_import_target"));
  const auto directory = std::filesystem::temp_directory_path() / "hyleon_read_only_import_test";
  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
  REQUIRE(Run(deployment, "EXPORT DATABASE hyleon TO '" + directory.string() + "' (FORMAT csv)"));

  auto options = SessionOptionsFor("hyleon", "read_only_import_target");
  RecordingSink sink;
  const auto session_owner = ::hyleon::testing::StartSession(
      deployment.database, std::move(options), "hyleon_read_only_extended_import_test", sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;
  ExtendedClient client(session);
  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());

  REQUIRE(client.Parse("read_only_import", "IMPORT DATABASE '" + directory.string() + "'").empty());
  REQUIRE(client.Bind("read_only_import_portal", "read_only_import").empty());
  REQUIRE((client.Execute("read_only_import_portal") == "25006"));
  REQUIRE((Count(deployment,
                 "SELECT count(*) FROM duckdb_tables() WHERE table_name = "
                 "'read_only_import_source' AND database_name = 'read_only_import_target'") == 0));

  REQUIRE(SqlStateOf(session, "RESET default_transaction_read_only").empty());
  REQUIRE(client.Parse("read_only_import_after", "IMPORT DATABASE '" + directory.string() + "'")
              .empty());
  REQUIRE(client.Bind("read_only_import_after_portal", "read_only_import_after").empty());
  REQUIRE((client.Execute("read_only_import_after_portal").empty()));
  REQUIRE(
      (Count(deployment,
             "SELECT count(*) FROM read_only_import_target.main.read_only_import_source") == 2));
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("a read-only session runs a SELECT whose untyped parameter leaves metadata deferred",
          "[pgwire_read_only]") {
  CatalogDeployment deployment;
  const auto session_owner = StartSession(deployment);
  auto& session = *session_owner;
  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());

  RecordingSink parsed;
  ::hyleon::pgwire::ParseMessage parse;
  parse.name = "read_only_untyped_param";
  parse.sql = "SELECT $1 AS n";
  session.Parse(parse, parsed);
  REQUIRE(parsed.ErrorSqlState().empty());

  ::hyleon::pgwire::BindMessage bind;
  bind.statement = parse.name;
  bind.portal = "read_only_untyped_param_portal";
  ::hyleon::pgwire::ParamValue value;
  value.format = ::hyleon::pgwire::kFormatText;
  value.data = "5";
  bind.params.push_back(value);
  RecordingSink bound;
  session.Bind(bind, bound);
  REQUIRE(bound.ErrorSqlState().empty());

  RecordingSink executed;
  ::hyleon::pgwire::ExecuteMessage execute;
  execute.portal = bind.portal;
  session.Execute(execute, executed);
  session.Sync(executed);
  INFO(executed.ErrorSqlState() << " " << executed.ErrorMessage());
  REQUIRE(executed.ErrorSqlState().empty());
  REQUIRE((executed.FirstColumnValues() == std::vector<std::optional<std::string>>{"5"}));
}

TEST_CASE("a read-only session names the refused Hyleon statement by its own verb",
          "[pgwire_read_only]") {
  const CatalogDeployment deployment;
  deployment.database->LoadStaticExtension<duckdb::HyleonExtension>();

  auto options = SessionOptionsFor("hyleon", "hyleon");
  options.grammar_extensions = {"hyleon"};
  RecordingSink start;
  auto session_owner = ::hyleon::testing::StartSession(deployment.database, std::move(options),
                                                       "hyleon_read_only_statement_verb", start);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;
  REQUIRE(SqlStateOf(session, "SET default_transaction_read_only = on").empty());

  const std::array<std::pair<const char*, const char*>, 4> refused = {{
      {"OPTIMIZE TABLE hyleon.main.read_only_probe", "OPTIMIZE"},
      {"VACUUM TABLE hyleon.main.read_only_probe", "VACUUM"},
      {"ANALYZE TABLE hyleon.main.read_only_probe", "ANALYZE"},
      {"ALTER TABLE hyleon.main.read_only_probe ENABLE MEM_WAL", "ALTER"},
  }};
  for (const auto& [sql, verb] : refused) {
    RecordingSink sink;
    session.SimpleQuery(sql, sink);
    INFO(sql << " -> " << sink.ErrorSqlState() << " " << sink.ErrorMessage());
    REQUIRE((sink.ErrorSqlState() == "25006"));
    REQUIRE((sink.ErrorMessage() ==
             std::string("cannot execute ") + verb + " in a read-only transaction"));
  }
}
