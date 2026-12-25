#include "catch.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "mcap_format.hpp"
#include "mcap_writer.hpp"
#include "physical_ai_extension.hpp"

#include "physical_ai/mcap/test/mcap_test_support.hpp"
#include "physical_ai/test_support/engine_fixture.hpp"
#include "test_support/test_helpers.hpp"

namespace {

using hyleon::testing::AppendTo;
using hyleon::testing::ChannelTopics;
using hyleon::testing::ContainerStart;
using hyleon::testing::CountOpcodes;
using hyleon::testing::EngineFileSystemFixture;
using hyleon::testing::EngineFixture;
using hyleon::testing::ExecuteExpectErrorContaining;
using hyleon::testing::kMcapMagic;
using hyleon::testing::MemoryFileSystem;
using hyleon::testing::PutRecord;
using hyleon::testing::PutString;
using hyleon::testing::PutU16;
using hyleon::testing::PutU32;
using hyleon::testing::PutU64;
using hyleon::testing::ReadFile;
using hyleon::testing::RequireAppendOutcome;
using hyleon::testing::Rows;
using hyleon::testing::SchemaMessage;
using hyleon::testing::ScratchPath;
using hyleon::testing::WriteFile;

class MovingMemoryFileSystem : public MemoryFileSystem {
public:
  void MoveFile(const std::string& source, const std::string& target,
                duckdb::optional_ptr<duckdb::FileOpener> opener) override {
    auto bytes = Content(source);
    auto handle = OpenFile(
        target, duckdb::FileFlags::FILE_FLAGS_WRITE | duckdb::FileFlags::FILE_FLAGS_FILE_CREATE_NEW,
        opener);
    handle->Write(bytes.data(), static_cast<duckdb::idx_t>(bytes.size()));
    handle->Close();
    TryRemoveFile(source, opener);
  }
};

}

TEST_CASE("COPY writes an mcap container holding every row", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_test.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto query =
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB), ('/cam_1', 200, 'b'::BLOB), "
      "('/cam_0', 300, 'c'::BLOB)) t(topic, t_ns, data)) "
      "TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')";
  auto result = session.Query(query);
  REQUIRE((!result->HasError()));

  const auto file = ReadFile(path.c_str());
  REQUIRE((file.compare(0, kMcapMagic.size(), kMcapMagic.data(), kMcapMagic.size()) == 0));
  REQUIRE((file.compare(file.size() - kMcapMagic.size(), kMcapMagic.size(), kMcapMagic.data(),
                        kMcapMagic.size()) == 0));

  REQUIRE((CountOpcodes(file, 0x01) == 1));
  REQUIRE((CountOpcodes(file, 0x03) == 2));
  REQUIRE((CountOpcodes(file, 0x04) == 4));
  REQUIRE((CountOpcodes(file, 0x05) == 0));
  REQUIRE((CountOpcodes(file, 0x06) == 1));
  REQUIRE((CountOpcodes(file, 0x07) == 2));
  REQUIRE((CountOpcodes(file, 0x08) == 1));
  REQUIRE((CountOpcodes(file, 0x0F) == 1));
  REQUIRE((CountOpcodes(file, 0x02) == 1));
}

TEST_CASE("APPEND continues an mcap container this writer produced", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_append_test.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();
  const auto message = SchemaMessage({"test.Image", "", "unknown", "raw"}, {"/cam_0", 100, "a"});
  for (const bool append : {false, true}) {
    duckdb::physical_ai::McapStreamWriter writer;
    writer.Open(fs, path, {.profile = "", .library = "hyleon"}, append);
    writer.Write(message);
    writer.Finish();
  }

  const auto file = ReadFile(path.c_str());
  REQUIRE((file.compare(0, kMcapMagic.size(), kMcapMagic.data(), kMcapMagic.size()) == 0));
  REQUIRE((file.compare(file.size() - kMcapMagic.size(), kMcapMagic.size(), kMcapMagic.data(),
                        kMcapMagic.size()) == 0));
  REQUIRE((CountOpcodes(file, 0x01) == 1));
  REQUIRE((CountOpcodes(file, 0x03) == 2));
  REQUIRE((CountOpcodes(file, 0x04) == 2));
  REQUIRE((CountOpcodes(file, 0x06) == 2));
  REQUIRE((CountOpcodes(file, 0x08) == 2));
  REQUIRE((CountOpcodes(file, 0x0F) == 1));
  REQUIRE((CountOpcodes(file, 0x02) == 1));
}

