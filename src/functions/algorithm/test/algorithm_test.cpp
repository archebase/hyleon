#include "catch.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "algorithm_mock_server.hpp"
#include "duckdb.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_framing.hpp"
#include "duckdb/hyleon/functions/algorithm/algorithm_jobs.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::functions::algorithm {}
using namespace duckdb::hyleon::functions::algorithm;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::testing;

namespace {

using duckdb::hyleon::functions::algorithm::AlgorithmField;
using duckdb::hyleon::functions::algorithm::AlgorithmFieldType;
using duckdb::hyleon::functions::algorithm::AlgorithmFrame;
using duckdb::hyleon::functions::algorithm::AlgorithmJobSpec;
using duckdb::hyleon::functions::algorithm::AlgorithmMessage;
using duckdb::hyleon::functions::algorithm::DecodeAlgorithmMessage;
using duckdb::hyleon::functions::algorithm::EncodeAlgorithmMessage;

class GatewaySession {
public:
  explicit GatewaySession(uint16_t port) {
    engine_ = duckdb::make_uniq<duckdb::DuckDB>(nullptr);
    engine_->LoadStaticExtension<duckdb::HyleonExtension>();
    connection_ = duckdb::make_uniq<duckdb::Connection>(*engine_);
    Set("algorithm_gateway_url", "http://127.0.0.1:" + std::to_string(port));
  }

  void Set(const std::string& name, const std::string& value) {
    auto result = connection_->Query("SET " + name + " = '" + value + "'");
    if (result->HasError()) {
      throw std::runtime_error(result->GetError());
    }
  }

  void Reset(const std::string& name) {
    auto result = connection_->Query("RESET " + name);
    if (result->HasError()) {
      throw std::runtime_error(result->GetError());
    }
  }

  duckdb::unique_ptr<duckdb::QueryResult> Query(const std::string& sql) {
    return connection_->Query(sql);
  }

private:
  duckdb::unique_ptr<duckdb::DuckDB> engine_;
  duckdb::unique_ptr<duckdb::Connection> connection_;
};

std::vector<std::vector<std::string>> Run(GatewaySession& session, const std::string& sql) {
  auto result = session.Query(sql);
  if (result->HasError()) {
    throw std::runtime_error(result->GetError());
  }
  return ::hyleon::testing::Rows(*result);
}

struct RecordedRequests {
  void Add(const std::string& path, AlgorithmMessage message) {
    const std::scoped_lock guard(mutex);
    paths.push_back(path);
    messages.push_back(std::move(message));
  }

  size_t Count() const {
    const std::scoped_lock guard(mutex);
    return messages.size();
  }

  AlgorithmMessage At(size_t index) const {
    const std::scoped_lock guard(mutex);
    return messages.at(index);
  }

  std::string PathAt(size_t index) const {
    const std::scoped_lock guard(mutex);
    return paths.at(index);
  }

