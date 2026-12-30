#include "catch.hpp"

#include <cstdio>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/hyleon/functions/mcap/mcap_writer.hpp"

#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
#include "mcap_test_support.hpp"
namespace duckdb::hyleon::functions::mcap {}
using namespace duckdb::hyleon::functions::mcap;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::CdrWriter;
using ::hyleon::testing::EngineFixture;
using ::hyleon::testing::SchemaMessage;
using ::hyleon::testing::ScratchPath;
using ::hyleon::testing::WriteMcapFile;

std::string ImuPayload() {
  CdrWriter cdr;
  cdr.U32(1);
  cdr.U32(2);
  cdr.String("imu_link");
  for (int index = 0; index < 4; index++) {
    cdr.F64(0.1 * (index + 1));
  }
  for (int index = 0; index < 9; index++) {
    cdr.F64(10 + index);
  }
  for (int index = 0; index < 3; index++) {
    cdr.F64(1.5 + index);
  }
  for (int index = 0; index < 9; index++) {
    cdr.F64(20 + index);
  }
  for (int index = 0; index < 3; index++) {
    cdr.F64(-1.5 - index);
  }
  for (int index = 0; index < 9; index++) {
    cdr.F64(30 + index);
  }
  return cdr.Payload();
}

void WriteImuEpisode(const std::string& path) {
  std::vector<duckdb::hyleon::functions::mcap::McapMessage> messages;
  messages.reserve(2);
  for (int index = 0; index < 2; index++) {
    messages.push_back(SchemaMessage({"sensor_msgs/msg/Imu", "Imu"},
                                     {"/imu", 1000000000LL + index, ImuPayload()}));
  }
  WriteMcapFile(path, messages);
}

}

TEST_CASE("imu samples carry the three covariance blocks", "[mcap_udf_contract]") {
  const ScratchPath path("/tmp/hyleon_mcap_imu_covariance.mcap");
  WriteImuEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  auto samples = session.Query(
      "SELECT orientation_covariance[1], orientation_covariance[9], "
      "angular_velocity_covariance[2], linear_acceleration_covariance[9] "
      "FROM mcap_imu_samples('" +
      path + "') ORDER BY sample_index");
  if (samples->HasError()) {
    FAIL(samples->GetError());
  }
  const auto rows = Rows(*samples);
  REQUIRE((rows.size() == 2));
  REQUIRE((rows[0][0] == "10.0"));
  REQUIRE((rows[0][1] == "18.0"));
  REQUIRE((rows[0][2] == "21.0"));
  REQUIRE((rows[0][3] == "38.0"));
}

TEST_CASE("topics and messages report the identifiers of their source", "[mcap_udf_contract]") {
  const ScratchPath path("/tmp/hyleon_mcap_topic_identity.mcap");
  WriteImuEpisode(path);

  EngineFixture fixture;
  auto& session = fixture.Session();

  auto topics = session.Query("SELECT count(*) FROM mcap_topics('" + path +
                              "') t JOIN mcap_channels('" + path +
                              "') c ON c.topic = t.topic "
                              "WHERE t.channel_id = c.channel_id AND t.schema_id = c.schema_id");
  if (topics->HasError()) {
    FAIL(topics->GetError());
  }
  REQUIRE((Rows(*topics)[0][0] == "1"));

  auto offsets = session.Query(
      "SELECT count(*) FROM mcap_messages('" + path +
      "') WHERE byte_offset IS NULL OR byte_offset < 0 OR (chunk_offset IS NOT NULL AND "
      "chunk_offset <= 0)");
  if (offsets->HasError()) {
    FAIL(offsets->GetError());
  }
  REQUIRE((Rows(*offsets)[0][0] == "0"));
}
