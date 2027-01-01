#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

#include "catch.hpp"

#include "duckdb.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/pgwire/statement_text.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using duckdb::StatementType;
using ::hyleon::pgwire::NextTransactionState;
using ::hyleon::pgwire::TransactionState;
using ::hyleon::testing::DiscardingSink;
using ::hyleon::testing::TextOf;

void Check(const char* name, TransactionState current, StatementType type, const char* sql,
           bool succeeded, TransactionState expected) {
  INFO(std::string(name) + ": " + sql);
  CHECK((NextTransactionState(current, type, ::hyleon::pgwire::StatementText(sql), succeeded) ==
         expected));
}

void VerifySetLocalCommit(::hyleon::pgwire::Session& session,
                          ::hyleon::testing::RecordingSink& sink) {
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL TIME ZONE 'Asia/Shanghai'", sink);
  REQUIRE((TextOf(session, "SHOW timezone") == "Asia/Shanghai"));
  session.SimpleQuery("SET LOCAL extra_float_digits = 3", sink);
  session.SimpleQuery("SET LOCAL extra_float_digits = 2", sink);
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "2"));
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE((TextOf(session, "SHOW timezone") == "UTC"));
  REQUIRE((TextOf(session, "SELECT current_setting('TimeZone')") == "UTC"));
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "1"));
  REQUIRE((sink.MessageCount('S') == 1));
}

void VerifySetLocalRollback(::hyleon::pgwire::Session& session,
                            ::hyleon::testing::RecordingSink& sink) {
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL TIME ZONE 'Europe/Paris'", sink);
  REQUIRE((TextOf(session, "SHOW timezone") == "Europe/Paris"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SHOW timezone") == "UTC"));
  REQUIRE((TextOf(session, "SELECT current_setting('TimeZone')") == "UTC"));
  REQUIRE((sink.MessageCount('S') == 1));
}

void VerifySetLocalOutsideTransaction(::hyleon::pgwire::Session& session,
                                      ::hyleon::testing::RecordingSink& sink) {
  sink.Reset();
  session.SimpleQuery("SET LOCAL TIME ZONE 'Asia/Shanghai'", sink);
  REQUIRE((sink.NoticeCount() == 1));
  REQUIRE((sink.CommandTag() == "SET"));
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SHOW timezone") == "UTC"));
  REQUIRE((TextOf(session, "SELECT current_setting('TimeZone')") == "UTC"));
}

duckdb::shared_ptr<duckdb::DuckDB> TransactionDatabase() {
  return ::hyleon::testing::AttachedDatabase();
}

std::unique_ptr<::hyleon::pgwire::Session> StartTransactionSession(
    const duckdb::shared_ptr<duckdb::DuckDB>& database, ::hyleon::testing::RecordingSink& sink,
    const std::string& timezone = "UTC") {
  ::hyleon::pgwire::SessionOptions options;
  options.catalog = "hyleon";
  options.user = "hyleon";
  options.timezone = timezone;
  auto session = std::make_unique<::hyleon::pgwire::Session>(database, std::move(options));
  if (!session->Start("hyleon_transaction_test", sink)) {
    return nullptr;
  }
  return session;
}

}

TEST_CASE("the transaction status a statement leaves behind", "[pgwire_transaction]") {
  Check("begin", TransactionState::Idle, StatementType::TRANSACTION_STATEMENT, "BEGIN", true,
        TransactionState::InTransaction);
  Check("savepoint", TransactionState::InTransaction, StatementType::TRANSACTION_STATEMENT,
        "SAVEPOINT s1", true, TransactionState::InTransaction);
  Check("rollback to savepoint", TransactionState::Failed, StatementType::TRANSACTION_STATEMENT,
        "ROLLBACK TO SAVEPOINT s1", true, TransactionState::InTransaction);
  Check("release savepoint", TransactionState::InTransaction, StatementType::TRANSACTION_STATEMENT,
        "RELEASE SAVEPOINT s1", true, TransactionState::InTransaction);
  Check("commit and chain", TransactionState::InTransaction, StatementType::TRANSACTION_STATEMENT,
        "COMMIT AND CHAIN", true, TransactionState::InTransaction);
  Check("rollback and chain", TransactionState::InTransaction, StatementType::TRANSACTION_STATEMENT,
        "ROLLBACK AND CHAIN", true, TransactionState::InTransaction);
  Check("failure in a transaction", TransactionState::InTransaction,
        StatementType::SELECT_STATEMENT, "SELECT 1/0", false, TransactionState::Failed);
  Check("rollback", TransactionState::InTransaction, StatementType::TRANSACTION_STATEMENT,
        "ROLLBACK", true, TransactionState::Idle);
  Check("rollback from failed", TransactionState::Failed, StatementType::TRANSACTION_STATEMENT,
        "ROLLBACK", true, TransactionState::Idle);
  Check("commit", TransactionState::InTransaction, StatementType::TRANSACTION_STATEMENT, "COMMIT",
        true, TransactionState::Idle);
  Check("end", TransactionState::InTransaction, StatementType::TRANSACTION_STATEMENT, "END", true,
        TransactionState::Idle);
  Check("abort", TransactionState::InTransaction, StatementType::TRANSACTION_STATEMENT, "ABORT",
        true, TransactionState::Idle);
  Check("failure outside a transaction", TransactionState::Idle, StatementType::SELECT_STATEMENT,
        "SELECT 1/0", false, TransactionState::Idle);
}

TEST_CASE("the transaction status DISCARD ALL inside a transaction leaves behind",
          "[pgwire_transaction]") {
  auto database = ::hyleon::testing::AttachedDatabase();
  DiscardingSink sink;
  auto session_owner = ::hyleon::testing::StartSession(
      database, ::hyleon::testing::SessionOptionsFor("hyleon"), "hyleon_transaction_test", sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  session.SimpleQuery("BEGIN", sink);
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));
  session.SimpleQuery("DISCARD ALL", sink);
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));
  session.SimpleQuery("SELECT 1", sink);
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxFailed));
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
  session.SimpleQuery("DISCARD ALL", sink);
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