  mutable std::mutex mutex;
  std::vector<std::string> paths;
  std::vector<AlgorithmMessage> messages;
};

void CheckHandPoseBatches(const RecordedRequests& recorded) {
  REQUIRE((recorded.Count() == 3));
  REQUIRE((recorded.PathAt(0) == "/v1/run/hand-pose"));
  REQUIRE((recorded.At(0).params == R"({"episode_id":"ep-1"})"));
  REQUIRE((recorded.At(0).frame.RowCount() == 8));
  REQUIRE((recorded.At(1).frame.RowCount() == 8));
  REQUIRE((recorded.At(2).frame.RowCount() == 4));
}

void CheckHandPoseRequestBatch(const RecordedRequests& recorded, size_t batch,
                               const std::vector<int64_t>& frame_index) {
  REQUIRE((recorded.At(batch).frame.fields[0].integers == frame_index));
}

void CheckHandPoseRequestColumns(const RecordedRequests& recorded) {
  const auto& frame = recorded.At(0).frame;
  REQUIRE((frame.fields.size() == 3));
  REQUIRE((frame.fields[0].name == "frame_index"));
  REQUIRE((frame.fields[0].type == AlgorithmFieldType::INT64));
  REQUIRE((frame.fields[1].name == "log_time_ns"));
  REQUIRE((frame.fields[2].name == "data"));
  REQUIRE((frame.fields[2].type == AlgorithmFieldType::BLOB));
  REQUIRE((frame.fields[2].strings[0] == "frame"));
  CheckHandPoseRequestBatch(recorded, 0, {0, 1, 2, 3, 4, 5, 6, 7});
  CheckHandPoseRequestBatch(recorded, 1, {8, 9, 10, 11, 12, 13, 14, 15});
  CheckHandPoseRequestBatch(recorded, 2, {16, 17, 18, 19});
  REQUIRE((frame.fields[1].integers[0] == 1000));
}

AlgorithmFrame EmptyAnswer(const AlgorithmJobSpec& spec) {
  AlgorithmFrame frame;
  for (const auto& column : spec.outputs) {
    frame.Add(column.name, column.wire_type);
  }
  return frame;
}

AlgorithmField& FieldOf(AlgorithmFrame& frame, const std::string& name) {
  for (auto& field : frame.fields) {
    if (field.name == name) {
      return field;
    }
  }
  throw std::runtime_error("the answer frame carries no field " + name);
}

::hyleon::testing::MockGatewayAnswer HandPoseAnswer(const std::string& body) {
  const auto request = DecodeAlgorithmMessage(body);
  const std::string job = "hand-pose";
  const auto& spec = duckdb::hyleon::functions::algorithm::AlgorithmSpecFor(job);
  AlgorithmMessage answer;
  answer.frame = EmptyAnswer(spec);
  const auto frames = request.frame.RowCount();
  auto& frame_index = FieldOf(answer.frame, "frame_index");
  auto& log_time = FieldOf(answer.frame, "log_time_ns");
  auto& hand = FieldOf(answer.frame, "hand");
  auto& keypoint = FieldOf(answer.frame, "keypoint_index");
  auto& x = FieldOf(answer.frame, "x");
  auto& y = FieldOf(answer.frame, "y");
  auto& z = FieldOf(answer.frame, "z");
  auto& u = FieldOf(answer.frame, "u");
  auto& v = FieldOf(answer.frame, "v");
  auto& score = FieldOf(answer.frame, "score");
  auto& valid = FieldOf(answer.frame, "valid");
  const auto* request_index = request.frame.Find("frame_index");
  const auto* request_time = request.frame.Find("log_time_ns");
  for (duckdb::idx_t row = 0; row < frames; row++) {
    for (const bool right : {false, true}) {
      frame_index.integers.push_back(request_index->integers[row]);
      log_time.integers.push_back(request_time->integers[row]);
      hand.strings.push_back(right ? "right" : "left");
      keypoint.integers.push_back(static_cast<int64_t>(row));
      x.doubles.push_back(1.5);
      y.doubles.push_back(-2.5);
      z.doubles.push_back(3.0);
      u.doubles.push_back(4.0);
      v.doubles.push_back(5.0);
      score.doubles.push_back(0.75);
      valid.booleans.push_back(right ? 0 : 1);
    }
  }
  return {200, EncodeAlgorithmMessage(answer)};
}

::hyleon::testing::MockGatewayAnswer StereoDepthAnswer(const std::string& body) {
  const auto request = DecodeAlgorithmMessage(body);
  const std::string job = "stereo-depth";
  const auto& spec = duckdb::hyleon::functions::algorithm::AlgorithmSpecFor(job);
  AlgorithmMessage answer;
  answer.frame = EmptyAnswer(spec);
  auto& frame_index = FieldOf(answer.frame, "frame_index");
  auto& log_time = FieldOf(answer.frame, "log_time_ns");
  auto& width = FieldOf(answer.frame, "width");
  auto& height = FieldOf(answer.frame, "height");
  auto& valid_ratio = FieldOf(answer.frame, "valid_ratio");
  auto& min_depth = FieldOf(answer.frame, "min_depth");
  auto& max_depth = FieldOf(answer.frame, "max_depth");
  auto& mean_depth = FieldOf(answer.frame, "mean_depth");
  auto& payload = FieldOf(answer.frame, "payload");
  const auto* request_index = request.frame.Find("frame_index");
  const auto* request_time = request.frame.Find("log_time_ns");
  for (duckdb::idx_t row = 0; row < request.frame.RowCount(); row++) {
    frame_index.integers.push_back(request_index->integers[row]);
    log_time.integers.push_back(request_time->integers[row]);
    width.integers.push_back(960);
    height.integers.push_back(600);
    valid_ratio.doubles.push_back(0.5 * static_cast<double>(row + 1));
    min_depth.doubles.push_back(0.1);
    max_depth.doubles.push_back(20.0);
    mean_depth.doubles.push_back(2.5);
    payload.strings.push_back(std::string("depth-bytes"));
  }
  return {200, EncodeAlgorithmMessage(answer)};
}

::hyleon::testing::MockGatewayAnswer GenericAnswer(const std::string& body) {
  const auto request = DecodeAlgorithmMessage(body);
  AlgorithmMessage answer;
  answer.frame.Add("name", AlgorithmFieldType::STRING);
  answer.frame.Add("kind", AlgorithmFieldType::STRING);
  answer.frame.Add("value", AlgorithmFieldType::STRING);
  answer.frame.Add("blob", AlgorithmFieldType::BLOB);
  const auto* name = request.frame.Find("name");
  const auto* value = request.frame.Find("value");
  const auto* blob = request.frame.Find("blob");
  for (duckdb::idx_t row = 0; row < request.frame.RowCount(); row++) {
    answer.frame.fields[0].strings.push_back(name->strings[row]);
    answer.frame.fields[1].strings.push_back("table");
    answer.frame.fields[2].strings.push_back(value->strings[row]);
    answer.frame.fields[3].strings.push_back(blob->strings[row]);
  }
  return {200, EncodeAlgorithmMessage(answer)};
}

std::string PackU16(uint16_t value) {
  std::string packed;
  ::hyleon::common::bytes::WriteLittleEndian(packed, value, 2);
  return packed;
}

std::string PackU32(uint32_t value) {
  std::string packed;
  ::hyleon::common::bytes::WriteLittleEndian(packed, value, 4);
  return packed;
}

std::string PackU64(uint64_t value) {
  std::string packed;
  ::hyleon::common::bytes::WriteLittleEndian(packed, value, 8);
  return packed;
}

struct RawField {
  std::string name = "data";
  duckdb::hyleon::functions::algorithm::AlgorithmFieldType type =
      duckdb::hyleon::functions::algorithm::AlgorithmFieldType::STRING;
  uint64_t rows = 0;
  std::string body;
};

std::string RawFieldBytes(const RawField& field) {
  std::string encoded = PackU16(static_cast<uint16_t>(field.name.size()));
  encoded += field.name;
  encoded.push_back(static_cast<char>(static_cast<uint8_t>(field.type)));
  encoded += PackU64(field.rows);
  encoded += field.body;
  return encoded;
}

std::string RawFrame(const std::vector<RawField>& fields, const std::string& params = "{}") {
  std::string encoded = "SKA1";
  encoded += PackU32(static_cast<uint32_t>(params.size()));
  encoded += params;
  encoded += PackU32(static_cast<uint32_t>(fields.size()));
  for (const auto& field : fields) {
    encoded += RawFieldBytes(field);
  }
  return encoded;
}

std::string MessageOf(const duckdb::InvalidInputException& error) {
  std::string whole = error.what();
  const std::string prefix = R"({"exception_type":"Invalid Input","exception_message":")";
  const auto end = whole.rfind('"');
  if (whole.starts_with(prefix) && end >= prefix.size()) {
    return whole.substr(prefix.size(), end - prefix.size());
  }
  return whole;
}

