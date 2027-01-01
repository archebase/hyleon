#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/catalog_compat.hpp"
#include "hyleon/pgwire/compatibility_settings.hpp"
#include "hyleon/pgwire/session.hpp"
#include "pgwire_test_support.hpp"

using namespace ::hyleon::pgwire;

namespace {

using ::hyleon::pgwire::Session;
using ::hyleon::testing::RecordingSink;
using ::hyleon::testing::SessionOptionsFor;
using ::hyleon::testing::StartSession;

constexpr std::string_view kShowAllParameterNames = R"PG_SETTINGS(
allow_in_place_tablespaces
allow_system_table_mods
application_name
archive_cleanup_command
archive_command
archive_library
archive_mode
archive_timeout
array_nulls
authentication_timeout
autovacuum
autovacuum_analyze_scale_factor
autovacuum_analyze_threshold
autovacuum_freeze_max_age
autovacuum_max_workers
autovacuum_multixact_freeze_max_age
autovacuum_naptime
autovacuum_vacuum_cost_delay
autovacuum_vacuum_cost_limit
autovacuum_vacuum_insert_scale_factor
autovacuum_vacuum_insert_threshold
autovacuum_vacuum_scale_factor
autovacuum_vacuum_threshold
autovacuum_work_mem
backend_flush_after
backslash_quote
backtrace_functions
bgwriter_delay
bgwriter_flush_after
bgwriter_lru_maxpages
bgwriter_lru_multiplier
block_size
bonjour
bonjour_name
bytea_output
check_function_bodies
checkpoint_completion_target
checkpoint_flush_after
checkpoint_timeout
checkpoint_warning
client_connection_check_interval
client_encoding
client_min_messages
cluster_name
commit_delay
commit_siblings
composite_type_mismatch
compute_query_id
config_file
constraint_exclusion
cpu_index_tuple_cost
cpu_operator_cost
cpu_tuple_cost
createrole_self_grant
cursor_tuple_fraction
data_checksums
data_directory
data_directory_mode
data_sync_retry
DateStyle
db_user_namespace
deadlock_timeout
debug_assertions
debug_discard_caches
debug_io_direct
debug_logical_replication_streaming
debug_parallel_query
debug_pretty_print
debug_print_parse
debug_print_plan
debug_print_rewritten
default_statistics_target
default_table_access_method
default_tablespace
default_text_search_config
default_toast_compression
default_transaction_deferrable
default_transaction_isolation
default_transaction_read_only
dynamic_library_path
dynamic_shared_memory_type
effective_cache_size
effective_io_concurrency
enable_async_append
enable_bitmapscan
enable_gathermerge
enable_hashagg
enable_hashjoin
enable_incremental_sort
enable_indexonlyscan
enable_indexscan
enable_material
enable_memoize
enable_mergejoin
enable_nestloop
enable_parallel_append
enable_parallel_hash
enable_partition_pruning
enable_partitionwise_aggregate
enable_partitionwise_join
enable_presorted_aggregate
enable_seqscan
enable_sort
enable_tidscan
escape_string_warning
event_source
exit_on_error
external_pid_file
extra_float_digits
file_extend_method
from_collapse_limit
fsync
full_page_writes
geqo
geqo_effort
geqo_generations
geqo_pool_size
geqo_seed
geqo_selection_bias
geqo_threshold
gin_fuzzy_search_limit
gin_pending_list_limit
gss_accept_delegation
hash_mem_multiplier
hba_file
hot_standby
hot_standby_feedback
huge_page_size
huge_pages
icu_validation_level
ident_file
idle_in_transaction_session_timeout
idle_session_timeout
ignore_checksum_failure
ignore_invalid_pages
ignore_system_indexes
in_hot_standby
integer_datetimes
IntervalStyle
jit
jit_above_cost
jit_debugging_support
jit_dump_bitcode
jit_expressions
jit_inline_above_cost
jit_optimize_above_cost
jit_profiling_support
jit_provider
jit_tuple_deforming
join_collapse_limit
krb_caseins_users
krb_server_keyfile
lc_messages
lc_monetary
lc_numeric
lc_time
listen_addresses
lo_compat_privileges
local_preload_libraries
lock_timeout
log_autovacuum_min_duration
log_checkpoints
log_connections
log_destination
log_directory
log_disconnections
log_duration
log_error_verbosity
log_executor_stats
log_file_mode
log_filename
log_hostname
log_line_prefix
log_lock_waits
log_min_duration_sample
log_min_duration_statement
log_min_error_statement
log_min_messages
log_parameter_max_length
log_parameter_max_length_on_error
log_parser_stats
log_planner_stats
log_recovery_conflict_waits
log_replication_commands
log_rotation_age
log_rotation_size
log_startup_progress_interval
log_statement
log_statement_sample_rate
log_statement_stats
log_temp_files
log_timezone
log_transaction_sample_rate
log_truncate_on_rotation
logging_collector
logical_decoding_work_mem
maintenance_io_concurrency
maintenance_work_mem
max_connections
max_files_per_process
max_function_args
max_identifier_length
max_index_keys
max_locks_per_transaction
max_logical_replication_workers
max_parallel_apply_workers_per_subscription
max_parallel_maintenance_workers
max_parallel_workers
max_parallel_workers_per_gather
max_pred_locks_per_page
max_pred_locks_per_relation
max_pred_locks_per_transaction
max_prepared_transactions
max_replication_slots
max_slot_wal_keep_size
max_stack_depth
max_standby_archive_delay
max_standby_streaming_delay
max_sync_workers_per_subscription
max_wal_senders
max_wal_size
max_worker_processes
min_dynamic_shared_memory
min_parallel_index_scan_size
min_parallel_table_scan_size
min_wal_size
old_snapshot_threshold
output_plugin_libraries
parallel_leader_participation
parallel_setup_cost
parallel_tuple_cost
password_encryption
plan_cache_mode
port
post_auth_delay
pre_auth_delay
primary_conninfo
primary_slot_name
quote_all_identifiers
random_page_cost
recovery_end_command
recovery_init_sync_method
recovery_min_apply_delay
recovery_prefetch
recovery_target
recovery_target_action
recovery_target_inclusive
recovery_target_lsn
recovery_target_name
recovery_target_time
recovery_target_timeline
recovery_target_xid
recursive_worktable_factor
remove_temp_files_after_crash
reserved_connections
restart_after_crash
restore_command
restrict_nonsystem_relation_kind
row_security
scram_iterations
search_path
segment_size
send_abort_for_crash
send_abort_for_kill
seq_page_cost
server_encoding
server_version
server_version_num
session_preload_libraries
session_replication_role
shared_buffers
shared_memory_size
shared_memory_size_in_huge_pages
shared_memory_type
shared_preload_libraries
ssl
ssl_ca_file
ssl_cert_file
ssl_ciphers
ssl_crl_dir
ssl_crl_file
ssl_dh_params_file
ssl_ecdh_curve
ssl_key_file
ssl_library
ssl_max_protocol_version
ssl_min_protocol_version
ssl_passphrase_command
ssl_passphrase_command_supports_reload
ssl_prefer_server_ciphers
standard_conforming_strings
statement_timeout
stats_fetch_consistency
superuser_reserved_connections
synchronize_seqscans
synchronous_commit
synchronous_standby_names
syslog_facility
syslog_ident
syslog_sequence_numbers
syslog_split_messages
tcp_keepalives_count
tcp_keepalives_idle
tcp_keepalives_interval
tcp_user_timeout
temp_buffers
temp_file_limit
temp_tablespaces
TimeZone
timezone_abbreviations
trace_notify
trace_recovery_messages
trace_sort
track_activities
track_activity_query_size
track_commit_timestamp
track_counts
track_functions
track_io_timing
track_wal_io_timing
transaction_deferrable
transaction_isolation
transaction_read_only
transform_null_equals
unix_socket_directories
unix_socket_group
unix_socket_permissions
update_process_title
vacuum_buffer_usage_limit
vacuum_cost_delay
vacuum_cost_limit
vacuum_cost_page_dirty
vacuum_cost_page_hit
vacuum_cost_page_miss
vacuum_failsafe_age
vacuum_freeze_min_age
vacuum_freeze_table_age
vacuum_multixact_failsafe_age
vacuum_multixact_freeze_min_age
vacuum_multixact_freeze_table_age
wal_block_size
wal_buffers
wal_compression
wal_consistency_checking
wal_decode_buffer_size
wal_init_zero
wal_keep_size
wal_level
wal_log_hints
wal_receiver_create_temp_slot
wal_receiver_status_interval
wal_receiver_timeout
wal_recycle
wal_retrieve_retry_interval
wal_segment_size
wal_sender_timeout
wal_skip_threshold
wal_sync_method
wal_writer_delay
wal_writer_flush_after
work_mem
xmlbinary
xmloption
zero_damaged_pages
)PG_SETTINGS";