TEST_CASE("the scope of SET LOCAL ends with the transaction", "[pgwire_transaction]") {
  auto database = ::hyleon::testing::AttachedDatabase();
  ::hyleon::pgwire::SessionOptions options;
  options.catalog = "hyleon";
  options.user = "hyleon";
  options.timezone = "UTC";
  ::hyleon::pgwire::Session session(database, std::move(options));
  ::hyleon::testing::RecordingSink sink;
  REQUIRE(session.Start("hyleon_transaction_test", sink));

  VerifySetLocalCommit(session, sink);
  VerifySetLocalRollback(session, sink);
  VerifySetLocalOutsideTransaction(session, sink);
}

TEST_CASE("the scope of SET ends with the transaction", "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET TimeZone = 'Asia/Shanghai'", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Asia/Shanghai"));
  REQUIRE((TextOf(session, "SELECT current_setting('TimeZone')") == "Asia/Shanghai"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
  REQUIRE((TextOf(session, "SELECT current_setting('TimeZone')") == "UTC"));
  REQUIRE((sink.MessageCount('S') == 1));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET TimeZone = 'Europe/Paris'", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  REQUIRE((TextOf(session, "SELECT current_setting('TimeZone')") == "Europe/Paris"));
  REQUIRE((sink.MessageCount('S') == 0));
}

TEST_CASE("the scope of RESET ends with the transaction", "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  session.SimpleQuery("SET extra_float_digits = 3", sink);
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "3"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET extra_float_digits", sink);
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "1"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SHOW extra_float_digits") == "3"));
  REQUIRE((sink.MessageCount('S') == 0));

  session.SimpleQuery("SET application_name = 'hyleon_transaction_set'", sink);
  REQUIRE((TextOf(session, "SHOW application_name") == "hyleon_transaction_set"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET ALL", sink);
  REQUIRE((TextOf(session, "SHOW application_name") == "hyleon_transaction_test"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SHOW application_name") == "hyleon_transaction_set"));
  REQUIRE((sink.MessageCount('S') == 1));
}

TEST_CASE("the read-only default a transaction sets rolls back with the transaction",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET default_transaction_read_only = on", sink);
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));

  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET default_transaction_read_only = on", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));

  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL default_transaction_read_only = off", sink);
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "off"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SHOW default_transaction_read_only") == "on"));
}

TEST_CASE("the scope of SET followed by SET LOCAL ends with the transaction",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET TimeZone = 'Asia/Shanghai'", sink);
  session.SimpleQuery("SET LOCAL TimeZone = 'Europe/Paris'", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Asia/Shanghai"));
  REQUIRE((sink.MessageCount('S') == 1));

  session.SimpleQuery("SET TimeZone = 'UTC'", sink);
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET TimeZone = 'Asia/Shanghai'", sink);
  session.SimpleQuery("SET LOCAL TimeZone = 'Europe/Paris'", sink);
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
  REQUIRE((sink.MessageCount('S') == 1));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL TimeZone = 'Asia/Shanghai'", sink);
  session.SimpleQuery("SET TimeZone = 'Europe/Paris'", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  REQUIRE((sink.MessageCount('S') == 0));
}

TEST_CASE("a timezone restore the engine refused leaves the session on the engine value",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink, "");
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL TimeZone = 'Europe/Paris'", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  sink.Reset();
  const std::ostringstream engine_log;
  std::streambuf* const stderr_buffer = std::cerr.rdbuf(engine_log.rdbuf());
  session.SimpleQuery("ROLLBACK", sink);
  std::cerr.rdbuf(stderr_buffer);
  REQUIRE((engine_log.str().find("could not restore") != std::string::npos));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  REQUIRE((TextOf(session, "SELECT current_setting('TimeZone')") == "Europe/Paris"));
  REQUIRE((sink.MessageCount('S') == 0));
}

TEST_CASE("the scope of an extended protocol SET ends with the transaction",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;
  ::hyleon::testing::ExtendedClient client(session);

  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  REQUIRE((client.Parse("tx_set_tz", "SET TimeZone = 'Asia/Shanghai'").empty()));
  REQUIRE((client.Bind("tx_set_tz_portal", "tx_set_tz").empty()));
  REQUIRE((client.Execute("tx_set_tz_portal").empty()));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Asia/Shanghai"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "UTC"));
  REQUIRE((sink.MessageCount('S') == 1));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  REQUIRE((client.Parse("tx_set_tz_keep", "SET TimeZone = 'Europe/Paris'").empty()));
  REQUIRE((client.Bind("tx_set_tz_keep_portal", "tx_set_tz_keep").empty()));
  REQUIRE((client.Execute("tx_set_tz_keep_portal").empty()));
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  REQUIRE((sink.MessageCount('S') == 0));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  REQUIRE((client.Parse("tx_set_tz_local", "SET LOCAL TimeZone = 'Asia/Shanghai'").empty()));
  REQUIRE((client.Bind("tx_set_tz_local_portal", "tx_set_tz_local").empty()));
  REQUIRE((client.Execute("tx_set_tz_local_portal").empty()));
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Asia/Shanghai"));
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE((TextOf(session, "SHOW TimeZone") == "Europe/Paris"));
  REQUIRE((sink.MessageCount('S') == 1));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  REQUIRE((client.Parse("tx_set_buffer", "SET max_streaming_buffer_size = '1MB'").empty()));
  REQUIRE((client.Bind("tx_set_buffer_portal", "tx_set_buffer").empty()));
  REQUIRE((client.Execute("tx_set_buffer_portal").empty()));
  REQUIRE((TextOf(session, "SELECT current_setting('max_streaming_buffer_size')") == "976.5 KiB"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('max_streaming_buffer_size')") == "10.0 MiB"));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  REQUIRE((client.Parse("tx_set_null_order_local", "SET LOCAL default_null_order = 'NULLS_FIRST'")
               .empty()));
  REQUIRE((client.Bind("tx_set_null_order_local_portal", "tx_set_null_order_local").empty()));
  REQUIRE((client.Execute("tx_set_null_order_local_portal").empty()));
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_FIRST"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
}

TEST_CASE("a transaction rolls back the engine session settings it sets", "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "f"));
  REQUIRE((TextOf(session, "SELECT current_setting('max_streaming_buffer_size')") == "10.0 MiB"));
  REQUIRE((TextOf(session, "SELECT current_setting('enable_profiling')").empty()));
  REQUIRE((TextOf(session, "SELECT current_setting('operator_memory_limit')").empty()));
  REQUIRE((TextOf(session, "SELECT current_setting('tracked_metrics')") == "{*}"));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET enable_progress_bar = true", sink);
  session.SimpleQuery("SET max_streaming_buffer_size = '1MB'", sink);
  session.SimpleQuery("SET enable_profiling = 'json'", sink);
  session.SimpleQuery("SET operator_memory_limit = '32MB'", sink);
  session.SimpleQuery("SET tracked_metrics = ['query.*']", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "t"));
  REQUIRE((TextOf(session, "SELECT current_setting('max_streaming_buffer_size')") == "976.5 KiB"));
  REQUIRE((TextOf(session, "SELECT current_setting('enable_profiling')") == "json"));
  REQUIRE((TextOf(session, "SELECT current_setting('operator_memory_limit')") == "30.5 MiB"));
  REQUIRE((TextOf(session, "SELECT current_setting('tracked_metrics')") == "{query.*}"));

  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "f"));
  REQUIRE((TextOf(session, "SELECT current_setting('max_streaming_buffer_size')") == "10.0 MiB"));
  REQUIRE((TextOf(session, "SELECT current_setting('enable_profiling')").empty()));
  REQUIRE((TextOf(session, "SELECT current_setting('operator_memory_limit')").empty()));
  REQUIRE((TextOf(session, "SELECT current_setting('tracked_metrics')") == "{*}"));
}

TEST_CASE("a SET LOCAL engine setting keeps its transaction scope", "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL enable_progress_bar = true", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "t"));
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "f"));
}

