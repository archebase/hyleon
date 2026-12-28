#include "catch.hpp"

#include <cctype>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "pgwire/security_observability.hpp"

namespace {

using hyleon::pgwire::LogAuthEvent;
using hyleon::pgwire::LogAuthorizationDenied;
using hyleon::pgwire::LogMetadataStartup;
using hyleon::pgwire::LogOwnerTransfer;
using hyleon::pgwire::LogPrivilegeEvent;
using hyleon::pgwire::LogRoleEvent;
using hyleon::pgwire::LogRoleMembershipEvent;
using hyleon::pgwire::RecordAclQuerySeconds;
using hyleon::pgwire::RecordAuthFailure;
using hyleon::pgwire::RecordAuthSuccess;
using hyleon::pgwire::RecordConnectionClose;
using hyleon::pgwire::RecordConnectionOpen;
using hyleon::pgwire::RedactSqlForLog;
using hyleon::pgwire::ResetSecurityObservabilityForTests;
using hyleon::pgwire::SecurityCounts;
using hyleon::pgwire::SecurityMetricRow;
using hyleon::pgwire::SecurityMetricsSnapshot;
using hyleon::pgwire::SetSecurityCountsProvider;

class StderrCapture {
public:
  StderrCapture() : previous_(std::cerr.rdbuf(stream_.rdbuf())) {}
  ~StderrCapture() {
    std::cerr.rdbuf(previous_);
  }
  StderrCapture(const StderrCapture&) = delete;
  StderrCapture& operator=(const StderrCapture&) = delete;
  StderrCapture(StderrCapture&&) = delete;
  StderrCapture& operator=(StderrCapture&&) = delete;

  std::string Text() {
    return stream_.str();
  }

private:
  std::ostringstream stream_;
  std::streambuf* previous_;
};

void Require(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string ReadJsonString(std::string_view text, std::size_t& position) {
  Require(position < text.size() && text[position] == '"', "expected a json string");
  position++;
  std::string value;
  while (position < text.size()) {
    const char current = text[position++];
    if (current == '"') {
      return value;
    }
    if (current != '\\') {
      value.push_back(current);
      continue;
    }
    Require(position < text.size(), "unterminated json escape");
    const char escaped = text[position++];
    switch (escaped) {
      case '"':
      case '\\':
      case '/':
        value.push_back(escaped);
        break;
      case 'b':
        value.push_back('\b');
        break;
      case 'f':
        value.push_back('\f');
        break;
      case 'n':
        value.push_back('\n');
        break;
      case 'r':
        value.push_back('\r');
        break;
      case 't':
        value.push_back('\t');
        break;
      default:
        throw std::runtime_error("unsupported json escape");
    }
  }
  throw std::runtime_error("unterminated json string");
}

bool IsJsonNumber(std::string_view token) {
  if (token.empty()) {
    return false;
  }
  std::size_t index = 0;
  if (token[index] == '-') {
    index++;
  }
  if (index >= token.size()) {
    return false;
  }
  if (token[index] == '0') {
    index++;
  } else {
    if (token[index] < '1' || token[index] > '9') {
      return false;
    }
    while (index < token.size() && std::isdigit(static_cast<unsigned char>(token[index])) != 0) {
      index++;
    }
  }
  if (index < token.size() && token[index] == '.') {
    index++;
    if (index >= token.size()) {
      return false;
    }
    while (index < token.size() && std::isdigit(static_cast<unsigned char>(token[index])) != 0) {
      index++;
    }
  }
  if (index < token.size() && (token[index] == 'e' || token[index] == 'E')) {
    index++;
    if (index < token.size() && (token[index] == '+' || token[index] == '-')) {
      index++;
    }
    if (index >= token.size()) {
      return false;
    }
    while (index < token.size() && std::isdigit(static_cast<unsigned char>(token[index])) != 0) {
      index++;
    }
  }
  return index == token.size();
}

std::map<std::string, std::string> ParseFlatJson(std::string_view text) {
  std::map<std::string, std::string> fields;
  std::size_t position = 0;
  while (position < text.size() && std::isspace(static_cast<unsigned char>(text[position])) != 0) {
    position++;
  }
  Require(position < text.size() && text[position] == '{', "expected a json object");
  position++;
  while (position < text.size()) {
    while (position < text.size() &&
           std::isspace(static_cast<unsigned char>(text[position])) != 0) {
      position++;
    }
    Require(position < text.size(), "unexpected end of json");
    if (text[position] == '}') {
      position++;
      break;
    }
    const std::string key = ReadJsonString(text, position);
    while (position < text.size() &&
           std::isspace(static_cast<unsigned char>(text[position])) != 0) {
      position++;
    }
    Require(position < text.size() && text[position] == ':', "expected a json colon");
    position++;
    while (position < text.size() &&
           std::isspace(static_cast<unsigned char>(text[position])) != 0) {
      position++;
    }
    Require(position < text.size(), "missing json value");
    std::string value;
    if (text[position] == '"') {
      value = ReadJsonString(text, position);
    } else {
      const std::size_t start = position;
      while (position < text.size() && text[position] != ',' && text[position] != '}') {
        position++;
      }
      value = std::string(text.substr(start, position - start));
      while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())) != 0) {
        value.pop_back();
      }
      Require(value == "true" || value == "false" || value == "null" || IsJsonNumber(value),
              "invalid json value");
    }
    Require(fields.emplace(key, value).second, "duplicate json field");
    while (position < text.size() &&
           std::isspace(static_cast<unsigned char>(text[position])) != 0) {
      position++;
    }
    Require(position < text.size(), "unterminated json object");
    if (text[position] == ',') {
      position++;
      continue;
    }
    Require(text[position] == '}', "expected a json object end");
    position++;
    break;
  }
  while (position < text.size() && std::isspace(static_cast<unsigned char>(text[position])) != 0) {
    position++;
  }
  Require(position == text.size(), "trailing json content");
  return fields;
}