constexpr std::string_view kHiddenParameterNames = R"PG_SETTINGS(
default_with_oids
is_superuser
role
seed
session_authorization
ssl_renegotiation_limit
)PG_SETTINGS";

struct SettingsDeployment {
  duckdb::DBConfig config;
  duckdb::shared_ptr<duckdb::DuckDB> database;
  duckdb::Connection connection;

  SettingsDeployment() : connection(Open()) {
    database->LoadStaticExtension<duckdb::HyleonExtension>();
    auto grammar = connection.Query("SET active_grammar_extensions = ['hyleon']");
    REQUIRE((grammar != nullptr && !grammar->HasError()));
    auto attached = connection.Query("ATTACH ':memory:' AS hyleon");
    REQUIRE((attached != nullptr));
    REQUIRE((!attached->HasError()));
    std::string error;
    const bool installed =
        ::hyleon::pgwire::InstallCatalogCompatibility(connection, "hyleon", error);
    INFO(error);
    REQUIRE(installed);
  }

  duckdb::DuckDB& Open() {
    ::hyleon::pgwire::RegisterCompatibilitySettings(config);
    config.options.maximum_threads = 2;
    database = duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr, &config);
    return *database;
  }
};

std::string TextOf(Session& session, std::string_view sql) {
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  INFO(sink.ErrorMessage());
  REQUIRE(sink.ErrorSqlState().empty());
  INFO(sql);
  return sink.FirstTextValue();
}

