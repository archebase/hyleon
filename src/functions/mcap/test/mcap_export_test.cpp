#include "catch.hpp"

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"

#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::EngineFileSystemFixture;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::ImageMessage;
using ::hyleon::testing::SchemaMessage;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::SqlLiteral;

void WriteContainerWithAnEmptyChannel(const std::string& path, duckdb::FileSystem& fs) {
  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "ros2", .library = "hyleon"}, false);
  writer.DeclareSchema(4, "sensor_msgs/msg/Image", "ros2msg", "uint32 height\nuint32 width\n");
  writer.DeclareChannel(2, "/cam_0/image_raw", 4, "cdr", {{"frame_id", "cam_0"}});
  writer.DeclareChannel(9, "/cam_2/depth", 4, "cdr", {});
  auto message = ImageMessage({.log_time_ns = 1000000000LL,
                               .data = "frame",
                               .publish_time_ns = 900000000,
                               .sequence = 7,
                               .sequence_set = true});
  message.channel_metadata = {{"frame_id", "cam_0"}};
  writer.Write(message);
  writer.Finish();
}

void WriteContainerWithTwoSchemaIds(const std::string& path, duckdb::FileSystem& fs) {
  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "ros2", .library = "hyleon"}, false);
  writer.DeclareSchema(20, "sensor_msgs/msg/Imu", "ros2msg", "Imu");
  writer.DeclareSchema(21, "geometry_msgs/msg/PoseStamped", "ros2msg", "PoseStamped");
  writer.DeclareChannel(30, "/imu", 20, "cdr", {});
  writer.DeclareChannel(31, "/pose", 21, "cdr", {});
  for (const auto& topic : std::vector<std::string>{"/imu", "/pose"}) {
    writer.Write(SchemaMessage(
        {.name = topic == "/imu" ? "sensor_msgs/msg/Imu" : "geometry_msgs/msg/PoseStamped",
         .data = topic == "/imu" ? "Imu" : "PoseStamped"},
        {topic, topic == "/imu" ? 1000 : 2000, topic}));
  }
  writer.Finish();
}

std::string ExportQuery(const std::string& source, const std::string& exported) {
  const std::string channels =
      "SELECT c.channel_id, c.topic, c.schema_id, s.name AS schema_name, "
      "s.encoding AS schema_encoding, s.data AS schema_data, c.message_encoding, "
      "c.metadata AS metadata FROM mcap_channels(" +
      SqlLiteral(source) + ") c JOIN mcap_schemas(" + SqlLiteral(source) + ") s USING (schema_id)";
  return "COPY (SELECT m.topic, m.data, m.log_time_ns, m.publish_time_ns, m.sequence, "
         "s.name AS schema_name, s.encoding AS schema_encoding, s.data AS schema_data, "
         "c.message_encoding, c.metadata AS channel_metadata "
         "FROM mcap_messages(" +
         SqlLiteral(source) + ") m JOIN mcap_channels(" + SqlLiteral(source) +
         ") c ON c.channel_id = m.channel_id JOIN mcap_schemas(" + SqlLiteral(source) +
         ") s ON s.schema_id = c.schema_id) TO " + SqlLiteral(exported) +
         " (FORMAT mcap, PROFILE 'ros2', LIBRARY 'hyleon', CHANNELS " + SqlLiteral(channels) + ")";
}

}