TEST_CASE("APPEND keeps the recording window and the sequence of the extended container",
          "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_append_sequence_test.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);
  const std::array<int64_t, 2> log_times = {100, 200};
  for (const bool append : {false, true}) {
    const auto message =
        SchemaMessage({"test.Image", "", "unknown", "raw"},
                      {"/cam_0", std::span(log_times)[append ? 1 : 0], append ? "b" : "a"});
    duckdb::physical_ai::McapStreamWriter writer;
    writer.Open(fs, path, {.profile = "", .library = "hyleon"}, append);
    writer.Write(message);
    writer.Finish();
  }

  const auto episode = Rows(*session.Query(
      "SELECT recording_start_time_ns, recording_end_time_ns FROM mcap_episode('" + path + "')"));
  REQUIRE((episode.size() == 1));
  REQUIRE((episode[0][0] == "100"));
  REQUIRE((episode[0][1] == "200"));

  const auto messages = Rows(
      *session.Query("SELECT sequence FROM mcap_messages('" + path + "') ORDER BY log_time_ns"));
  REQUIRE((messages.size() == 2));
  REQUIRE((messages[0][0] == "0"));
  REQUIRE((messages[1][0] == "1"));
}

TEST_CASE("a copy without a topic column is refused", "[mcap_copy]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session, "COPY (SELECT 1 AS value) TO '/tmp/hyleon_mcap_copy_refused.mcap' (FORMAT mcap)",
      "topic column");
}

TEST_CASE("a copy to a missing mcap path names it in the error", "[mcap_copy]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  const ScratchPath path("/tmp/hyleon_mcap_copy_missing_dir/out.mcap");
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, data)) TO '" + path +
      "' (FORMAT mcap)");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("cannot write") != std::string::npos));
  REQUIRE((result->GetError().find(path) != std::string::npos));
}

void RequireMagicAtBothEnds(const std::string& file) {
  REQUIRE((file.compare(0, kMcapMagic.size(), kMcapMagic.data(), kMcapMagic.size()) == 0));
  REQUIRE((file.compare(file.size() - kMcapMagic.size(), kMcapMagic.size(), kMcapMagic.data(),
                        kMcapMagic.size()) == 0));
}

std::string MemoryCopyQuery() {
  return {
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB), "
      "('/cam_1', 200, 'b'::BLOB)) t(topic, t_ns, data)) TO 'memory://hyleon/journey.mcap' "
      "(FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')"};
}

TEST_CASE("COPY writes an mcap container to a file system that is not the local one",
          "[mcap_copy]") {
  duckdb::DuckDB engine(nullptr);
  auto memory = duckdb::make_uniq<MovingMemoryFileSystem>();
  const auto& memory_files = *memory;
  duckdb::DBConfig::GetConfig(*engine.instance).file_system->RegisterSubSystem(std::move(memory));
  engine.LoadStaticExtension<duckdb::PhysicalAiExtension>();
  duckdb::Connection session(engine);

  auto result = session.Query(MemoryCopyQuery());
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  const auto& file = memory_files.Content("memory://hyleon/journey.mcap");
  RequireMagicAtBothEnds(file);
  REQUIRE((CountOpcodes(file, 0x01) == 1));
  REQUIRE((CountOpcodes(file, 0x03) == 2));
  REQUIRE((CountOpcodes(file, 0x04) == 4));
  REQUIRE((CountOpcodes(file, 0x06) == 1));
  REQUIRE((CountOpcodes(file, 0x08) == 1));
  REQUIRE((CountOpcodes(file, 0x0F) == 1));
  REQUIRE((CountOpcodes(file, 0x02) == 1));
}

