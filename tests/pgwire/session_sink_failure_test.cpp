#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "catch.hpp"

#include "duckdb.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::pgwire::BindMessage;
using ::hyleon::pgwire::Buffer;
using ::hyleon::pgwire::ConnectionLost;
using ::hyleon::pgwire::ExecuteMessage;
using ::hyleon::pgwire::MessageSink;
using ::hyleon::pgwire::ParseMessage;
using ::hyleon::pgwire::Session;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::SessionOptionsFor;
using ::hyleon::testing::StartSession;
using ::hyleon::testing::TextOf;

class RefusingSink final : public MessageSink {
public:
  explicit RefusingSink(std::size_t refuse_from_send = 1) : refuse_from_send_(refuse_from_send) {}

  void Send(Buffer& messages) override {
    if (messages.Size() == 0) {
      return;
    }
    sends_++;
    if (sends_ >= refuse_from_send_) {
      thrown_++;
      refused_.push_back(DescribeTypes(messages.Data()));
      throw ConnectionLost("the client stopped accepting bytes");
    }
    delivered_.append(messages.Data());
    messages.Clear();
  }

  void Reset() {
    delivered_.clear();
    refused_.clear();
    sends_ = 0;
    thrown_ = 0;
  }

  [[nodiscard]] const std::vector<std::string>& Refused() const {
    return refused_;
  }

  static std::string DescribeTypes(const std::string& bytes) {
    std::string kinds;
    std::size_t position = 0;
    while (position + 5 <= bytes.size()) {
      const char kind = bytes[position];
      const auto length =
          static_cast<int32_t>(::hyleon::pgwire::ReadBigEndianUInt32(bytes, position + 1));
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > bytes.size()) {
        break;
      }
      kinds.push_back(kind);
      position += 1 + static_cast<std::size_t>(length);
    }
    return kinds;
  }

  [[nodiscard]] std::size_t Sends() const {
    return sends_;
  }

  [[nodiscard]] std::size_t Thrown() const {
    return thrown_;
  }

  [[nodiscard]] std::string Delivered() const {
    return delivered_;
  }

  [[nodiscard]] std::vector<std::string> CommandTags() const {
    std::size_t position = 0;
    std::vector<std::string> tags;
    while (position + 5 <= delivered_.size()) {
      const char kind = delivered_[position];
      const auto length = LengthAt(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > delivered_.size()) {
        break;
      }
      if (kind == 'C') {
        const std::string payload =
            delivered_.substr(position + 5, static_cast<std::size_t>(length) - 4);
        tags.push_back(payload.substr(0, payload.find('\0')));
      }
      position += 1 + static_cast<std::size_t>(length);
    }
    return tags;
  }

  [[nodiscard]] std::string CommandTag() const {
    const std::vector<std::string> tags = CommandTags();
    return tags.empty() ? std::string() : tags.back();
  }

  [[nodiscard]] std::vector<char> MessageTypes() const {
    std::size_t position = 0;
    std::vector<char> kinds;
    while (position + 5 <= delivered_.size()) {
      const char kind = delivered_[position];
      const auto length = LengthAt(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > delivered_.size()) {
        break;
      }
      kinds.push_back(kind);
      position += 1 + static_cast<std::size_t>(length);
    }
    return kinds;
  }

  [[nodiscard]] std::size_t Count(char kind) const {
    std::size_t count = 0;
    std::size_t position = 0;
    while (position + 5 <= delivered_.size()) {
      const char current = delivered_[position];
      const auto length = LengthAt(position + 1);
      if (length < 4 || position + 1 + static_cast<std::size_t>(length) > delivered_.size()) {
        break;
      }
      if (current == kind) {
        count++;
      }
      position += 1 + static_cast<std::size_t>(length);
    }
    return count;
  }

private:
  [[nodiscard]] int32_t LengthAt(std::size_t at) const {
    return static_cast<int32_t>(::hyleon::pgwire::ReadBigEndianUInt32(delivered_, at));
  }

  std::string delivered_;
  std::vector<std::string> refused_;
  std::size_t refuse_from_send_;
  std::size_t sends_ = 0;
  std::size_t thrown_ = 0;
};

struct Fixture {
  duckdb::shared_ptr<duckdb::DuckDB> database = ::hyleon::testing::AttachedDatabase();
  std::unique_ptr<Session> session;
  RecordingSink startup;

  explicit Fixture(const std::string& name) {
    session = StartSession(database, SessionOptionsFor("hyleon"), name, startup);
    REQUIRE((session != nullptr));
  }

  [[nodiscard]] char Status() const {
    return session->StatusByte();
  }
};

}

TEST_CASE("a commit whose reply the sink refuses does not report success",
          "[pgwire_sink_failure]") {
  Fixture fixture("hyleon_sink_failure_commit");
  auto& session = *fixture.session;
  RecordingSink working;
  session.SimpleQuery("CREATE TABLE t AS SELECT * FROM range(3) tbl(i)", working);
  REQUIRE((TextOf(session, "SELECT count(*) FROM t") == "3"));

  session.SimpleQuery("BEGIN", working);
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));
  working.Reset();
  session.SimpleQuery("DELETE FROM t", working);
  REQUIRE((working.CommandTag() == "DELETE 3"));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));

  RefusingSink refused;
  REQUIRE_THROWS_AS(session.SimpleQuery("COMMIT", refused), ConnectionLost);
  REQUIRE((refused.Sends() == 1));
  REQUIRE((refused.Thrown() == 1));
  REQUIRE((refused.Refused() == std::vector<std::string>{"CZ"}));

  RecordingSink rollback;
  session.SimpleQuery("ROLLBACK", rollback);
  REQUIRE((rollback.NoticeSqlState() == "25P01"));
  REQUIRE((rollback.NoticeMessage().find("no transaction in progress") != std::string::npos));
}