TEST_CASE("an export declares a channel that carries no message", "[mcap_export]") {
  const ScratchPath source("/tmp/hyleon_mcap_export_empty_channel.mcap");
  const ScratchPath exported("/tmp/hyleon_mcap_export_empty_channel_out.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);
  WriteContainerWithAnEmptyChannel(source, fs);

  auto copy = session.Query(ExportQuery(source, exported));
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto source_channels = Rows(*session.Query("SELECT channel_id, topic FROM mcap_channels(" +
                                                   SqlLiteral(source) + ") ORDER BY channel_id"));
  REQUIRE((source_channels.size() == 2));

  const auto exported_channels =
      Rows(*session.Query("SELECT channel_id, topic FROM mcap_channels(" + SqlLiteral(exported) +
                          ") ORDER BY channel_id"));
  REQUIRE((exported_channels.size() == 2));
  REQUIRE((exported_channels[0][0] == "2"));
  REQUIRE((exported_channels[0][1] == "/cam_0/image_raw"));
  REQUIRE((exported_channels[1][0] == "9"));
  REQUIRE((exported_channels[1][1] == "/cam_2/depth"));

  const auto empty_messages = Rows(*session.Query("SELECT count(*) FROM mcap_messages(" +
                                                  SqlLiteral(exported) + ") WHERE channel_id = 9"));
  REQUIRE((empty_messages[0][0] == "0"));
  const auto written_messages = Rows(*session.Query(
      "SELECT count(*) FROM mcap_messages(" + SqlLiteral(exported) + ") WHERE channel_id = 2"));
  REQUIRE((written_messages[0][0] == "1"));
  source.Remove();
}

TEST_CASE("an export keeps the schema and channel ids of the source container", "[mcap_export]") {
  const ScratchPath source("/tmp/hyleon_mcap_export_ids.mcap");
  const ScratchPath exported("/tmp/hyleon_mcap_export_ids_out.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);
  WriteContainerWithTwoSchemaIds(source, fs);

  auto copy = session.Query(ExportQuery(source, exported));
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto source_schemas = Rows(*session.Query("SELECT schema_id, name FROM mcap_schemas(" +
                                                  SqlLiteral(source) + ") ORDER BY schema_id"));
  const auto exported_schemas = Rows(*session.Query("SELECT schema_id, name FROM mcap_schemas(" +
                                                    SqlLiteral(exported) + ") ORDER BY schema_id"));
  REQUIRE((source_schemas == exported_schemas));
  REQUIRE((exported_schemas.size() == 2));

  const auto source_channels = Rows(*session.Query("SELECT channel_id, topic FROM mcap_channels(" +
                                                   SqlLiteral(source) + ") ORDER BY channel_id"));
  const auto exported_channels =
      Rows(*session.Query("SELECT channel_id, topic FROM mcap_channels(" + SqlLiteral(exported) +
                          ") ORDER BY channel_id"));
  REQUIRE((source_channels == exported_channels));
  REQUIRE((exported_channels.size() == 2));

  const auto messages = Rows(*session.Query("SELECT channel_id, topic FROM mcap_messages(" +
                                            SqlLiteral(exported) + ") ORDER BY channel_id"));
  REQUIRE((messages.size() == 2));
  REQUIRE((messages[0][0] == "30"));
  REQUIRE((messages[0][1] == "/imu"));
  REQUIRE((messages[1][0] == "31"));
  REQUIRE((messages[1][1] == "/pose"));
  source.Remove();
}

TEST_CASE("an export keeps the publish time and the sequence of each message", "[mcap_export]") {
  const ScratchPath source("/tmp/hyleon_mcap_export_times.mcap");
  const ScratchPath exported("/tmp/hyleon_mcap_export_times_out.mcap");

  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  messages.reserve(2);
  for (int index = 0; index < 2; index++) {
    auto message = ImageMessage({.log_time_ns = 2000000000LL + index,
                                 .data = std::string(8, static_cast<char>(97 + index)),
                                 .publish_time_ns = 1500000000LL + index,
                                 .sequence = 40 + static_cast<uint32_t>(index),
                                 .sequence_set = true});
    message.channel_metadata = {{"frame_id", "cam_0"}};
    messages.push_back(std::move(message));
  }
  WriteFile(source, duckdb::hyleon::functions::mcap::WriteMcap(messages, "ros2", "hyleon"));

  EngineFixture fixture;
  auto& session = fixture.Session();

  const auto copy = session.Query(
      "COPY (SELECT m.topic, m.data, m.log_time_ns, m.publish_time_ns, m.sequence, "
      "s.name AS schema_name, s.encoding AS schema_encoding, s.data AS schema_data, "
      "c.message_encoding, c.metadata AS channel_metadata "
      "FROM mcap_messages(" +
      SqlLiteral(source) + ") m JOIN mcap_channels(" + SqlLiteral(source) +
      ") c ON c.channel_id = m.channel_id JOIN mcap_schemas(" + SqlLiteral(source) +
      ") s ON s.schema_id = c.schema_id ORDER BY m.log_time_ns) TO " + SqlLiteral(exported) +
      " (FORMAT mcap, PROFILE 'ros2', LIBRARY 'hyleon')");
  if (copy->HasError()) {
    FAIL(copy->GetError());
  }

  const auto rows =
      Rows(*session.Query("SELECT sequence, log_time_ns, publish_time_ns, "
                          "octet_length(data) FROM mcap_messages(" +
                          SqlLiteral(exported) + ") ORDER BY sequence"));
  REQUIRE((rows.size() == 2));
  REQUIRE((rows[0][0] == "40"));
  REQUIRE((rows[0][1] == "2000000000"));
  REQUIRE((rows[0][2] == "1500000000"));
  REQUIRE((rows[0][3] == "8"));
  REQUIRE((rows[1][0] == "41"));
  source.Remove();
}
TEST_CASE("the writer reuses a channel declared with an explicit id", "[mcap_export]") {
  const ScratchPath path("/tmp/hyleon_mcap_export_writer_ids.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);

  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "ros2", .library = "hyleon"}, false);
  writer.DeclareSchema(12, "sensor_msgs/msg/Image", "ros2msg", "uint32 height\nuint32 width\n");
  writer.DeclareChannel(34, "/cam_0/image_raw", 12, "cdr", {{"frame_id", "cam_0"}});
  for (int index = 0; index < 2; index++) {
    auto message = ImageMessage({.log_time_ns = 100 + index,
                                 .data = "frame",
                                 .publish_time_ns = 900000000,
                                 .sequence = 7,
                                 .sequence_set = true});
    message.channel_metadata = {{"frame_id", "cam_0"}};
    writer.Write(message);
  }
  writer.Finish();

  const auto channels =
      Rows(*session.Query("SELECT channel_id, topic FROM mcap_channels(" + SqlLiteral(path) + ")"));
  REQUIRE((channels.size() == 1));
  REQUIRE((channels[0][0] == "34"));
  REQUIRE((channels[0][1] == "/cam_0/image_raw"));
  const auto messages = Rows(*session.Query("SELECT channel_id FROM mcap_messages(" +
                                            SqlLiteral(path) + ") ORDER BY log_time_ns"));
  REQUIRE((messages.size() == 2));
  REQUIRE((messages[0][0] == "34"));
  REQUIRE((messages[1][0] == "34"));
  const auto schemas =
      Rows(*session.Query("SELECT schema_id FROM mcap_schemas(" + SqlLiteral(path) + ")"));
  REQUIRE((schemas.size() == 1));
  REQUIRE((schemas[0][0] == "12"));
}

TEST_CASE("a declaration that contradicts the file is refused", "[mcap_export]") {
  const ScratchPath path("/tmp/hyleon_mcap_export_contradiction.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();

  duckdb::hyleon::functions::mcap::McapStreamWriter writer;
  writer.Open(fs, path, {.profile = "ros2", .library = "hyleon"}, false);
  writer.DeclareSchema(3, "sensor_msgs/msg/Image", "ros2msg", "uint32 height\n");
  REQUIRE_THROWS_AS(writer.DeclareSchema(4, "sensor_msgs/msg/Image", "ros2msg", "uint32 height\n"),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(writer.DeclareSchema(3, "sensor_msgs/msg/Imu", "ros2msg", "Imu"),
                    duckdb::InvalidInputException);
  REQUIRE_THROWS_AS(writer.DeclareChannel(5, "/imu", 99, "cdr", {}), duckdb::InvalidInputException);
  writer.DeclareSchema(3, "sensor_msgs/msg/Image", "ros2msg", "uint32 height\n");
  writer.DeclareChannel(5, "/imu", 3, "cdr", {});
  writer.DeclareChannel(5, "/imu", 3, "cdr", {});
  writer.Finish();
}