TEST_CASE("TOPIC_MAP writes the topics it maps and keeps the ones it does not", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_topic_map.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto query =
      "COPY (SELECT * FROM (VALUES ('/ab/cam_0/rgb/compressed', 100, 'a'::BLOB), "
      "('/ab/cam_0/rgb/compressed', 200, 'b'::BLOB), ('/ab/pose', 300, 'c'::BLOB)) "
      "t(topic, t_ns, data)) TO '" +
      path +
      "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw', "
      "TOPIC_MAP '{\"/ab/cam_0/rgb/compressed\":\"/camera/front/image/compressed\"}')";
  auto result = session.Query(query);
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  auto topics_result =
      session.Query("SELECT topic, message_count FROM mcap_topics('" + path + "') ORDER BY topic");
  const auto topics = Rows(*topics_result);
  REQUIRE((topics.size() == 2));
  REQUIRE((topics[0][0] == "/ab/pose"));
  REQUIRE((topics[0][1] == "1"));
  REQUIRE((topics[1][0] == "/camera/front/image/compressed"));
  REQUIRE((topics[1][1] == "2"));

  const auto file = ReadFile(path.c_str());
  const auto written_topics = ChannelTopics(file);
  const std::set<std::string> channel_topics(written_topics.begin(), written_topics.end());
  REQUIRE((channel_topics == std::set<std::string>{"/ab/pose", "/camera/front/image/compressed"}));
}

TEST_CASE("an empty TOPIC_MAP leaves every topic as the query wrote it", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_topic_map_empty.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, data)) TO '" + path +
      "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw', TOPIC_MAP '{}')");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  auto topics_result = session.Query("SELECT topic FROM mcap_topics('" + path + "')");
  const auto topics = Rows(*topics_result);
  REQUIRE((topics.size() == 1));
  REQUIRE((topics[0][0] == "/cam_0"));
}

TEST_CASE("a TOPIC_MAP accepts every space IsAsciiSpace names", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_topic_map_vertical_tab.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  std::string topic_map = "{";
  topic_map += "\v";
  topic_map += R"("/cam_0")";
  topic_map += ":";
  topic_map += R"("/camera/front")";
  topic_map += "\f";
  topic_map += "}";
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, data)) TO '" + path +
      "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw', TOPIC_MAP '" + topic_map +
      "')");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  auto topics_result = session.Query("SELECT topic FROM mcap_topics('" + path + "')");
  const auto topics = Rows(*topics_result);
  REQUIRE((topics.size() == 1));
  REQUIRE((topics[0][0] == "/camera/front"));
}

TEST_CASE("a TOPIC_MAP the option cannot read is refused", "[mcap_copy]") {
  EngineFixture fixture;
  auto& session = fixture.Session();

  const std::vector<std::string> invalid = {
      "[1, 2]",          "{\"a\": 1}",   "{\"a\": null}",
      "{\"a\"}",         R"({"a": "b")", R"({"a": "b"} trailing)",
      R"({"a": "b\q"})", R"({"": "b"})", R"({"a": ""})",
  };
  for (const auto& topic_map : invalid) {
    auto result = session.Query(
        "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, data)) TO "
        "'/tmp/hyleon_mcap_copy_topic_map_refused.mcap' (FORMAT mcap, SCHEMA 'test.Image', "
        "MESSAGE_ENCODING 'raw', TOPIC_MAP '" +
        topic_map + "')");
    INFO(topic_map);
    REQUIRE((result->HasError()));
    REQUIRE((result->GetError().find("TOPIC_MAP") != std::string::npos));
  }
}