std::string SqlStateOf(Session& session, std::string_view sql) {
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  return sink.ErrorSqlState();
}

std::unique_ptr<Session> StartFor(const SettingsDeployment& deployment,
                                  const std::string& application_name = "pg_settings_test") {
  RecordingSink handshake;
  auto session = StartSession(deployment.database, SessionOptionsFor("hyleon", "hyleon"),
                              application_name, handshake);
  REQUIRE((session != nullptr));
  return session;
}

bool IsSpace(char value) {
  return std::isspace(static_cast<unsigned char>(value)) != 0;
}

std::vector<std::string> SplitNames(std::string_view text) {
  std::vector<std::string> names;
  std::size_t position = 0;
  while (position < text.size()) {
    while (position < text.size() && IsSpace(text[position])) {
      position++;
    }
    if (position >= text.size()) {
      break;
    }
    std::size_t end = position;
    while (end < text.size() && !IsSpace(text[end])) {
      end++;
    }
    names.emplace_back(text.substr(position, end - position));
    position = end;
  }
  return names;
}

std::vector<std::optional<std::string>> ColumnOf(Session& session, std::string_view sql) {
  RecordingSink sink;
  session.SimpleQuery(sql, sink);
  INFO(sql);
  INFO(sink.ErrorMessage());
  REQUIRE(sink.ErrorSqlState().empty());
  return sink.FirstColumnValues();
}

std::optional<std::string> FirstCellOf(Session& session, std::string_view sql) {
  const auto values = ColumnOf(session, sql);
  REQUIRE((values.size() == 1));
  return values.empty() ? std::nullopt : values[0];
}

