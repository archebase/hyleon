#include "hyleon/pgwire/protocol.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "hyleon/pgwire/buffer.hpp"

using namespace ::hyleon::pgwire;
using ::hyleon::pgwire::BindMessage;
using ::hyleon::pgwire::Buffer;
using ::hyleon::pgwire::CloseMessage;
using ::hyleon::pgwire::DescribeMessage;
using ::hyleon::pgwire::ExecuteMessage;
using ::hyleon::pgwire::IsFormatCode;
using ::hyleon::pgwire::kFormatBinary;
using ::hyleon::pgwire::kFormatText;
using ::hyleon::pgwire::ParseBind;
using ::hyleon::pgwire::ParseClose;
using ::hyleon::pgwire::ParseDescribe;
using ::hyleon::pgwire::ParseExecute;
using ::hyleon::pgwire::ParseMessage;
using ::hyleon::pgwire::ParseParse;
using ::hyleon::pgwire::ParseQuery;
using ::hyleon::pgwire::ParseStartup;
using ::hyleon::pgwire::ProtocolError;
using ::hyleon::pgwire::QueryMessage;
using ::hyleon::pgwire::StartupMessage;
using ::hyleon::pgwire::UnsupportedFormatCode;

namespace {

constexpr int32_t kProtocolVersion3 = static_cast<int32_t>(3U << 16U);

template <class Fill>
std::string Payload(Fill fill) {
  Buffer buffer;
  fill(buffer);
  return buffer.Data();
}

template <class Action>
std::string RejectionMessage(Action action) {
  try {
    action();
  } catch (const ProtocolError& error) {
    return error.what();
  }
  return {};
}

std::string QueryPayload(std::string_view sql) {
  return Payload([sql](Buffer& buffer) { buffer.WriteCString(sql); });
}

std::string ParsePayload(std::string_view name, std::string_view sql,
                         const std::vector<uint32_t>& param_oids) {
  return Payload([&](Buffer& buffer) {
    buffer.WriteCString(name);
    buffer.WriteCString(sql);
    buffer.WriteInt16(static_cast<int16_t>(param_oids.size()));
    for (const uint32_t oid : param_oids) {
      buffer.WriteInt32(static_cast<int32_t>(oid));
    }
  });
}

struct BindParameter {
  bool is_null;
  std::string value;
};

std::string BindPayload(std::string_view portal, std::string_view statement,
                        const std::vector<int16_t>& param_formats,
                        const std::vector<BindParameter>& parameters,
                        const std::vector<int16_t>& result_formats) {
  return Payload([&](Buffer& buffer) {
    buffer.WriteCString(portal);
    buffer.WriteCString(statement);
    buffer.WriteInt16(static_cast<int16_t>(param_formats.size()));
    for (const int16_t format : param_formats) {
      buffer.WriteInt16(format);
    }
    buffer.WriteInt16(static_cast<int16_t>(parameters.size()));
    for (const BindParameter& parameter : parameters) {
      if (parameter.is_null) {
        buffer.WriteInt32(-1);
        continue;
      }
      buffer.WriteInt32(static_cast<int32_t>(parameter.value.size()));
      buffer.WriteRaw(parameter.value);
    }
    buffer.WriteInt16(static_cast<int16_t>(result_formats.size()));
    for (const int16_t format : result_formats) {
      buffer.WriteInt16(format);
    }
  });
}

std::string DescribePayload(char target, std::string_view name) {
  return Payload([&](Buffer& buffer) {
    buffer.WriteByte(target);
    buffer.WriteCString(name);
  });
}

std::string ExecutePayload(std::string_view portal, int32_t max_rows) {
  return Payload([&](Buffer& buffer) {
    buffer.WriteCString(portal);
    buffer.WriteInt32(max_rows);
  });
}

std::string ClosePayload(char target, std::string_view name) {
  return Payload([&](Buffer& buffer) {
    buffer.WriteByte(target);
    buffer.WriteCString(name);
  });
}

std::string StartupPayload(const std::vector<std::pair<std::string, std::string>>& parameters) {
  return Payload([&](Buffer& buffer) {
    buffer.WriteInt32(kProtocolVersion3);
    for (const auto& [name, value] : parameters) {
      buffer.WriteCString(name);
      buffer.WriteCString(value);
    }
    buffer.WriteByte('\0');
  });
}

struct RejectedPayloadRow {
  const char* name;
  std::function<void()> parse;
  const char* expected_message;
};

}

TEST_CASE("a query payload is exactly one C string", "[pgwire_protocol]") {
  const QueryMessage message = ParseQuery(QueryPayload("select 1"));
  REQUIRE((message.sql == "select 1"));
  REQUIRE(ParseQuery(QueryPayload("")).sql.empty());
  REQUIRE_THROWS_AS(ParseQuery(std::string()), ProtocolError);
  REQUIRE_THROWS_AS(ParseQuery(std::string("select 1")), ProtocolError);
}