TEST_CASE("TOPIC_MAP agrees with the channels a CHANNELS statement declares", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_topic_map_channels.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const std::string channels =
      "SELECT 1::USMALLINT AS channel_id, ''/cam_0'' AS topic, 1::USMALLINT AS schema_id, "
      "''test.Image'' AS schema_name, ''unknown'' AS schema_encoding, '''' AS schema_data, "
      "''raw'' AS message_encoding";
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB), ('/cam_0', 200, 'b'::BLOB)) "
      "t(topic, t_ns, data)) TO '" +
      path +
      "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw', TOPIC_MAP "
      "'{\"/cam_0\":\"/camera/front/image\"}', CHANNELS '" +
      channels + "')");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  const auto file = ReadFile(path.c_str());
  REQUIRE((CountOpcodes(file, 0x04) == 2));
  auto topics_result =
      session.Query("SELECT topic, message_count FROM mcap_topics('" + path + "') ORDER BY topic");
  const auto topics = Rows(*topics_result);
  REQUIRE((topics.size() == 1));
  REQUIRE((topics[0][0] == "/camera/front/image"));
  REQUIRE((topics[0][1] == "2"));
  const auto channel_topics = ChannelTopics(file);
  REQUIRE((std::all_of(channel_topics.begin(), channel_topics.end(),
                       [](const std::string& topic) { return topic == "/camera/front/image"; })));
}

namespace {

struct DamagedContainer {
  const char* label;
  std::string bytes;
  std::string kept;
  bool refused = true;
};

std::vector<DamagedContainer> DamagedContainers() {
  std::vector<DamagedContainer> containers;
  {
    auto container = ContainerStart("", "hyleon");
    PutRecord(container, 0x03, std::string());
    containers.push_back({"a schema record with no payload", container, container});
  }
  {
    std::string schema;
    PutU16(schema, 1);
    PutU32(schema, std::numeric_limits<uint32_t>::max());
    PutString(schema, "ab");
    auto container = ContainerStart("", "hyleon");
    PutRecord(container, 0x03, schema);
    containers.push_back({"a schema string that outruns its record", container, container});
  }
  {
    auto container = ContainerStart("", "hyleon");
    PutRecord(container, 0x0F, std::string(4, '\0'));
    std::string chunk_index;
    PutU64(chunk_index, 0);
    PutU64(chunk_index, 0);
    PutU32(chunk_index, 0);
    PutRecord(container, 0x08, chunk_index);
    containers.push_back({"a truncated chunk index", container, container});
  }
  {
    auto container = ContainerStart("", "hyleon");
    PutRecord(container, 0x0F, std::string(4, '\0'));
    std::string chunk_index;
    PutU64(chunk_index, 0);
    PutU64(chunk_index, 0);
    PutU64(chunk_index, 0);
    PutU64(chunk_index, 0);
    PutU32(chunk_index, 0);
    PutU64(chunk_index, 0);
    PutU32(chunk_index, std::numeric_limits<uint32_t>::max());
    chunk_index.append(16, '\0');
    PutRecord(container, 0x08, chunk_index);
    containers.push_back(
        {"a chunk index whose compression name outruns its record", container, container});
  }
  {
    const auto prefix = ContainerStart("", "hyleon");
    auto container = prefix;
    container.push_back(static_cast<char>(0x03));
    PutU64(container, std::numeric_limits<uint64_t>::max());
    containers.push_back(
        {"a record whose length wraps the frame boundary", container, prefix, false});
  }
  return containers;
}

}

TEST_CASE("APPEND keeps the readable prefix of a damaged container or refuses it", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_append_damaged.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();

  for (const auto& damaged : DamagedContainers()) {
    INFO(damaged.label);
    WriteFile(path, damaged.bytes);
    RequireAppendOutcome(fs, path, damaged.refused, damaged.kept);
  }
}