class CaptureSink final : public ::hyleon::pgwire::MessageSink {
public:
  void Send(::hyleon::pgwire::Buffer& messages) override {
    data_.append(messages.Data());
    messages.Clear();
  }

  [[nodiscard]] const std::string& Data() const {
    return data_;
  }

private:
  std::string data_;
};

struct ShowAllResult {
  std::size_t columns = 0;
  std::vector<std::string> field_names;
  std::vector<std::vector<std::string>> rows;
  std::string error_sqlstate;
};

std::string ErrorSqlStateOf(std::string_view payload) {
  std::size_t position = 0;
  while (position < payload.size() && payload[position] != 0) {
    const char field = payload[position++];
    const std::size_t end = payload.find(static_cast<char>(0), position);
    if (end == std::string_view::npos) {
      return {};
    }
    if (field == 'C') {
      return std::string(payload.substr(position, end - position));
    }
    position = end + 1;
  }
  return {};
}

ShowAllResult ShowAll(Session& session) {
  CaptureSink sink;
  session.SimpleQuery("SHOW ALL", sink);
  const std::string& data = sink.Data();
  ShowAllResult result;
  std::size_t position = 0;
  while (position + 5 <= data.size()) {
    const char kind = data[position];
    const uint32_t length = ::hyleon::pgwire::ReadBigEndianUInt32(data, position + 1);
    if (length < 4 || position + 1 + static_cast<std::size_t>(length) > data.size()) {
      break;
    }
    const std::size_t payload = position + 5;
    const std::size_t end = position + 1 + static_cast<std::size_t>(length);
    position = end;
    if (kind == 'T') {
      const uint16_t columns = ::hyleon::pgwire::ReadBigEndianUInt16(data, payload);
      result.columns = columns;
      std::size_t field_at = payload + 2;
      for (uint16_t index = 0; index < columns && field_at < end; index++) {
        const std::size_t name_end = data.find(static_cast<char>(0), field_at);
        if (name_end == std::string::npos || name_end >= end) {
          break;
        }
        result.field_names.emplace_back(data.substr(field_at, name_end - field_at));
        field_at = name_end + 1 + 18;
      }
    } else if (kind == 'D') {
      const uint16_t columns = ::hyleon::pgwire::ReadBigEndianUInt16(data, payload);
      std::size_t field_at = payload + 2;
      std::vector<std::string> row;
      for (uint16_t index = 0; index < columns && field_at + 4 <= end; index++) {
        const uint32_t size = ::hyleon::pgwire::ReadBigEndianUInt32(data, field_at);
        field_at += 4;
        if (size == 0xFFFFFFFFU) {
          row.emplace_back();
          continue;
        }
        if (field_at + size > end) {
          break;
        }
        row.emplace_back(data.substr(field_at, size));
        field_at += size;
      }
      result.rows.push_back(std::move(row));
    } else if (kind == 'E') {
      result.error_sqlstate =
          ErrorSqlStateOf(std::string_view(data).substr(payload, end - payload));
    }
  }
  INFO(result.error_sqlstate);
  REQUIRE(result.error_sqlstate.empty());
  return result;
}