TEST_CASE("a SET LOCAL global setting stays in the transaction and the session",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;
  ::hyleon::testing::RecordingSink peer_sink;
  auto peer_owner = StartTransactionSession(database, peer_sink);
  REQUIRE((peer_owner != nullptr));
  auto& peer = *peer_owner;

  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
  REQUIRE((TextOf(peer, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL default_null_order = 'NULLS_FIRST'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_FIRST"));
  REQUIRE((TextOf(peer, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
  REQUIRE((TextOf(peer, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL default_null_order = 'NULLS_FIRST'", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
  REQUIRE((TextOf(peer, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
}

TEST_CASE("a SET LOCAL global setting restores the session value it overrode",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  session.SimpleQuery("SET SESSION default_null_order = 'NULLS_FIRST'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_FIRST"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL default_null_order = 'NULLS_LAST'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_FIRST"));
}

TEST_CASE("a SET LOCAL global setting without a session layer is refused", "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  const std::string before = TextOf(session, "SELECT current_setting('threads')");
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL threads = 2", sink);
  REQUIRE_FALSE(sink.ErrorSqlState().empty());
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('threads')") == before));
}

TEST_CASE("a RESET of a global setting inside a transaction rolls back with the transaction",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "f"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET enable_progress_bar", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "f"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "f"));

  session.SimpleQuery("SET enable_progress_bar = true", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "t"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET enable_progress_bar", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "f"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "t"));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET enable_progress_bar", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('enable_progress_bar')") == "f"));
}

TEST_CASE("a SET SESSION of a global setting rolls back with the transaction",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));

  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));
  session.SimpleQuery("RESET SESSION default_order", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));
}

TEST_CASE("a RESET SESSION of a global setting inside a transaction restores its session layer",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  session.SimpleQuery("SET SESSION default_null_order = 'NULLS_FIRST'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_FIRST"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET SESSION default_null_order", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_FIRST"));
  session.SimpleQuery("RESET SESSION default_null_order", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
}

TEST_CASE("a RESET of a global setting clears a session layer override", "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));
  sink.Reset();
  session.SimpleQuery("RESET default_order", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((sink.CommandTag() == "RESET"));
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));
}

TEST_CASE("a RESET of a global setting inside a transaction restores its session layer",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET default_order", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));
  session.SimpleQuery("RESET SESSION default_order", sink);

  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET default_order", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));
}
TEST_CASE("a committed session-layer setting survives SET LOCAL in the same transaction",
          "[pgwire_transaction]") {
  auto database = TransactionDatabase();
  ::hyleon::testing::RecordingSink sink;
  auto session_owner = StartTransactionSession(database, sink);
  REQUIRE((session_owner != nullptr));
  auto& session = *session_owner;

  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  session.SimpleQuery("SET LOCAL default_order = 'ASC'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASC"));
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));

  session.SimpleQuery("RESET SESSION default_order", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL default_order = 'ASC'", sink);
  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));

  session.SimpleQuery("RESET SESSION default_order", sink);
  session.SimpleQuery("SET SESSION default_null_order = 'NULLS_FIRST'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_FIRST"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET SESSION default_null_order = 'NULLS_LAST'", sink);
  session.SimpleQuery("SET LOCAL default_null_order = 'NULLS_FIRST'", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_null_order')") == "NULLS_LAST"));
  session.SimpleQuery("RESET SESSION default_null_order", sink);

  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("RESET default_order", sink);
  session.SimpleQuery("SET LOCAL default_order = 'ASC'", sink);
  sink.Reset();
  session.SimpleQuery("COMMIT", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "ASCENDING"));

  session.SimpleQuery("SET SESSION default_order = 'DESC'", sink);
  sink.Reset();
  session.SimpleQuery("BEGIN", sink);
  session.SimpleQuery("SET LOCAL default_order = 'ASC'", sink);
  session.SimpleQuery("RESET default_order", sink);
  sink.Reset();
  session.SimpleQuery("ROLLBACK", sink);
  REQUIRE(sink.ErrorSqlState().empty());
  REQUIRE((TextOf(session, "SELECT current_setting('default_order')") == "DESC"));
  session.SimpleQuery("RESET SESSION default_order", sink);
}