TEST_CASE("a copy out whose payload the sink refuses does not report success",
          "[pgwire_sink_failure]") {
  Fixture fixture("hyleon_sink_failure_copy_out");
  auto& session = *fixture.session;
  RecordingSink working;
  session.SimpleQuery("CREATE TABLE big AS SELECT i, repeat('x', 200) AS s FROM range(4000) tbl(i)",
                      working);
  REQUIRE((TextOf(session, "SELECT count(*) FROM big") == "4000"));

  session.SimpleQuery("BEGIN", working);
  RefusingSink refused(2);
  REQUIRE_THROWS_AS(session.SimpleQuery("COPY big TO STDOUT", refused), ConnectionLost);
  REQUIRE((refused.Thrown() == 1));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));
  REQUIRE((refused.CommandTag().empty()));
}

TEST_CASE("an extended protocol reply the sink refuses is fatal", "[pgwire_sink_failure]") {
  Fixture fixture("hyleon_sink_failure_extended");
  auto& session = *fixture.session;
  RecordingSink working;
  ParseMessage parse;
  parse.name = "s1";
  parse.sql = "SELECT 42 AS answer";
  BindMessage bind;
  bind.portal = "p1";
  bind.statement = "s1";
  ExecuteMessage execute;
  execute.portal = "p1";
  session.Parse(parse, working);
  session.Bind(bind, working);
  REQUIRE((working.ErrorSqlState().empty()));

  RecordingSink answered;
  session.Execute(execute, answered);
  REQUIRE((answered.CommandTag().empty()));

  RefusingSink refused;
  REQUIRE_THROWS_AS(session.Sync(refused), ConnectionLost);
  REQUIRE((refused.Thrown() == 1));
  REQUIRE((refused.Delivered().empty()));
  REQUIRE((refused.Refused().size() == 1));
  REQUIRE((refused.Refused() == std::vector<std::string>{"DCZ"}));

  ParseMessage second;
  second.name = "s2";
  second.sql = "SELECT 7 AS answer";
  BindMessage second_bind;
  second_bind.portal = "p2";
  second_bind.statement = "s2";
  ExecuteMessage second_execute;
  second_execute.portal = "p2";
  session.Parse(second, working);
  session.Bind(second_bind, working);
  RefusingSink flushed;
  session.Execute(second_execute, flushed);
  REQUIRE_THROWS_AS(session.Flush(flushed), ConnectionLost);
  REQUIRE((flushed.Thrown() == 1));
  REQUIRE((flushed.Delivered().empty()));
}

TEST_CASE("a COPY from stdin response the sink refuses leaves no COPY host",
          "[pgwire_sink_failure]") {
  Fixture fixture("hyleon_sink_failure_copy_in");
  auto& session = *fixture.session;
  RecordingSink working;
  session.SimpleQuery("CREATE TABLE target(i INTEGER)", working);

  RefusingSink refused;
  REQUIRE_THROWS_AS(session.SimpleQuery("COPY target FROM STDIN", refused), ConnectionLost);
  REQUIRE((refused.Thrown() == 1));
  REQUIRE((session.CopyInPending() == false));
}

TEST_CASE("a statement error reply the sink refuses is fatal", "[pgwire_sink_failure]") {
  Fixture fixture("hyleon_sink_failure_error_reply");
  auto& session = *fixture.session;
  RefusingSink refused;
  REQUIRE_THROWS_AS(session.SimpleQuery("SELECT 1/0", refused), ConnectionLost);
  REQUIRE((refused.Thrown() == 1));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

TEST_CASE("a mid-reply flush the sink refuses is fatal", "[pgwire_sink_failure]") {
  Fixture fixture("hyleon_sink_failure_mid_flush");
  auto& session = *fixture.session;
  RefusingSink refused(2);
  REQUIRE_THROWS_AS(session.SimpleQuery("SELECT i FROM range(20000) tbl(i)", refused),
                    ConnectionLost);
  REQUIRE((refused.Thrown() == 1));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxIdle));
}

TEST_CASE("a fatal reply the sink refuses is fatal", "[pgwire_sink_failure]") {
  Fixture fixture("hyleon_sink_failure_fatal_reply");
  auto& session = *fixture.session;
  RefusingSink refused;
  REQUIRE_THROWS_AS(session.SimpleQuery("USE nope", refused), ConnectionLost);
  REQUIRE((refused.Thrown() == 1));
}

TEST_CASE("a transaction error reply the sink refuses keeps the session in the transaction",
          "[pgwire_sink_failure]") {
  Fixture fixture("hyleon_sink_failure_transaction_error");
  auto& session = *fixture.session;
  RecordingSink working;
  session.SimpleQuery("BEGIN", working);
  RefusingSink refused;
  REQUIRE_THROWS_AS(session.SimpleQuery("SELECT 1/0", refused), ConnectionLost);
  REQUIRE((session.StatusByte() != ::hyleon::pgwire::kTxFailed));
  REQUIRE((session.StatusByte() == ::hyleon::pgwire::kTxInTransaction));
}