TEST_CASE("PostgreSQL 16 setting metadata exposes every parameter and catalog row",
          "[pgwire_settings]") {
  const SettingsDeployment deployment;
  auto session = StartFor(deployment);
  const auto show_all_names = SplitNames(kShowAllParameterNames);
  const auto hidden_names = SplitNames(kHiddenParameterNames);
  REQUIRE((show_all_names.size() == 364));
  REQUIRE((hidden_names.size() == 6));
  const auto listed = ColumnOf(*session, "SELECT name FROM pg_catalog.pg_settings");
  REQUIRE((listed.size() == 589));
  std::map<std::string, std::size_t> occurrences;
  for (const auto& value : listed) {
    REQUIRE(value.has_value());
    if (value.has_value()) {
      occurrences[*value]++;
    }
  }
  const std::set<std::string> show_all_set(show_all_names.begin(), show_all_names.end());
  const std::set<std::string> hidden_set(hidden_names.begin(), hidden_names.end());
  std::size_t pg_rows = 0;
  for (const auto& name : show_all_names) {
    INFO(name);
    const auto found = occurrences.find(name);
    REQUIRE((found != occurrences.end() && found->second == 1));
    if (found != occurrences.end() && found->second == 1) {
      pg_rows++;
    }
  }
  REQUIRE((pg_rows == 364));
  for (const auto& name : hidden_names) {
    INFO(name);
    REQUIRE((!occurrences.contains(name)));
  }
  std::size_t extension_rows = 0;
  for (const auto& entry : occurrences) {
    if (!show_all_set.contains(entry.first) && !hidden_set.contains(entry.first)) {
      extension_rows += entry.second;
    }
  }
  REQUIRE((extension_rows == 225));
  REQUIRE((TextOf(*session, "SELECT count(*) FROM pg_catalog.pg_settings") == "589"));
  const auto shape_of = [&](const std::string& name) {
    return TextOf(*session,
                  "SELECT context || '|' || vartype || '|' || coalesce(unit, '') || '|' "
                  "|| "
                  "coalesce(boot_val, '') FROM pg_catalog.pg_settings WHERE name = '" +
                      name + "'");
  };
  REQUIRE((shape_of("work_mem") == "user|integer|kB|4096"));
  REQUIRE((shape_of("statement_timeout") == "user|integer|ms|0"));
  REQUIRE((shape_of("default_transaction_isolation") == "user|enum||read committed"));
  REQUIRE((shape_of("wal_level") == "postmaster|enum||replica"));
  REQUIRE((shape_of("log_destination") == "sighup|string||stderr"));
  REQUIRE((shape_of("log_statement") == "superuser|enum||none"));
  REQUIRE((shape_of("block_size") == "internal|integer||8192"));
  REQUIRE((shape_of("max_connections") == "postmaster|integer||100"));
}

TEST_CASE("PostgreSQL session settings follow SET SHOW RESET and pg_settings",
          "[pgwire_settings]") {
  const SettingsDeployment deployment;
  auto session = StartFor(deployment);
  REQUIRE((TextOf(*session, "SHOW work_mem") == "4MB"));
  REQUIRE((TextOf(*session,
                  "SELECT setting FROM pg_catalog.pg_settings WHERE "
                  "name = 'work_mem'") == "4096"));
  REQUIRE((SqlStateOf(*session, "SET work_mem = '8MB'").empty()));
  REQUIRE((TextOf(*session, "SHOW work_mem") == "8MB"));
  REQUIRE((TextOf(*session, "SELECT current_setting('work_mem')") == "8MB"));
  REQUIRE((TextOf(*session,
                  "SELECT setting FROM pg_catalog.pg_settings WHERE "
                  "name = 'work_mem'") == "8192"));
  REQUIRE((TextOf(*session, "SELECT unit FROM pg_catalog.pg_settings WHERE name = 'work_mem'") ==
           "kB"));
  REQUIRE((SqlStateOf(*session, "RESET work_mem").empty()));
  REQUIRE((TextOf(*session, "SHOW work_mem") == "4MB"));
  REQUIRE((SqlStateOf(*session, "SET statement_timeout = '1s'").empty()));
  REQUIRE((TextOf(*session, "SHOW statement_timeout") == "1s"));
  REQUIRE((TextOf(*session,
                  "SELECT setting FROM pg_catalog.pg_settings WHERE name = "
                  "'statement_timeout'") == "1000"));
  REQUIRE((SqlStateOf(*session, "SET default_transaction_isolation = 'serializable'").empty()));
  REQUIRE((TextOf(*session, "SHOW default_transaction_isolation") == "serializable"));
  REQUIRE((SqlStateOf(*session, "SET work_mem = '32'") == "22023"));
  REQUIRE((SqlStateOf(*session, "SET work_mem = '0'") == "22023"));
  REQUIRE((SqlStateOf(*session, "SET no_such_setting = 1") == "42704"));
  REQUIRE((SqlStateOf(*session, "SHOW no_such_setting") == "42704"));
  REQUIRE((SqlStateOf(*session, "SET wal_level = 'logical'") == "55P02"));
  REQUIRE((SqlStateOf(*session, "SET log_destination = 'jsonlog'") == "55P02"));
  REQUIRE((SqlStateOf(*session, "SET log_statement = 'all'") == "42501"));
}