std::string DecodeError(const std::string& encoded) {
  try {
    DecodeAlgorithmMessage(encoded);
  } catch (const duckdb::InvalidInputException& error) {
    return MessageOf(error);
  }
  return {};
}

std::string EncodeError(
    const AlgorithmMessage& message,
    uint32_t max_row_bytes = duckdb::hyleon::functions::algorithm::kAlgorithmMaxRowBytes) {
  try {
    EncodeAlgorithmMessage(message, max_row_bytes);
  } catch (const duckdb::InvalidInputException& error) {
    return MessageOf(error);
  }
  return {};
}

std::string HandPoseCall(const std::string& params) {
  return "SELECT * FROM execute_job('hand-pose', '" + params +
         "', (SELECT i AS frame_index, 1000 + i AS log_time_ns, 'frame'::BLOB AS data "
         "FROM range(20) AS frames(i)))";
}

std::string ErrorOf(GatewaySession& session, const std::string& sql) {
  auto result = session.Query(sql);
  return result->HasError() ? result->GetError() : std::string();
}

void CheckHandPoseRows(const std::vector<std::vector<std::string>>& rows) {
  REQUIRE((rows.size() == 40));
  REQUIRE((rows.front().size() == 11));
  REQUIRE((rows.front()[0] == "0"));
  REQUIRE((rows.front()[1] == "1000"));
  REQUIRE((rows.front()[2] == "left"));
  REQUIRE((rows.front()[4] == "1.5"));
  REQUIRE((rows.front()[10] == "true"));
  REQUIRE((rows[1][2] == "right"));
  REQUIRE((rows[1][10] == "false"));
}

void CheckStereoDepthRows(const std::vector<std::vector<std::string>>& rows) {
  REQUIRE((rows.size() == 3));
  REQUIRE((rows.front().size() == 9));
  REQUIRE((rows[0][0] == "0"));
  REQUIRE((rows[0][1] == "100"));
  REQUIRE((rows[0][2] == "960"));
  REQUIRE((rows[0][3] == "600"));
  REQUIRE((rows[0][4] == "0.5"));
  REQUIRE((rows[0][8] == "depth-bytes"));
  REQUIRE((rows[2][4] == "1.5"));
}

void CheckStereoDepthRequest(const RecordedRequests& recorded) {
  const auto request = recorded.At(0);
  REQUIRE((request.frame.fields.size() == 5));
  REQUIRE((request.frame.RowCount() == 3));
  REQUIRE((request.frame.Find("left")->strings[0] == "left-frame"));
  REQUIRE((request.frame.Find("right")->strings[2] == "right-frame"));
  REQUIRE((request.frame.Find("intrinsics")->type == AlgorithmFieldType::STRING));
  REQUIRE((request.frame.Find("intrinsics")->strings[0] == R"({"fx":100})"));
}

void CheckOneStereoDepthRow(const std::vector<std::string>& row, size_t index) {
  REQUIRE((row.size() == 9));
  REQUIRE((row[0] == std::to_string(index)));
  REQUIRE((row[2] == "960"));
  REQUIRE((row[3] == "600"));
  REQUIRE((row[4] == duckdb::Value::DOUBLE(0.5 * static_cast<double>(index + 1)).ToString()));
  REQUIRE((row[8] == "depth-bytes"));
}

}