TEST_CASE("APPEND reports an mcap file it cannot read as an I/O failure", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_append_missing_file.mcap");

  EngineFileSystemFixture fixture;
  auto& fs = fixture.FileSystem();

  REQUIRE_THROWS_AS(AppendTo(fs, path), duckdb::IOException);
}

TEST_CASE("a copy refuses a row whose log time is negative", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_negative_time.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', -5, 'a'::BLOB)) t(topic, t_ns, data)) TO '" + path +
      "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("log_time_ns") != std::string::npos));
}

TEST_CASE("a copy refuses a row whose publish time is negative", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_negative_publish_time.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, -6, 'a'::BLOB)) "
      "t(topic, t_ns, publish_time_ns, data)) TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("publish_time_ns") != std::string::npos));
}

TEST_CASE("a copy refuses a row whose sequence is negative", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_negative_sequence.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, -1, 'a'::BLOB)) "
      "t(topic, t_ns, sequence, data)) TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("sequence") != std::string::npos));
  REQUIRE((result->GetError().find("-1") != std::string::npos));
}

TEST_CASE("a copy refuses a row whose sequence outruns the record", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_wide_sequence.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 4294967296, 'a'::BLOB)) "
      "t(topic, t_ns, sequence, data)) TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("sequence") != std::string::npos));
  REQUIRE((result->GetError().find("4294967296") != std::string::npos));
}

TEST_CASE("a copy keeps the largest sequence the record holds", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_max_sequence.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 4294967295, 'a'::BLOB)) "
      "t(topic, t_ns, sequence, data)) TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')");
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  const auto messages = Rows(*session.Query("SELECT sequence FROM mcap_messages('" + path + "')"));
  REQUIRE((messages.size() == 1));
  REQUIRE((messages[0][0] == "4294967295"));
}

TEST_CASE("MCAP_APPEND appends a second copy to the container the first one wrote", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_mcap_append_test.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  const auto first =
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, data)) TO '" + path +
      "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')";
  REQUIRE((!session.Query(first)->HasError()));
  const auto second =
      "COPY (SELECT * FROM (VALUES ('/cam_1', 200, 'b'::BLOB)) t(topic, t_ns, data)) TO '" + path +
      "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw', MCAP_APPEND true)";
  auto result = session.Query(second);
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));

  const auto messages =
      Rows(*session.Query("SELECT sequence, topic, log_time_ns FROM mcap_messages('" + path +
                          "') ORDER BY log_time_ns"));
  REQUIRE((messages.size() == 2));
  REQUIRE((messages[0][0] == "0"));
  REQUIRE((messages[0][1] == "/cam_0"));
  REQUIRE((messages[0][2] == "100"));
  REQUIRE((messages[1][0] == "1"));
  REQUIRE((messages[1][1] == "/cam_1"));
  REQUIRE((messages[1][2] == "200"));
}

TEST_CASE("a copy that refuses a row leaves no container at the target", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_refused_row_target.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);

  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, -1, 'a'::BLOB)) "
      "t(topic, t_ns, sequence, data)) TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')");
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("sequence") != std::string::npos));

  REQUIRE(!fs.FileExists(path));
  REQUIRE(!fs.FileExists(path + ".tmp"));
}

TEST_CASE("MCAP_APPEND keeps the container it extends when a row is refused", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_append_refused_row.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto& fs = duckdb::FileSystem::GetFileSystem(*session.context);
  const auto first =
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB), ('/cam_1', 200, 'b'::BLOB)) "
      "t(topic, t_ns, data)) TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')";
  REQUIRE((!session.Query(first)->HasError()));
  const auto original = ReadFile(path.c_str());

  const auto second =
      "COPY (SELECT * FROM (VALUES ('/cam_2', 300, 4294967296, 'c'::BLOB)) "
      "t(topic, t_ns, sequence, data)) TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw', MCAP_APPEND true)";
  auto result = session.Query(second);
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find("sequence") != std::string::npos));

  REQUIRE((ReadFile(path.c_str()) == original));
  REQUIRE(!fs.FileExists(path + ".tmp"));
  const auto messages = Rows(*session.Query("SELECT topic, log_time_ns FROM mcap_messages('" +
                                            path + "') ORDER BY log_time_ns"));
  REQUIRE((messages.size() == 2));
  REQUIRE((messages[0][0] == "/cam_0"));
  REQUIRE((messages[0][1] == "100"));
  REQUIRE((messages[1][0] == "/cam_1"));
  REQUIRE((messages[1][1] == "200"));
}