std::vector<std::map<std::string, std::string>> ParseLogLines(const std::string& output) {
  std::vector<std::map<std::string, std::string>> entries;
  std::size_t start = 0;
  while (start < output.size()) {
    const auto end = output.find('\n', start);
    const std::string line = output.substr(start, end == std::string::npos ? end : end - start);
    if (!line.empty()) {
      Require(line.rfind("hyleon-server: ", 0) == 0, "missing server log prefix");
      entries.push_back(ParseFlatJson(std::string_view(line).substr(14)));
    }
    if (end == std::string::npos) {
      break;
    }
    start = end + 1;
  }
  return entries;
}

const SecurityMetricRow* FindMetric(const std::vector<SecurityMetricRow>& rows,
                                    std::string_view metric, std::string_view details = {}) {
  for (const auto& row : rows) {
    if (row.metric == metric &&
        (details.empty() || row.details.find(details) != std::string::npos)) {
      return &row;
    }
  }
  return nullptr;
}

}

TEST_CASE("security auth events emit structured json fields", "[pgwire_security_observability]") {
  ResetSecurityObservabilityForTests();
  std::string output;
  {
    StderrCapture capture;
    LogAuthEvent(true, "reader", "trust", "127.0.0.1:54321", "00000");
    LogAuthEvent(false, "reader", "scram-sha-256", "127.0.0.1:54322", "28P01");
    output = capture.Text();
  }
  const auto entries = ParseLogLines(output);
  REQUIRE((entries.size() == 2));
  REQUIRE((entries[0].at("event") == "auth_success"));
  REQUIRE((entries[0].at("role") == "reader"));
  REQUIRE((entries[0].at("method") == "trust"));
  REQUIRE((entries[0].at("remote") == "127.0.0.1:54321"));
  REQUIRE((entries[0].at("sqlstate") == "00000"));
  REQUIRE((entries[1].at("event") == "auth_failure"));
  REQUIRE((entries[1].at("method") == "scram-sha-256"));
  REQUIRE((entries[1].at("sqlstate") == "28P01"));
}