TEST_CASE("set_config and transactions roll PostgreSQL session settings back",
          "[pgwire_settings]") {
  const SettingsDeployment deployment;
  auto session = StartFor(deployment);
  REQUIRE((TextOf(*session, "SELECT set_config('work_mem', '8MB', false)") == "8MB"));
  REQUIRE((TextOf(*session, "SHOW work_mem") == "8MB"));
  REQUIRE((TextOf(*session, "SELECT current_setting('work_mem')") == "8MB"));
  REQUIRE((SqlStateOf(*session, "SELECT set_config('no_such_setting', 'x', false)") == "42704"));
  REQUIRE((SqlStateOf(*session, "BEGIN").empty()));
  REQUIRE((SqlStateOf(*session, "SET work_mem = '1MB'").empty()));
  REQUIRE((TextOf(*session, "SHOW work_mem") == "1MB"));
  REQUIRE((SqlStateOf(*session, "ROLLBACK").empty()));
  REQUIRE((TextOf(*session, "SHOW work_mem") == "8MB"));
  REQUIRE((SqlStateOf(*session, "BEGIN").empty()));
  REQUIRE((TextOf(*session, "SELECT set_config('work_mem', '2MB', true)") == "2MB"));
  REQUIRE((TextOf(*session, "SHOW work_mem") == "2MB"));
  REQUIRE((SqlStateOf(*session, "COMMIT").empty()));
  REQUIRE((TextOf(*session, "SHOW work_mem") == "8MB"));
  REQUIRE((SqlStateOf(*session, "RESET ALL").empty()));
  REQUIRE((TextOf(*session, "SHOW work_mem") == "4MB"));
}

TEST_CASE("set_config publishes reported settings and restores local and reset values",
          "[pgwire_settings]") {
  const SettingsDeployment deployment;
  auto session = StartFor(deployment);
  RecordingSink applied;
  session->SimpleQuery("SELECT set_config('TimeZone', 'Asia/Shanghai', false)", applied);
  REQUIRE((applied.ErrorSqlState().empty()));
  REQUIRE((applied.MessageCount('S') == 1));
  REQUIRE((TextOf(*session, "SHOW TimeZone") == "Asia/Shanghai"));
  REQUIRE((SqlStateOf(*session, "BEGIN").empty()));
  RecordingSink local;
  session->SimpleQuery("SELECT set_config('TimeZone', 'UTC', true)", local);
  REQUIRE((local.ErrorSqlState().empty()));
  REQUIRE((local.MessageCount('S') == 1));
  REQUIRE((TextOf(*session, "SHOW TimeZone") == "UTC"));
  REQUIRE((SqlStateOf(*session, "ROLLBACK").empty()));
  REQUIRE((TextOf(*session, "SHOW TimeZone") == "Asia/Shanghai"));
  RecordingSink reset;
  session->SimpleQuery("RESET TimeZone", reset);
  REQUIRE((reset.ErrorSqlState().empty()));
  REQUIRE((reset.MessageCount('S') == 1));
}

TEST_CASE("set_config search_path local scope reverts on commit", "[pgwire_settings]") {
  const SettingsDeployment deployment;
  auto session = StartFor(deployment);
  REQUIRE((SqlStateOf(*session, "CREATE SCHEMA scratch").empty()));
  const std::string initial = TextOf(*session, "SHOW search_path");
  REQUIRE((SqlStateOf(*session, "BEGIN").empty()));
  REQUIRE((TextOf(*session, "SELECT set_config('search_path', 'scratch', true)") == "scratch"));
  REQUIRE((SqlStateOf(*session, "COMMIT").empty()));
  REQUIRE((TextOf(*session, "SHOW search_path") == initial));
  REQUIRE((SqlStateOf(*session, "BEGIN").empty()));
  REQUIRE((TextOf(*session, "SELECT set_config('search_path', 'main', false)") == "main"));
  REQUIRE((TextOf(*session, "SELECT set_config('search_path', 'scratch', true)") == "scratch"));
  REQUIRE((SqlStateOf(*session, "COMMIT").empty()));
  REQUIRE((TextOf(*session, "SHOW search_path") == "hyleon.main"));
}