TEST_CASE("an SKA1 message survives a round trip", "[execute_job]") {
  AlgorithmMessage message;
  message.params = R"({"episode_id":"ep-1"})";
  auto& frame = message.frame;
  auto& index = frame.Add("frame_index", AlgorithmFieldType::INT64);
  index.integers = {7, 8};
  auto& x = frame.Add("x", AlgorithmFieldType::DOUBLE);
  x.doubles = {1.5, -2.25};
  auto& hand = frame.Add("hand", AlgorithmFieldType::STRING);
  hand.strings = {"left", "right"};
  auto& payload = frame.Add("payload", AlgorithmFieldType::BLOB);
  payload.strings = {std::string("\x00\x01\x02", 3), std::string()};
  auto& valid = frame.Add("valid", AlgorithmFieldType::BOOLEAN);
  valid.booleans = {1, 0};

  const auto decoded = DecodeAlgorithmMessage(EncodeAlgorithmMessage(message));
  REQUIRE((decoded.params == message.params));
  REQUIRE((decoded.frame.fields.size() == 5));
  REQUIRE((decoded.frame.RowCount() == 2));
  REQUIRE((decoded.frame.Find("frame_index")->integers[1] == 8));
  REQUIRE((decoded.frame.Find("x")->doubles[1] == -2.25));
  REQUIRE((decoded.frame.Find("hand")->strings[1] == "right"));
  REQUIRE((decoded.frame.Find("payload")->strings[0] == std::string("\x00\x01\x02", 3)));
  REQUIRE((decoded.frame.Find("valid")->booleans[1] == 0));
}

TEST_CASE("the frame layout is the one the gateway contract spells out", "[execute_job]") {
  AlgorithmMessage message;
  message.params = "{}";
  auto& index = message.frame.Add("n", AlgorithmFieldType::INT64);
  index.integers = {1};

  std::string expected = "SKA1";
  ::hyleon::common::bytes::WriteU32(expected, 2);
  expected += "{}";
  ::hyleon::common::bytes::WriteU32(expected, 1);
  ::hyleon::common::bytes::WriteLittleEndian(expected, 1, 2);
  expected += "n";
  expected.push_back(1);
  ::hyleon::common::bytes::WriteU64(expected, 1);
  ::hyleon::common::bytes::WriteU64(expected, 1);
  REQUIRE((EncodeAlgorithmMessage(message) == expected));

  REQUIRE_THROWS(DecodeAlgorithmMessage("SKAX"));
  REQUIRE_THROWS(DecodeAlgorithmMessage(expected.substr(0, expected.size() - 1)));
  REQUIRE_THROWS(DecodeAlgorithmMessage(expected + "trailing"));
}

TEST_CASE("a row of more than UINT32_MAX bytes is refused instead of wrapping its length",
          "[execute_job]") {
  constexpr uint32_t past_the_bound = 16;
  AlgorithmMessage large;
  large.frame.Add("data", AlgorithmFieldType::BLOB).strings = {
      duckdb::string(past_the_bound, '\0')};
  REQUIRE(EncodeError(large, past_the_bound).empty());
  REQUIRE(EncodeError(large).empty());
  REQUIRE((EncodeError(large, past_the_bound - 1) ==
           "algorithm frame field 'data' carries a row of 16 bytes, more than the 15 a u32 length "
           "can name"));
}

TEST_CASE("a field name longer than the encoder writes is refused by the decoder",
          "[execute_job]") {
  constexpr uint16_t past_the_bound = 65535;
  constexpr size_t short_name_bytes = 4;
  constexpr size_t name_length_offset = 4 + 4 + 4;
  AlgorithmMessage message;
  message.frame.Add("data", AlgorithmFieldType::BLOB).strings = {std::string()};
  auto encoded = EncodeAlgorithmMessage(message);
  REQUIRE((encoded.substr(name_length_offset, 2) == PackU16(short_name_bytes)));
  encoded.replace(name_length_offset, 2, PackU16(past_the_bound));
  encoded.insert(name_length_offset + 2 + short_name_bytes, past_the_bound - short_name_bytes, 'n');
  REQUIRE_THROWS_AS(DecodeAlgorithmMessage(encoded), duckdb::InvalidInputException);
  REQUIRE((DecodeError(encoded) == "algorithm frame field name is 65535 bytes, at most 4096 fit"));
}

TEST_CASE("hand-pose rows are batched and expanded into keypoint rows", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  auto recorded = std::make_shared<RecordedRequests>();
  gateway.Start([recorded](const std::string& path, const std::string& body) {
    recorded->Add(path, DecodeAlgorithmMessage(body));
    return HandPoseAnswer(body);
  });
  GatewaySession session(gateway.Port());
  session.Set("algorithm_batch_rows", "8");

  const auto rows = Run(session, HandPoseCall(R"({"episode_id":"ep-1"})"));
  CheckHandPoseRows(rows);
  CheckHandPoseBatches(*recorded);
  CheckHandPoseRequestColumns(*recorded);
}

TEST_CASE("a query that projects one column still returns every answer row", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  auto recorded = std::make_shared<RecordedRequests>();
  gateway.Start([recorded](const std::string& path, const std::string& body) {
    recorded->Add(path, DecodeAlgorithmMessage(body));
    return HandPoseAnswer(body);
  });
  GatewaySession session(gateway.Port());
  session.Set("algorithm_batch_rows", "8");

  const auto rows = Run(session,
                        "SELECT frame_index FROM execute_job('hand-pose', '{}', "
                        "(SELECT i, 1000 + i, 'frame'::BLOB FROM range(20) AS frames(i)))");
  REQUIRE((rows.size() == 40));
  REQUIRE((rows.front().size() == 1));
  REQUIRE((rows.front()[0] == "0"));
  REQUIRE((recorded->Count() == 3));
}