TEST_CASE("sql literals are redacted before logging", "[pgwire_security_observability]") {
  const std::string password = RedactSqlForLog("ALTER ROLE reader PASSWORD 'secret-value'");
  REQUIRE((password.find("secret-value") == std::string::npos));
  REQUIRE((password.find("'***'") != std::string::npos));
  const std::string dollar = RedactSqlForLog("SELECT $$hidden-value$$, $tag$other-secret$tag$");
  REQUIRE((dollar.find("hidden-value") == std::string::npos));
  REQUIRE((dollar.find("other-secret") == std::string::npos));
  REQUIRE((dollar.find("$$***$$") != std::string::npos));
  REQUIRE((dollar.find("$tag$***$tag$") != std::string::npos));
  const std::string secret =
      RedactSqlForLog("CREATE SECRET s (TYPE S3, KEY_ID 'key-id', SECRET 'top-secret')");
  REQUIRE((secret.find("top-secret") == std::string::npos));
  REQUIRE((secret.find("key-id") == std::string::npos));
  const std::string escaped = RedactSqlForLog("SELECT 'it''s secret', E'esc\\'ret'");
  REQUIRE((escaped.find("secret") == std::string::npos));
  REQUIRE((escaped.find("ret") == std::string::npos));
  std::string long_sql = "SELECT '";
  long_sql.append(400, 'x');
  long_sql += "'";
  const std::string truncated = RedactSqlForLog(long_sql);
  REQUIRE((truncated.size() <= 256));
  REQUIRE((truncated.find("xxxx") == std::string::npos));
  const std::string long_plain = RedactSqlForLog(std::string(400, 'a'));
  REQUIRE((long_plain.size() == 256));
  REQUIRE((long_plain.substr(253) == "..."));

  ResetSecurityObservabilityForTests();
  std::string output;
  {
    StderrCapture capture;
    LogAuthorizationDenied("analyst", "table", 7, "SELECT",
                           "SELECT * FROM t WHERE p = 'secret' AND q = $$hidden$$");
    output = capture.Text();
  }
  const auto entries = ParseLogLines(output);
  REQUIRE((entries.size() == 1));
  REQUIRE((entries[0].at("event") == "authorization_denied"));
  REQUIRE((entries[0].at("role") == "analyst"));
  REQUIRE((entries[0].at("object_type") == "table"));
  REQUIRE((entries[0].at("object_id") == "7"));
  REQUIRE((entries[0].at("privilege") == "SELECT"));
  REQUIRE((entries[0].at("sqlstate") == "42501"));
  REQUIRE((entries[0].at("statement").find("secret") == std::string::npos));
  REQUIRE((entries[0].at("statement").find("hidden") == std::string::npos));
}

TEST_CASE("role privilege and owner events emit structured json fields",
          "[pgwire_security_observability]") {
  ResetSecurityObservabilityForTests();
  std::string output;
  {
    StderrCapture capture;
    LogRoleEvent("role_create", "bootstrap", "admin");
    LogRoleMembershipEvent("role_grant", "admin", "group_role", "member_role", 42);
    LogPrivilegeEvent("privilege_grant", "owner", "analyst", "table", 9, "SELECT", 11);
    LogOwnerTransfer("admin", "schema", 3, "next_owner");
    output = capture.Text();
  }
  const auto entries = ParseLogLines(output);
  REQUIRE((entries.size() == 4));
  REQUIRE((entries[0].at("event") == "role_create"));
  REQUIRE((entries[0].at("actor") == "bootstrap"));
  REQUIRE((entries[0].at("role") == "admin"));
  REQUIRE((entries[1].at("event") == "role_grant"));
  REQUIRE((entries[1].at("role") == "group_role"));
  REQUIRE((entries[1].at("member") == "member_role"));
  REQUIRE((entries[1].at("grantor_id") == "42"));
  REQUIRE((entries[2].at("event") == "privilege_grant"));
  REQUIRE((entries[2].at("grantee") == "analyst"));
  REQUIRE((entries[2].at("object_type") == "table"));
  REQUIRE((entries[2].at("object_id") == "9"));
  REQUIRE((entries[2].at("privilege") == "SELECT"));
  REQUIRE((entries[2].at("grantor_id") == "11"));
  REQUIRE((entries[3].at("event") == "owner_transfer"));
  REQUIRE((entries[3].at("object_type") == "schema"));
  REQUIRE((entries[3].at("object_id") == "3"));
  REQUIRE((entries[3].at("owner") == "next_owner"));
}