TEST_CASE("a parse payload carries its parameter type oids", "[pgwire_protocol]") {
  const ParseMessage message = ParseParse(ParsePayload("statement", "select $1", {23}));
  REQUIRE((message.name == "statement"));
  REQUIRE((message.sql == "select $1"));
  REQUIRE((message.param_oids == std::vector<uint32_t>{23}));
  REQUIRE(ParseParse(ParsePayload("", "", {})).param_oids.empty());
}

TEST_CASE("a bind payload carries its parameters and formats", "[pgwire_protocol]") {
  const BindMessage message =
      ParseBind(BindPayload("portal", "statement", {kFormatBinary},
                            {BindParameter{false, "ab"}, BindParameter{true, ""}}, {kFormatText}));
  REQUIRE((message.portal == "portal"));
  REQUIRE((message.statement == "statement"));
  REQUIRE((message.param_formats == std::vector<int16_t>{kFormatBinary}));
  REQUIRE((message.params.size() == 2));
  REQUIRE((message.params[0].data == "ab"));
  REQUIRE((message.params[0].format == kFormatBinary));
  REQUIRE(message.params[1].is_null);
  REQUIRE((message.result_formats == std::vector<int16_t>{kFormatText}));
}

TEST_CASE("a describe payload is exactly a target and a name", "[pgwire_protocol]") {
  const DescribeMessage statement = ParseDescribe(DescribePayload('S', "statement"));
  REQUIRE((statement.target == 'S'));
  REQUIRE((statement.name == "statement"));
  const DescribeMessage portal = ParseDescribe(DescribePayload('P', ""));
  REQUIRE((portal.target == 'P'));
  REQUIRE(portal.name.empty());
}

TEST_CASE("an execute payload is exactly a portal and a row limit", "[pgwire_protocol]") {
  const ExecuteMessage message = ParseExecute(ExecutePayload("portal", 42));
  REQUIRE((message.portal == "portal"));
  REQUIRE((message.max_rows == 42));
  REQUIRE((ParseExecute(ExecutePayload("", 0)).max_rows == 0));
}

TEST_CASE("a close payload is exactly a target and a name", "[pgwire_protocol]") {
  const CloseMessage statement = ParseClose(ClosePayload('S', "statement"));
  REQUIRE((statement.target == 'S'));
  REQUIRE((statement.name == "statement"));
  const CloseMessage portal = ParseClose(ClosePayload('P', ""));
  REQUIRE((portal.target == 'P'));
  REQUIRE(portal.name.empty());
}

TEST_CASE("a startup payload ends with a zero byte", "[pgwire_protocol]") {
  const StartupMessage message =
      ParseStartup(StartupPayload({{"user", "hyleon"}, {"database", "default"}}));
  REQUIRE((message.protocol_version == kProtocolVersion3));
  REQUIRE((message.parameters.size() == 2));
  REQUIRE((message.Parameter("user") == "hyleon"));
  REQUIRE((message.Parameter("database") == "default"));
  REQUIRE(message.Parameter("application_name").empty());

  const StartupMessage bare = ParseStartup(StartupPayload({}));
  REQUIRE((bare.protocol_version == kProtocolVersion3));
  REQUIRE(bare.parameters.empty());
}

TEST_CASE("payload parsers reject trailing bytes", "[pgwire_protocol]") {
  const std::array<RejectedPayloadRow, 14> rows = {{
      {"query byte", [] { ParseQuery(QueryPayload("select 1") + '\0'); },
       "unexpected trailing 1 byte in the Query message"},
      {"query bytes", [] { ParseQuery(QueryPayload("select 1") + "xyz"); },
       "unexpected trailing 3 bytes in the Query message"},
      {"parse byte", [] { ParseParse(ParsePayload("statement", "select $1", {}) + '\0'); },
       "unexpected trailing 1 byte in the Parse message"},
      {"parse bytes", [] { ParseParse(ParsePayload("statement", "select $1", {}) + "ab"); },
       "unexpected trailing 2 bytes in the Parse message"},
      {"bind byte", [] { ParseBind(BindPayload("", "", {}, {}, {}) + '\0'); },
       "unexpected trailing 1 byte in the Bind message"},
      {"bind bytes", [] { ParseBind(BindPayload("", "", {}, {}, {}) + "abc"); },
       "unexpected trailing 3 bytes in the Bind message"},
      {"describe byte", [] { ParseDescribe(DescribePayload('S', "statement") + '\0'); },
       "unexpected trailing 1 byte in the Describe message"},
      {"describe bytes", [] { ParseDescribe(DescribePayload('P', "portal") + "abcd"); },
       "unexpected trailing 4 bytes in the Describe message"},
      {"execute byte", [] { ParseExecute(ExecutePayload("portal", 42) + '\0'); },
       "unexpected trailing 1 byte in the Execute message"},
      {"execute bytes", [] { ParseExecute(ExecutePayload("portal", 42) + "ab"); },
       "unexpected trailing 2 bytes in the Execute message"},
      {"close byte", [] { ParseClose(ClosePayload('S', "statement") + '\0'); },
       "unexpected trailing 1 byte in the Close message"},
      {"close bytes", [] { ParseClose(ClosePayload('P', "portal") + "abc"); },
       "unexpected trailing 3 bytes in the Close message"},
      {"startup byte", [] { ParseStartup(StartupPayload({{"user", "hyleon"}}) + '\0'); },
       "unexpected trailing 1 byte in the Startup message"},
      {"startup bytes", [] { ParseStartup(StartupPayload({}) + "ab"); },
       "unexpected trailing 2 bytes in the Startup message"},
  }};
  for (const RejectedPayloadRow& row : rows) {
    CAPTURE(row.name);
    REQUIRE((RejectionMessage(row.parse) == row.expected_message));
  }
}