TEST_CASE("the default request size keeps a topic down to a few job runs", "[execute_job]") {
  GatewaySession session(0);
  const auto rows = Run(session, "SELECT current_setting('algorithm_batch_rows')");
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0][0] == "512"));
}

TEST_CASE("a session option above its bound is refused before the gateway is called",
          "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  auto recorded = std::make_shared<RecordedRequests>();
  gateway.Start([recorded](const std::string& path, const std::string& body) {
    recorded->Add(path, DecodeAlgorithmMessage(body));
    return HandPoseAnswer(body);
  });
  GatewaySession session(gateway.Port());

  const std::vector<std::pair<std::string, std::string>> bounded = {
      {"algorithm_batch_rows", "65536"},
      {"algorithm_timeout_ms", "86400000"},
      {"algorithm_connect_timeout_ms", "86400000"}};
  for (const auto& [name, maximum] : bounded) {
    session.Set(name, "18446744073709551615");
    const auto error = ErrorOf(session, HandPoseCall(R"({"episode_id":"ep-1"})"));
    session.Reset(name);
    INFO("option: " << name);
    INFO("error: " << error);
    REQUIRE((error.find(name) != std::string::npos));
    REQUIRE((error.find(maximum) != std::string::npos));
  }
  REQUIRE((recorded->Count() == 0));
  REQUIRE(gateway.Paths().empty());
}

TEST_CASE("a session option of zero is refused before the gateway is called", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  auto recorded = std::make_shared<RecordedRequests>();
  gateway.Start([recorded](const std::string& path, const std::string& body) {
    recorded->Add(path, DecodeAlgorithmMessage(body));
    return HandPoseAnswer(body);
  });
  GatewaySession session(gateway.Port());

  for (const std::string& name :
       std::vector<std::string>{"algorithm_batch_rows", "algorithm_timeout_ms"}) {
    session.Set(name, "0");
    const auto error = ErrorOf(session, HandPoseCall(R"({"episode_id":"ep-1"})"));
    session.Reset(name);
    INFO("option: " << name);
    INFO("error: " << error);
    REQUIRE((error.find(name) != std::string::npos));
    REQUIRE((error.find("must be between") != std::string::npos));
    REQUIRE((error.find("0 given") != std::string::npos));
  }
  REQUIRE((recorded->Count() == 0));
  REQUIRE(gateway.Paths().empty());
}

TEST_CASE("an input of no rows makes no call and returns no rows", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  auto recorded = std::make_shared<RecordedRequests>();
  gateway.Start([recorded](const std::string& path, const std::string& body) {
    recorded->Add(path, DecodeAlgorithmMessage(body));
    return HandPoseAnswer(body);
  });
  GatewaySession session(gateway.Port());

  const auto rows = Run(session,
                        "SELECT * FROM execute_job('hand-pose', '{}', "
                        "(SELECT 1::BIGINT, 2::BIGINT, 'frame'::BLOB WHERE false))");
  REQUIRE(rows.empty());
  REQUIRE((recorded->Count() == 0));
}

TEST_CASE("stereo-depth reads five columns and returns one row per frame", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  auto recorded = std::make_shared<RecordedRequests>();
  gateway.Start([recorded](const std::string& path, const std::string& body) {
    recorded->Add(path, DecodeAlgorithmMessage(body));
    return StereoDepthAnswer(body);
  });
  GatewaySession session(gateway.Port());

  const auto rows = Run(session,
                        "SELECT * FROM execute_job('stereo-depth', '{\"native_file\":false}', "
                        "(SELECT i, 100 + i, 'left-frame'::BLOB, 'right-frame'::BLOB, "
                        "'{\"fx\":100}'::JSON FROM range(3) AS frames(i)))");
  CheckStereoDepthRows(rows);
  CheckStereoDepthRequest(*recorded);
}

TEST_CASE("a job this build does not name uses the generic schema", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  auto recorded = std::make_shared<RecordedRequests>();
  gateway.Start([recorded](const std::string& path, const std::string& body) {
    recorded->Add(path, DecodeAlgorithmMessage(body));
    return GenericAnswer(body);
  });
  GatewaySession session(gateway.Port());

  const auto rows =
      Run(session,
          "SELECT * FROM execute_job('stereo-calib', '{\"episode_id\":\"ep-9\"}', "
          "(SELECT 'calib' AS name, '{\"fx\":1}'::JSON AS value, 'bytes'::BLOB AS blob))");
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0].size() == 4));
  REQUIRE((rows[0][0] == "calib"));
  REQUIRE((rows[0][1] == "table"));
  REQUIRE((rows[0][2] == R"({"fx":1})"));
  REQUIRE((rows[0][3] == "bytes"));
  REQUIRE((recorded->PathAt(0) == "/v1/run/stereo-calib"));
  REQUIRE((recorded->At(0).frame.fields.size() == 3));
  REQUIRE((recorded->At(0).frame.Find("value")->type == AlgorithmFieldType::STRING));
}

