#include "catch.hpp"

#include <cstdint>
#include <string>

#include "mcap_payload_reader.hpp"
#include "physical_ai/mcap/test/mcap_test_support.hpp"
#include "test_support/test_helpers.hpp"

namespace {

using duckdb::physical_ai::McapPayloadReader;
using duckdb::physical_ai::ReadMcapChannelU64Map;
using duckdb::physical_ai::ReadMcapStringMap;
using hyleon::testing::PutString;
using hyleon::testing::PutU16;
using hyleon::testing::PutU32;
using hyleon::testing::PutU64;

}

TEST_CASE("a string map reads its length prefix and every key and value",
          "[mcap_container_guard]") {
  std::string entries;
  PutString(entries, "frame_id");
  PutString(entries, "cam_0");
  PutString(entries, "source");
  PutString(entries, "");
  std::string payload;
  PutString(payload, entries);

  McapPayloadReader reader(payload);
  const auto map = ReadMcapStringMap(reader);
  REQUIRE((map.size() == 2));
  REQUIRE((map[0].first == "frame_id"));
  REQUIRE((map[0].second == "cam_0"));
  REQUIRE((map[1].first == "source"));
  REQUIRE((map[1].second.empty()));
  REQUIRE((reader.Remaining() == 0));
}

TEST_CASE("a channel value map reads every pair and skips a partial tail",
          "[mcap_container_guard]") {
  std::string entries;
  PutU16(entries, 1);
  PutU64(entries, 100);
  PutU16(entries, 2);
  PutU64(entries, 200);
  std::string payload;
  PutU32(payload, static_cast<uint32_t>(entries.size()) + 3);
  payload.append(entries);
  payload.append(3, '\0');
  payload.append("tail");

  McapPayloadReader reader(payload);
  const auto map = ReadMcapChannelU64Map(reader);
  REQUIRE((map.size() == 2));
  REQUIRE((map[0].first == 1));
  REQUIRE((map[0].second == 100));
  REQUIRE((map[1].first == 2));
  REQUIRE((map[1].second == 200));
  REQUIRE((reader.Rest() == "tail"));
}