TEST_CASE("a copy refuses an mcap option it does not know", "[mcap_copy]") {
  EngineFixture fixture;
  auto& session = fixture.Session();
  ExecuteExpectErrorContaining(
      session,
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, data)) TO "
      "'/tmp/hyleon_mcap_copy_unknown_option.mcap' (FORMAT mcap, SCHEMA_ENCODINGG 'unknown')",
      "Unrecognized option \"schema_encodingg\"");
}

TEST_CASE("a time window reads the same with the constant on either side", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_window_order.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB), ('/cam_1', 200, 'b'::BLOB), "
      "('/cam_0', 300, 'c'::BLOB)) t(topic, t_ns, data)) "
      "TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')");
  REQUIRE((!result->HasError()));

  const auto column_left = Rows(*session.Query("SELECT sequence FROM mcap_messages('" + path +
                                               "') WHERE log_time_ns >= 200 ORDER BY sequence"));
  const auto constant_left = Rows(*session.Query("SELECT sequence FROM mcap_messages('" + path +
                                                 "') WHERE 200 <= log_time_ns ORDER BY sequence"));
  REQUIRE((column_left.size() == 2));
  REQUIRE((column_left == constant_left));

  const auto upper_column_left =
      Rows(*session.Query("SELECT sequence FROM mcap_messages('" + path +
                          "') WHERE log_time_ns < 300 ORDER BY sequence"));
  const auto upper_constant_left =
      Rows(*session.Query("SELECT sequence FROM mcap_messages('" + path +
                          "') WHERE 300 > log_time_ns ORDER BY sequence"));
  REQUIRE((upper_column_left.size() == 2));
  REQUIRE((upper_column_left == upper_constant_left));
}

TEST_CASE("a copy to an existing mcap target replaces it", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_existing_target.mcap");

  EngineFixture fixture;
  auto& session = fixture.Session();
  hyleon::testing::WriteFile(path, "old container");
  const auto query =
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, data)) "
      "TO '" +
      path + "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')";
  auto result = session.Query(query);
  INFO((result->HasError() ? result->GetError() : ""));
  REQUIRE((!result->HasError()));
  const auto file = ReadFile(path.c_str());
  REQUIRE((file.compare(0, kMcapMagic.size(), kMcapMagic.data(), kMcapMagic.size()) == 0));
}

TEST_CASE("an mcap copy refuses a staging file another writer left in place", "[mcap_copy]") {
  const ScratchPath path("/tmp/hyleon_mcap_copy_staged_file.mcap");
  const std::string staged = std::string(path) + ".tmp";
  WriteFile(staged, "someone else's staging file");

  EngineFixture fixture;
  auto& session = fixture.Session();
  auto result = session.Query(
      "COPY (SELECT * FROM (VALUES ('/cam_0', 100, 'a'::BLOB)) t(topic, t_ns, data)) TO '" + path +
      "' (FORMAT mcap, SCHEMA 'test.Image', MESSAGE_ENCODING 'raw')");
  REQUIRE((result->HasError()));
  INFO(result->GetError());
  REQUIRE((result->GetError().find("already exists") != std::string::npos ||
           result->GetError().find("File exists") != std::string::npos));
  REQUIRE((ReadFile(staged.c_str()) == "someone else's staging file"));
}