TEST_CASE("a gateway refusal is an error that names its message", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start(500, R"({"status":"error","message":"episode unknown"})");
  GatewaySession session(gateway.Port());

  const auto error = ErrorOf(session, HandPoseCall("{}"));
  REQUIRE((error.find("HTTP 500") != std::string::npos));
  REQUIRE((error.find("episode unknown") != std::string::npos));
}

TEST_CASE("a gateway refusal with a malformed body names the parse error", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start(500, R"({"status":"error","message":)");
  GatewaySession session(gateway.Port());

  const auto error = ErrorOf(session, HandPoseCall("{}"));
  INFO("error: " << error);
  REQUIRE((error.find("HTTP 500") != std::string::npos));
  REQUIRE((error.find("the refusal body is not valid JSON") != std::string::npos));
  REQUIRE((error.find("at byte") != std::string::npos));
}

TEST_CASE("an answer that is not a frame is an error", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start(200, "this is not a frame");
  GatewaySession session(gateway.Port());

  const auto error = ErrorOf(session, HandPoseCall("{}"));
  REQUIRE((error.find("SKA1") != std::string::npos));
}

TEST_CASE("an answer that leaves a column out is an error", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start([](const std::string&, const std::string&) {
    AlgorithmMessage answer;
    answer.frame.Add("frame_index", AlgorithmFieldType::INT64);
    answer.frame.Add("log_time_ns", AlgorithmFieldType::INT64);
    answer.frame.fields[0].integers.push_back(0);
    answer.frame.fields[1].integers.push_back(0);
    return ::hyleon::testing::MockGatewayAnswer{200, EncodeAlgorithmMessage(answer)};
  });
  GatewaySession session(gateway.Port());

  const auto error = ErrorOf(session, HandPoseCall("{}"));
  REQUIRE((error.find("hand") != std::string::npos));
}

TEST_CASE("a call that outruns the timeout is an error", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start(200, R"({"status":"ok"})", 1500);
  GatewaySession session(gateway.Port());
  session.Set("algorithm_timeout_ms", "200");

  const auto error = ErrorOf(session, HandPoseCall("{}"));
  REQUIRE((error.find("failed") != std::string::npos));
}

TEST_CASE("an input table that does not match the job is refused", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start(200, "");
  GatewaySession session(gateway.Port());

  const auto error = ErrorOf(session,
                             "SELECT * FROM execute_job('hand-pose', '{}', "
                             "(SELECT 1::BIGINT AS frame_index, 2::BIGINT AS log_time_ns))");
  REQUIRE((error.find("input columns") != std::string::npos));
  REQUIRE((error.find("data") != std::string::npos));

  const auto mistyped = ErrorOf(session,
                                "SELECT * FROM execute_job('hand-pose', '{}', "
                                "(SELECT 'a' AS frame_index, 2::BIGINT AS log_time_ns, "
                                "'frame'::BLOB AS data))");
  REQUIRE((mistyped.find("BIGINT") != std::string::npos));
}

TEST_CASE("a NULL input value is refused", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start(200, "");
  GatewaySession session(gateway.Port());

  const auto error = ErrorOf(session,
                             "SELECT * FROM execute_job('hand-pose', '{}', "
                             "(SELECT 1::BIGINT AS frame_index, 2::BIGINT AS log_time_ns, "
                             "NULL::BLOB AS data))");
  REQUIRE((error.find("NULL") != std::string::npos));
}

TEST_CASE("job_fingerprint hashes the version and the arguments", "[execute_job]") {
  GatewaySession session(0);

  const auto rows = Run(session,
                        "SELECT job_fingerprint('V3.2', "
                        "'--algorithm-config configs/orbslam3_stereo.yaml')");
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0][0] == "a058524c9eb2"));

  const auto other = Run(session, "SELECT job_fingerprint('v1', '--foo')");
  REQUIRE((other[0][0] == "5c8c5686bc3c"));

  const auto missing = Run(session, "SELECT job_fingerprint(NULL, '--foo') IS NULL");
  REQUIRE((missing[0][0] == "true"));
}

TEST_CASE("job_fingerprint keeps a distinct value in every row of a chunk", "[execute_job]") {
  GatewaySession session(0);

  const auto rows = Run(session,
                        "SELECT i, job_fingerprint(i::VARCHAR, 'v' || i::VARCHAR) "
                        "FROM range(5) t(i) ORDER BY i");
  REQUIRE((rows.size() == 5));
  for (size_t index = 0; index < rows.size(); index++) {
    INFO(index);
    REQUIRE((rows[index][0] == std::to_string(index)));
    REQUIRE((rows[index][1].size() == 12));
    REQUIRE((rows[index][1] != rows[0][1] || index == 0));
  }
}

