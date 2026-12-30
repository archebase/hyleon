#include "catch.hpp"

#include <cstdio>
#include <string>
#include <vector>

#include "duckdb.hpp"

#include "duckdb/hyleon/functions/mcap/mcap_format.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::exporting {}
using namespace duckdb::hyleon::functions::exporting;
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
using namespace ::hyleon::testing;

namespace {

using duckdb::hyleon::functions::mcap::kMcapMagic;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::ReadFile;
using ::hyleon::testing::Rows;
using ::hyleon::testing::ScratchPath;

}

namespace {

void WriteMergedContainer(duckdb::Connection& session, const std::string& path) {
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES "
      "('/ab/imu', 'sensor_msgs/msg/Imu', 'ros2msg', 'Imu', 'cdr', "
      "1000::BIGINT, 900::BIGINT, 1::BIGINT, 'a'::BLOB), "
      "('/ab/imu', 'sensor_msgs/msg/Imu', 'ros2msg', 'Imu', 'cdr', "
      "2000::BIGINT, 1900::BIGINT, 2::BIGINT, 'b'::BLOB), "
      "('/ab/pose/left', 'geometry_msgs/msg/PoseStamped', 'ros2msg', 'Pose', 'cdr', "
      "1500::BIGINT, 1400::BIGINT, 7::BIGINT, 'c'::BLOB)) "
      "t(topic, schema_name, schema_encoding, schema_data, message_encoding, log_time_ns, "
      "publish_time_ns, sequence, data)) TO '" +
      path + "' (FORMAT mcap, PROFILE 'ros2', LIBRARY 'hyleon')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
}

void VerifyMergedContainerFile(const std::string& path) {
  const auto file = ReadFile(path);
  REQUIRE((file.size() > 16));
  REQUIRE((file.compare(0, kMcapMagic.size(), kMcapMagic.data(), kMcapMagic.size()) == 0));
  REQUIRE((file.compare(file.size() - kMcapMagic.size(), kMcapMagic.size(), kMcapMagic.data(),
                        kMcapMagic.size()) == 0));
}

void VerifyMergedTopics(duckdb::Connection& session, const std::string& path) {
  const auto topics = Rows(*session.Query("SELECT topic, message_count FROM mcap_topics('" + path +
                                          "') ORDER BY topic"));
  REQUIRE((topics.size() == 2));
  REQUIRE((topics[0][0] == "/ab/imu"));
  REQUIRE((topics[0][1] == "2"));
  REQUIRE((topics[1][0] == "/ab/pose/left"));
  REQUIRE((topics[1][1] == "1"));
}

void VerifyMergedChannelsAndSchemas(duckdb::Connection& session, const std::string& path) {
  const auto channels = Rows(*session.Query("SELECT topic, message_encoding FROM mcap_channels('" +
                                            path + "') ORDER BY topic"));
  REQUIRE((channels.size() == 2));
  REQUIRE((channels[0][1] == "cdr"));

  const auto schemas =
      Rows(*session.Query("SELECT name FROM mcap_schemas('" + path + "') ORDER BY name"));
  REQUIRE((schemas.size() == 2));
}

void VerifyMergedMessages(duckdb::Connection& session, const std::string& path) {
  const auto messages = Rows(*session.Query(
      "SELECT COUNT(*), MIN(log_time_ns), MAX(log_time_ns), MIN(sequence), MAX(publish_time_ns) "
      "FROM mcap_messages('" +
      path + "')"));
  REQUIRE((messages.size() == 1));
  REQUIRE((messages[0][0] == "3"));
  REQUIRE((messages[0][1] == "1000"));
  REQUIRE((messages[0][2] == "2000"));
  REQUIRE((messages[0][3] == "1"));
  REQUIRE((messages[0][4] == "1900"));
}

}

TEST_CASE("COPY FORMAT mcap merges several topics into one container", "[export_merged_mcap]") {
  const ScratchPath path("/tmp/hyleon_export_merged.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  WriteMergedContainer(session, path);

  VerifyMergedContainerFile(path);
  VerifyMergedTopics(session, path);
  VerifyMergedChannelsAndSchemas(session, path);
  VerifyMergedMessages(session, path);
}

TEST_CASE("a merged mcap export keeps a channel that carries no message", "[export_merged_mcap]") {
  const ScratchPath path("/tmp/hyleon_export_merged_empty_channel.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto copy = session.Query(
      "COPY (SELECT * FROM (VALUES ('/a', 'x', 'ros2msg', 'X', 'cdr', 1::BIGINT, 1::BIGINT, "
      "0::BIGINT, 'p'::BLOB)) t(topic, schema_name, schema_encoding, schema_data, "
      "message_encoding, log_time_ns, publish_time_ns, sequence, data)) TO '" +
      path +
      "' (FORMAT mcap, PROFILE 'ros2', LIBRARY 'hyleon', "
      "CHANNELS 'SELECT * FROM (VALUES (9, ''/b'', 1, ''x'', ''ros2msg'', ''X'', ''cdr'')) "
      "t(channel_id, topic, schema_id, schema_name, schema_encoding, schema_data, "
      "message_encoding)')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }
  const auto channels = Rows(*session.Query("SELECT channel_id, topic FROM mcap_channels('" + path +
                                            "') ORDER BY channel_id"));
  REQUIRE((channels.size() == 2));
  REQUIRE((channels[0][0] == "1"));
  REQUIRE((channels[0][1] == "/a"));
  REQUIRE((channels[1][0] == "9"));
  REQUIRE((channels[1][1] == "/b"));
  const auto counts = Rows(*session.Query("SELECT channel_id, COUNT(*) FROM mcap_messages('" +
                                          path + "') GROUP BY channel_id ORDER BY channel_id"));
  REQUIRE((counts.size() == 1));
  REQUIRE((counts[0][0] == "1"));
  REQUIRE((counts[0][1] == "1"));
}
