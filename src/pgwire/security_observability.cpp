#include "pgwire/security_observability.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "json_support.hpp"
#include "pgwire/server_diagnostics.hpp"

namespace hyleon::pgwire {

namespace {

struct SecurityObservabilityState {
  std::uint64_t auth_failures = 0;
  std::uint64_t auth_successes = 0;
  std::uint64_t authorization_denials = 0;
  double acl_query_seconds_sum = 0.0;
  std::uint64_t acl_query_seconds_count = 0;
  double acl_query_seconds_max = 0.0;
  std::map<std::string, std::int64_t, std::less<>> connections_by_role;
  SecurityCountsProvider counts_provider;
};

std::mutex& ObservabilityMutex() {
  static std::mutex mutex;
  return mutex;
}

SecurityObservabilityState& ObservabilityState() {
  static SecurityObservabilityState state;
  return state;
}

std::mutex& LogMutex() {
  static std::mutex mutex;
  return mutex;
}

std::string Quoted(std::string_view value) {
  return duckdb::physical_ai::JsonQuote(std::string(value));
}

void EmitJsonLog(const std::vector<std::pair<std::string, std::string>>& fields) {
  const std::string json = duckdb::physical_ai::JsonObjectElements(fields);
  const std::lock_guard<std::mutex> guard(LogMutex());
  EmitServerDiagnostic(json);
}

bool IsDollarTagStart(char character) {
  return std::isalpha(static_cast<unsigned char>(character)) != 0 || character == '_';
}

bool IsDollarTagCharacter(char character) {
  return std::isalnum(static_cast<unsigned char>(character)) != 0 || character == '_';
}

std::string RedactSqlText(std::string_view sql) {
  constexpr std::size_t kMaxLength = 256;
  std::string redacted;
  redacted.reserve(std::min<std::size_t>(sql.size() + 16, kMaxLength + 8));
  std::size_t index = 0;
  while (index < sql.size()) {
    const char current = sql[index];
    if (current == '\'') {
      index++;
      while (index < sql.size()) {
        if (sql[index] == '\\' && index + 1 < sql.size()) {
          index += 2;
          continue;
        }
        if (sql[index] == '\'') {
          if (index + 1 < sql.size() && sql[index + 1] == '\'') {
            index += 2;
            continue;
          }
          index++;
          break;
        }
        index++;
      }
      redacted += "'***'";
      continue;
    }
    if (current == '$') {
      std::size_t tag_end = index + 1;
      bool valid_tag = true;
      if (tag_end < sql.size() && sql[tag_end] != '$') {
        if (!IsDollarTagStart(sql[tag_end])) {
          valid_tag = false;
        } else {
          tag_end++;
          while (tag_end < sql.size() && sql[tag_end] != '$') {
            if (!IsDollarTagCharacter(sql[tag_end])) {
              valid_tag = false;
              break;
            }
            tag_end++;
          }
        }
      }
      if (valid_tag && tag_end < sql.size() && sql[tag_end] == '$') {
        const std::string_view delimiter = sql.substr(index, tag_end - index + 1);
        const std::size_t closing = sql.find(delimiter, tag_end + 1);
        redacted.append(delimiter);
        redacted += "***";
        if (closing == std::string_view::npos) {
          index = sql.size();
        } else {
          redacted.append(delimiter);
          index = closing + delimiter.size();
        }
        continue;
      }
      redacted.push_back(current);
      index++;
      continue;
    }
    redacted.push_back(current);
    index++;
  }
  if (redacted.size() > kMaxLength) {
    redacted.resize(kMaxLength - 3);
    redacted += "...";
  }
  return redacted;
}

SecurityMetricRow CounterRow(const char* metric, std::uint64_t value) {
  SecurityMetricRow row;
  row.metric = metric;
  row.kind = "counter";
  row.value = static_cast<double>(value);
  row.details = "{}";
  return row;
}

SecurityMetricRow GaugeRow(const char* metric, std::int64_t value) {
  SecurityMetricRow row;
  row.metric = metric;
  row.kind = "gauge";
  row.value = static_cast<double>(value);
  row.details = "{}";
  return row;
}

}

void LogAuthEvent(bool success, std::string_view role, std::string_view method,
                  std::string_view remote, std::string_view sqlstate) {
  EmitJsonLog({{"event", Quoted(success ? "auth_success" : "auth_failure")},
               {"role", Quoted(role)},
               {"method", Quoted(method)},
               {"remote", Quoted(remote)},
               {"sqlstate", Quoted(sqlstate)}});
}

void LogAuthorizationDenied(std::string_view role, std::string_view object_type,
                            std::int64_t object_id, std::string_view privilege,
                            std::string_view statement) {
  EmitJsonLog({{"event", Quoted("authorization_denied")},
               {"role", Quoted(role)},
               {"object_type", Quoted(object_type)},
               {"object_id", std::to_string(object_id)},
               {"privilege", Quoted(privilege)},
               {"statement", Quoted(RedactSqlForLog(statement))},
               {"sqlstate", Quoted("42501")}});
}

void LogRoleEvent(std::string_view event, std::string_view actor, std::string_view role) {
  EmitJsonLog({{"event", Quoted(event)}, {"actor", Quoted(actor)}, {"role", Quoted(role)}});
}

void LogRoleMembershipEvent(std::string_view event, std::string_view actor, std::string_view role,
                            std::string_view member, std::int64_t grantor_id) {
  EmitJsonLog({{"event", Quoted(event)},
               {"actor", Quoted(actor)},
               {"role", Quoted(role)},
               {"member", Quoted(member)},
               {"grantor_id", std::to_string(grantor_id)}});
}

void LogPrivilegeEvent(std::string_view event, std::string_view actor, std::string_view grantee,
                       std::string_view object_type, std::int64_t object_id,
                       std::string_view privilege, std::int64_t grantor_id) {
  EmitJsonLog({{"event", Quoted(event)},
               {"actor", Quoted(actor)},
               {"grantee", Quoted(grantee)},
               {"object_type", Quoted(object_type)},
               {"object_id", std::to_string(object_id)},
               {"privilege", Quoted(privilege)},
               {"grantor_id", std::to_string(grantor_id)}});
}

void LogOwnerTransfer(std::string_view actor, std::string_view object_type, std::int64_t object_id,
                      std::string_view owner) {
  EmitJsonLog({{"event", Quoted("owner_transfer")},
               {"actor", Quoted(actor)},
               {"object_type", Quoted(object_type)},
               {"object_id", std::to_string(object_id)},
               {"owner", Quoted(owner)}});
}

void LogMetadataStartup(std::int64_t previous_version, std::int64_t current_version,
                        bool roles_empty) {
  const std::string roles_text = roles_empty ? "true" : "false";
  EmitJsonLog({{"event", Quoted("metadata_startup")},
               {"schema_version", std::to_string(current_version)},
               {"previous_schema_version", std::to_string(previous_version)},
               {"roles_empty", roles_text}});
  if (previous_version >= 0 && previous_version < current_version) {
    EmitJsonLog({{"event", Quoted("metadata_migration")},
                 {"from_schema_version", std::to_string(previous_version)},
                 {"to_schema_version", std::to_string(current_version)},
                 {"roles_empty", roles_text}});
  }
}

std::string RedactSqlForLog(std::string_view sql) {
  return RedactSqlText(sql);
}

void RecordAuthSuccess() {
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  ObservabilityState().auth_successes++;
}

void RecordAuthFailure() {
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  ObservabilityState().auth_failures++;
}

void RecordAuthorizationDenial() {
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  ObservabilityState().authorization_denials++;
}

void RecordAclQuerySeconds(double seconds) {
  const double observed = seconds < 0.0 ? 0.0 : seconds;
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  auto& state = ObservabilityState();
  state.acl_query_seconds_sum += observed;
  state.acl_query_seconds_count++;
  if (observed > state.acl_query_seconds_max) {
    state.acl_query_seconds_max = observed;
  }
}

void RecordConnectionOpen(std::string_view role) {
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  ObservabilityState().connections_by_role[std::string(role)]++;
}

void RecordConnectionClose(std::string_view role) {
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  auto& count = ObservabilityState().connections_by_role[std::string(role)];
  if (count > 0) {
    count--;
  }
}

void SetSecurityCountsProvider(SecurityCountsProvider provider) {
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  ObservabilityState().counts_provider = std::move(provider);
}

bool SecurityCountsProviderConfigured() {
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  return static_cast<bool>(ObservabilityState().counts_provider);
}

void ResetSecurityObservabilityForTests() {
  const std::lock_guard<std::mutex> guard(ObservabilityMutex());
  ObservabilityState() = SecurityObservabilityState{};
}

std::vector<SecurityMetricRow> SecurityMetricsSnapshot() {
  SecurityObservabilityState snapshot;
  {
    const std::lock_guard<std::mutex> guard(ObservabilityMutex());
    snapshot = ObservabilityState();
  }
  SecurityCounts counts;
  if (snapshot.counts_provider) {
    counts = snapshot.counts_provider();
  }
  std::vector<SecurityMetricRow> rows;
  rows.reserve(8 + snapshot.connections_by_role.size());
  rows.push_back(CounterRow("auth_failures", snapshot.auth_failures));
  rows.push_back(CounterRow("auth_successes", snapshot.auth_successes));
  rows.push_back(CounterRow("authorization_denials", snapshot.authorization_denials));
  SecurityMetricRow acl;
  acl.metric = "acl_query_seconds";
  acl.kind = "histogram";
  acl.value = snapshot.acl_query_seconds_sum;
  acl.details = duckdb::physical_ai::JsonObjectElements(
      {{"count", std::to_string(snapshot.acl_query_seconds_count)},
       {"max", duckdb::physical_ai::JsonDouble(snapshot.acl_query_seconds_max)}});
  rows.push_back(std::move(acl));
  rows.push_back(GaugeRow("roles", counts.roles));
  rows.push_back(GaugeRow("role_members", counts.role_members));
  rows.push_back(GaugeRow("privileges", counts.privileges));
  for (const auto& entry : snapshot.connections_by_role) {
    SecurityMetricRow connection;
    connection.metric = "connections_by_role";
    connection.kind = "gauge";
    connection.value = static_cast<double>(entry.second);
    connection.details = duckdb::physical_ai::JsonObjectElements({{"role", Quoted(entry.first)}});
    rows.push_back(std::move(connection));
  }
  return rows;
}

}