TEST_CASE("job_fingerprint pads nothing and keeps every row of a chunk apart", "[execute_job]") {
  GatewaySession session(0);

  const auto distinct = Run(session,
                            "SELECT count(DISTINCT f), min(len(f)), max(len(f)) FROM (SELECT "
                            "job_fingerprint(i::VARCHAR || 'x', i::VARCHAR || 'y') AS f FROM "
                            "range(2000) t(i)) q");
  REQUIRE((distinct[0][0] == "2000"));
  REQUIRE((distinct[0][1] == "12"));
  REQUIRE((distinct[0][2] == "12"));
}

TEST_CASE("hand-pose rows survive one request wider than an output chunk", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start([](const std::string&, const std::string& body) { return HandPoseAnswer(body); });
  GatewaySession session(gateway.Port());
  session.Set("algorithm_batch_rows", "1000");

  const auto rows = Run(session,
                        "SELECT count(*), count(DISTINCT frame_index), count(DISTINCT hand) FROM "
                        "execute_job('hand-pose', '{}', (SELECT i AS frame_index, 1000 + i AS "
                        "log_time_ns, 'frame'::BLOB AS data FROM range(20) AS frames(i)))");
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0][0] == "40"));
  REQUIRE((rows[0][1] == "20"));
  REQUIRE((rows[0][2] == "2"));
  REQUIRE((gateway.Paths().size() == 1));

  CheckHandPoseRows(Run(session, HandPoseCall("{}")));
}

TEST_CASE("hand-pose rows survive one request per output row", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start([](const std::string&, const std::string& body) { return HandPoseAnswer(body); });
  GatewaySession session(gateway.Port());
  session.Set("algorithm_batch_rows", "5");

  const auto rows =
      Run(session,
          "SELECT count(*), count(DISTINCT frame_index), count(DISTINCT keypoint_index) "
          "FROM execute_job('hand-pose', '{}', (SELECT i AS frame_index, 1000 + i AS "
          "log_time_ns, 'frame'::BLOB AS data FROM range(20) AS frames(i)))");
  REQUIRE((rows.size() == 1));
  REQUIRE((rows[0][0] == "40"));
  REQUIRE((rows[0][1] == "20"));
  REQUIRE((rows[0][2] == "5"));
  REQUIRE((gateway.Paths().size() == 4));
}

TEST_CASE("execute_job writes every column of a nine column answer", "[execute_job]") {
  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start(
      [](const std::string&, const std::string& body) { return StereoDepthAnswer(body); });
  GatewaySession session(gateway.Port());

  const auto rows = Run(session,
                        "SELECT * FROM execute_job('stereo-depth', '{\"native_file\":false}', "
                        "(SELECT i, 100 + i, 'left-frame'::BLOB, 'right-frame'::BLOB, "
                        "'{\"fx\":100}'::JSON FROM range(20) AS frames(i))) ORDER BY frame_index");
  REQUIRE((rows.size() == 20));
  for (size_t index = 0; index < rows.size(); index++) {
    CheckOneStereoDepthRow(rows[index], index);
  }
}

TEST_CASE("the encoder and the decoder prescribe the same four frame bounds", "[execute_job]") {
  using namespace duckdb::hyleon::functions::algorithm;

  AlgorithmMessage wide_params;
  wide_params.params = std::string(kAlgorithmMaxParamsBytes + 1, 'p');
  REQUIRE((EncodeError(wide_params) == "algorithm params are 1048577 bytes, at most 1048576 fit"));
  REQUIRE((DecodeError(RawFrame({}, wide_params.params).substr(0, 4 + 4)) ==
           "algorithm message claims 1048577 params bytes, at most 1048576 fit"));

  AlgorithmMessage wide_frame;
  for (uint32_t index = 0; index <= kAlgorithmMaxFields; index++) {
    wide_frame.frame.Add("c" + std::to_string(index), AlgorithmFieldType::INT64);
  }
  REQUIRE((EncodeError(wide_frame) == "algorithm frame carries 4097 fields, at most 4096 fit"));
  REQUIRE((DecodeError("SKA1" + PackU32(0) + PackU32(kAlgorithmMaxFields + 1)) ==
           "algorithm frame claims 4097 fields, at most 4096 fit"));

  const std::string long_name(kAlgorithmMaxNameBytes + 1, 'n');
  AlgorithmMessage wide_name;
  wide_name.frame.Add(long_name, AlgorithmFieldType::INT64);
  const auto encoder_refusal = EncodeError(wide_name);
  REQUIRE((encoder_refusal.starts_with("algorithm frame field name 'nnnn")));
  REQUIRE((encoder_refusal.ends_with("nnnn' is longer than 4096 bytes")));
  REQUIRE((DecodeError(RawFrame({{long_name, AlgorithmFieldType::INT64, 0, std::string()}})) ==
           "algorithm frame field name is 4097 bytes, at most 4096 fit"));

  AlgorithmMessage long_row;
  long_row.frame.Add("data", AlgorithmFieldType::BLOB).strings = {
      duckdb::string(kAlgorithmMaxRowBytes + 1, '\0')};
  REQUIRE((EncodeError(long_row) ==
           "algorithm frame field 'data' carries a row of 1048577 bytes, more than the 1048576 a "
           "u32 length can name"));
  REQUIRE((DecodeError(RawFrame(
               {{"data", AlgorithmFieldType::BLOB, 1, PackU32(kAlgorithmMaxRowBytes + 1)}})) ==
           "algorithm frame field 'data' row 0 is 1048577 bytes, more than the 1048576 a row may "
           "carry"));

  REQUIRE((kAlgorithmMaxRowBytes < std::numeric_limits<uint32_t>::max()));
  REQUIRE((kAlgorithmMaxParamsBytes == 1048576));
  REQUIRE((kAlgorithmMaxFields == 4096));
  REQUIRE((kAlgorithmMaxNameBytes == 4096));
}