TEST_CASE("security metrics expose counters histograms gauges and connections",
          "[pgwire_security_observability]") {
  ResetSecurityObservabilityForTests();
  RecordAuthSuccess();
  RecordAuthSuccess();
  RecordAuthFailure();
  RecordConnectionOpen("reader");
  RecordConnectionOpen("reader");
  RecordConnectionOpen("admin");
  RecordConnectionClose("reader");
  RecordAclQuerySeconds(0.25);
  RecordAclQuerySeconds(0.75);
  SetSecurityCountsProvider([]() { return SecurityCounts{3, 4, 5}; });
  auto rows = SecurityMetricsSnapshot();
  const auto* auth_successes = FindMetric(rows, "auth_successes");
  REQUIRE(auth_successes != nullptr);
  REQUIRE((auth_successes->kind == "counter"));
  REQUIRE((auth_successes->value == 2.0));
  const auto* auth_failures = FindMetric(rows, "auth_failures");
  REQUIRE(auth_failures != nullptr);
  REQUIRE((auth_failures->value == 1.0));
  const auto* acl = FindMetric(rows, "acl_query_seconds");
  REQUIRE(acl != nullptr);
  REQUIRE((acl->kind == "histogram"));
  REQUIRE((std::abs(acl->value - 1.0) < 1e-9));
  const auto acl_details = ParseFlatJson(acl->details);
  REQUIRE((acl_details.at("count") == "2"));
  REQUIRE((std::abs(std::stod(acl_details.at("max")) - 0.75) < 1e-9));
  const auto* roles = FindMetric(rows, "roles");
  REQUIRE(roles != nullptr);
  REQUIRE((roles->kind == "gauge"));
  REQUIRE((roles->value == 3.0));
  REQUIRE((FindMetric(rows, "role_members")->value == 4.0));
  REQUIRE((FindMetric(rows, "privileges")->value == 5.0));
  const auto* reader = FindMetric(rows, "connections_by_role", "\"role\":\"reader\"");
  REQUIRE(reader != nullptr);
  REQUIRE((reader->kind == "gauge"));
  REQUIRE((reader->value == 1.0));
  const auto* admin = FindMetric(rows, "connections_by_role", "\"role\":\"admin\"");
  REQUIRE(admin != nullptr);
  REQUIRE((admin->value == 1.0));
  const auto reader_details = ParseFlatJson(reader->details);
  REQUIRE((reader_details.at("role") == "reader"));
  SetSecurityCountsProvider(nullptr);
  ResetSecurityObservabilityForTests();
  rows = SecurityMetricsSnapshot();
  REQUIRE((FindMetric(rows, "auth_successes")->value == 0.0));
  REQUIRE((FindMetric(rows, "auth_failures")->value == 0.0));
  REQUIRE((FindMetric(rows, "authorization_denials")->value == 0.0));
  REQUIRE((FindMetric(rows, "acl_query_seconds")->value == 0.0));
  REQUIRE((FindMetric(rows, "roles")->value == 0.0));
  REQUIRE((FindMetric(rows, "role_members")->value == 0.0));
  REQUIRE((FindMetric(rows, "privileges")->value == 0.0));
  REQUIRE((FindMetric(rows, "connections_by_role") == nullptr));
}

TEST_CASE("metadata startup logs record schema versions and migrations",
          "[pgwire_security_observability]") {
  ResetSecurityObservabilityForTests();
  std::string fresh_output;
  {
    StderrCapture capture;
    LogMetadataStartup(-1, 11, true);
    fresh_output = capture.Text();
  }
  auto entries = ParseLogLines(fresh_output);
  REQUIRE((entries.size() == 1));
  REQUIRE((entries[0].at("event") == "metadata_startup"));
  REQUIRE((entries[0].at("schema_version") == "11"));
  REQUIRE((entries[0].at("previous_schema_version") == "-1"));
  REQUIRE((entries[0].at("roles_empty") == "true"));

  std::string migrated_output;
  {
    StderrCapture capture;
    LogMetadataStartup(10, 11, false);
    LogMetadataStartup(11, 11, false);
    migrated_output = capture.Text();
  }
  entries = ParseLogLines(migrated_output);
  REQUIRE((entries.size() == 3));
  REQUIRE((entries[0].at("event") == "metadata_startup"));
  REQUIRE((entries[0].at("schema_version") == "11"));
  REQUIRE((entries[0].at("previous_schema_version") == "10"));
  REQUIRE((entries[0].at("roles_empty") == "false"));
  REQUIRE((entries[1].at("event") == "metadata_migration"));
  REQUIRE((entries[1].at("from_schema_version") == "10"));
  REQUIRE((entries[1].at("to_schema_version") == "11"));
  REQUIRE((entries[1].at("roles_empty") == "false"));
  REQUIRE((entries[2].at("event") == "metadata_startup"));
  REQUIRE((entries[2].at("previous_schema_version") == "11"));
}