TEST_CASE("current_setting reads known values and honors missing_ok", "[pgwire_settings]") {
  const SettingsDeployment deployment;
  auto session = StartFor(deployment);
  REQUIRE((TextOf(*session, "SELECT current_setting('work_mem')") == "4MB"));
  REQUIRE((TextOf(*session, "SELECT current_setting('work_mem', false)") == "4MB"));
  REQUIRE((TextOf(*session, "SELECT current_setting('work_mem', true)") == "4MB"));
  REQUIRE((SqlStateOf(*session, "SET work_mem = '8MB'").empty()));
  REQUIRE((TextOf(*session, "SELECT current_setting('work_mem', false)") == "8MB"));
  REQUIRE((TextOf(*session, "SELECT current_setting('work_mem', true)") == "8MB"));
  REQUIRE((!FirstCellOf(*session, "SELECT current_setting('no_such_setting', true)").has_value()));
  REQUIRE((SqlStateOf(*session, "SELECT current_setting('no_such_setting', false)") == "42704"));
  REQUIRE((SqlStateOf(*session, "SELECT current_setting('no_such_setting')") == "42704"));
}

TEST_CASE("SHOW ALL and hidden parameters expose the PostgreSQL session surface",
          "[pgwire_settings]") {
  const SettingsDeployment deployment;
  auto session = StartFor(deployment);
  const auto hidden_names = SplitNames(kHiddenParameterNames);
  REQUIRE((hidden_names.size() == 6));
  for (const auto& name : hidden_names) {
    INFO(name);
    REQUIRE((SqlStateOf(*session, "SHOW " + name).empty()));
  }
  REQUIRE((TextOf(*session, "SHOW is_superuser") == "off"));
  REQUIRE((TextOf(*session, "SHOW session_authorization") == "hyleon"));
  REQUIRE((SqlStateOf(*session, "SET default_with_oids = 'off'").empty()));
  REQUIRE((SqlStateOf(*session, "SET seed = '0.5'").empty()));
  REQUIRE((SqlStateOf(*session, "SET ssl_renegotiation_limit = '0'").empty()));
  REQUIRE((SqlStateOf(*session, "SET role = 'other'") == "55P02"));
  REQUIRE((SqlStateOf(*session, "RESET role") == "55P02"));
  REQUIRE((SqlStateOf(*session, "SET session_authorization = 'other'") == "55P02"));
  REQUIRE((SqlStateOf(*session, "SET is_superuser = 'on'") == "55P02"));
  const ShowAllResult shown = ShowAll(*session);
  REQUIRE((shown.columns == 3));
  REQUIRE((shown.field_names == std::vector<std::string>{"name", "setting", "description"}));
  REQUIRE((shown.rows.size() == 364));
  std::set<std::string> listed;
  bool every_row_has_three_columns = true;
  for (const auto& row : shown.rows) {
    every_row_has_three_columns = every_row_has_three_columns && row.size() == 3;
    listed.insert(row.empty() ? std::string() : row[0]);
  }
  REQUIRE(every_row_has_three_columns);
  REQUIRE((listed.size() == 364));
  REQUIRE((listed.count("work_mem") == 1));
  REQUIRE((listed.count("statement_timeout") == 1));
  REQUIRE((listed.count("application_name") == 1));
  REQUIRE((listed.count("wal_level") == 1));
  for (const auto& name : hidden_names) {
    INFO(name);
    REQUIRE((!listed.contains(name)));
  }
}

}