TEST_CASE("a claimed row count is bounded before the decoder reserves anything", "[execute_job]") {
  using duckdb::hyleon::functions::algorithm::kAlgorithmMaxRowBytes;

  struct Case {
    AlgorithmFieldType type;
    uint64_t min_row_bytes;
  };
  const std::vector<Case> types = {{AlgorithmFieldType::INT64, 8},
                                   {AlgorithmFieldType::DOUBLE, 8},
                                   {AlgorithmFieldType::STRING, 4},
                                   {AlgorithmFieldType::BLOB, 4},
                                   {AlgorithmFieldType::BOOLEAN, 1}};

  for (const auto& entry : types) {
    INFO("field type: " << static_cast<unsigned>(entry.type));
    const uint64_t absolute = kAlgorithmMaxRowBytes / entry.min_row_bytes;
    REQUIRE((absolute * entry.min_row_bytes <= kAlgorithmMaxRowBytes));

    const uint64_t room_in_the_body = 8;
    const RawField too_many_for_the_body{"data", entry.type, absolute,
                                         std::string(static_cast<size_t>(room_in_the_body), '\0')};
    const auto body_error = DecodeError(RawFrame({too_many_for_the_body}));
    INFO("body error: " << body_error);
    REQUIRE((body_error.find("claims " + std::to_string(absolute) + " rows, more than the " +
                             std::to_string(room_in_the_body / entry.min_row_bytes) +
                             " rows with room here") != std::string::npos));

    const RawField past_the_bound{"data", entry.type, absolute + 1, std::string()};
    const auto error = DecodeError(RawFrame({past_the_bound}));
    INFO("error: " << error);
    REQUIRE((error.find("claims " + std::to_string(absolute + 1) + " rows") != std::string::npos));
    REQUIRE((error.find("more than the") != std::string::npos));
  }

  for (const auto& entry : types) {
    INFO("field type: " << static_cast<unsigned>(entry.type));
    const RawField field{"data", entry.type, UINT64_MAX, std::string()};
    const auto error = DecodeError(RawFrame({field}));
    REQUIRE((error.find("claims 18446744073709551615 rows") != std::string::npos));
    REQUIRE((error.find("more than the") != std::string::npos));
  }

  REQUIRE(
      (DecodeError(RawFrame({{"data", AlgorithmFieldType::STRING, 4, std::string(13, '\0')}})) ==
       "algorithm frame field 'data' claims 4 rows, more than the 3 rows with room here"));
}

TEST_CASE("RowCount reports the decoded frame row count", "[execute_job]") {
  const AlgorithmFrame empty;
  REQUIRE((empty.RowCount() == 0));

  AlgorithmMessage message;
  message.frame.Add("n", AlgorithmFieldType::INT64).integers.assign(4, 0);
  const auto decoded = DecodeAlgorithmMessage(EncodeAlgorithmMessage(message));
  REQUIRE((decoded.frame.RowCount() == 4));
}

TEST_CASE("a gateway answer that overruns a frame bound is refused", "[execute_job]") {
  using duckdb::hyleon::functions::algorithm::kAlgorithmMaxRowBytes;

  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start([](const std::string&, const std::string&) {
    return ::hyleon::testing::MockGatewayAnswer{
        200, RawFrame({{"hand", AlgorithmFieldType::STRING, kAlgorithmMaxRowBytes / 4 + 1,
                        std::string(size_t{256} * 1024U, '\0')}})};
  });
  GatewaySession session(gateway.Port());

  const auto error = ErrorOf(session, HandPoseCall("{}"));
  REQUIRE((error.find("algorithm frame field 'hand' claims 262145 rows") != std::string::npos));
  REQUIRE((error.find("more than the 65536 rows with room here") != std::string::npos));
}

TEST_CASE("a gateway answer with an overlong row is refused before its bytes are copied",
          "[execute_job]") {
  using duckdb::hyleon::functions::algorithm::kAlgorithmMaxRowBytes;

  ::hyleon::testing::MockAlgorithmGateway gateway;
  gateway.Start([](const std::string&, const std::string&) {
    return ::hyleon::testing::MockGatewayAnswer{
        200,
        RawFrame({{"hand", AlgorithmFieldType::STRING, 1, PackU32(kAlgorithmMaxRowBytes + 1)}})};
  });
  GatewaySession session(gateway.Port());

  const auto error = ErrorOf(session, HandPoseCall("{}"));
  REQUIRE((error.find("algorithm frame field 'hand' row 0 is 1048577 bytes") != std::string::npos));
  REQUIRE((error.find("more than the 1048576 a row may carry") != std::string::npos));
}