TEST_CASE("payload parsers reject truncated payloads", "[pgwire_protocol]") {
  const std::array<RejectedPayloadRow, 20> rows = {{
      {"parse name", [] { ParseParse(std::string("statement")); }, nullptr},
      {"parse short oid",
       [] {
         ParseParse(Payload([](Buffer& buffer) {
           buffer.WriteCString("statement");
           buffer.WriteCString("select $1");
           buffer.WriteInt16(1);
           buffer.WriteByte('\0');
         }));
       },
       nullptr},
      {"bind empty", [] { ParseBind(std::string()); }, nullptr},
      {"bind short value",
       [] {
         ParseBind(Payload([](Buffer& buffer) {
           buffer.WriteCString("portal");
           buffer.WriteCString("statement");
           buffer.WriteInt16(0);
           buffer.WriteInt16(1);
           buffer.WriteInt32(4);
           buffer.WriteRaw("ab");
         }));
       },
       nullptr},
      {"bind missing result formats",
       [] {
         ParseBind(Payload([](Buffer& buffer) {
           buffer.WriteCString("portal");
           buffer.WriteCString("statement");
           buffer.WriteInt16(0);
           buffer.WriteInt16(0);
           buffer.WriteByte('\0');
         }));
       },
       nullptr},
      {"describe empty", [] { ParseDescribe(std::string()); }, nullptr},
      {"describe target only", [] { ParseDescribe(std::string("S")); }, nullptr},
      {"describe name", [] { ParseDescribe(std::string("Sstatement")); }, nullptr},
      {"execute empty", [] { ParseExecute(std::string()); }, nullptr},
      {"execute portal only", [] { ParseExecute(std::string("portal")); }, nullptr},
      {"execute row limit",
       [] {
         ParseExecute(Payload([](Buffer& buffer) {
           buffer.WriteCString("portal");
           buffer.WriteInt16(0);
         }));
       },
       nullptr},
      {"close empty", [] { ParseClose(std::string()); }, nullptr},
      {"close target only", [] { ParseClose(std::string("S")); }, nullptr},
      {"close name", [] { ParseClose(std::string("Sstatement")); }, nullptr},
      {"startup version only",
       [] { ParseStartup(Payload([](Buffer& buffer) { buffer.WriteInt32(kProtocolVersion3); })); },
       nullptr},
      {"startup unterminated parameters",
       [] {
         ParseStartup(Payload([](Buffer& buffer) {
           buffer.WriteInt32(kProtocolVersion3);
           buffer.WriteCString("user");
           buffer.WriteCString("hyleon");
         }));
       },
       nullptr},
      {"startup termination message",
       [] { ParseStartup(Payload([](Buffer& buffer) { buffer.WriteInt32(kProtocolVersion3); })); },
       "startup message payload has no terminating zero byte"},
      {"startup empty", [] { ParseStartup(std::string()); }, nullptr},
      {"startup short version", [] { ParseStartup(std::string("\x00\x03\x00", 3)); }, nullptr},
      {"startup unterminated key",
       [] {
         ParseStartup(Payload([](Buffer& buffer) {
           buffer.WriteInt32(kProtocolVersion3);
           buffer.WriteRaw("user");
         }));
       },
       nullptr},
  }};
  for (const RejectedPayloadRow& row : rows) {
    CAPTURE(row.name);
    if (row.expected_message == nullptr) {
      REQUIRE_THROWS_AS(row.parse(), ProtocolError);
    } else {
      REQUIRE((RejectionMessage(row.parse) == row.expected_message));
    }
  }
}

TEST_CASE("only the text and binary format codes are format codes", "[pgwire_protocol]") {
  REQUIRE(IsFormatCode(kFormatText));
  REQUIRE(IsFormatCode(kFormatBinary));
  REQUIRE(!IsFormatCode(-1));
  REQUIRE(!IsFormatCode(2));
  REQUIRE(!IsFormatCode(5));

  const std::string negative = UnsupportedFormatCode(-1);
  const std::string unknown = UnsupportedFormatCode(5);
  REQUIRE((negative == "unsupported format code: -1"));
  REQUIRE((unknown == "unsupported format code: 5"));
}
