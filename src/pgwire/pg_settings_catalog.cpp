#include "pgwire/pg_settings_catalog.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hyleon::pgwire {

namespace {

constexpr const char* kPgSettingsData = R"HYLEON_SETTINGS(
allow_in_place_tablespaces|bool|superuser|off|||||Allows tablespaces directly inside pg_tblspc, for testing.||Developer Options|true
allow_system_table_mods|bool|superuser|off|||||Allows modifications of the structure of system tables.||Developer Options|true
application_name|string|user||||||Sets the application name to be reported in statistics and logs.||Reporting and Logging / What to Log|true
archive_cleanup_command|string|sighup||||||Sets the shell command that will be executed at every restart point.||Write-Ahead Log / Archive Recovery|true
archive_command|string|sighup||||||Sets the shell command that will be called to archive a WAL file.|This is used only if "archive_library" is not set.|Write-Ahead Log / Archiving|true
archive_library|string|sighup||||||Sets the library that will be called to archive a WAL file.|An empty string indicates that "archive_command" should be used.|Write-Ahead Log / Archiving|true
archive_mode|enum|postmaster|off||||{always,on,off}|Allows archiving of WAL files using archive_command.||Write-Ahead Log / Archiving|true
archive_timeout|integer|sighup|0|s|0|1073741823||Sets the amount of time to wait before forcing a switch to the next WAL file.||Write-Ahead Log / Archiving|true
array_nulls|bool|user|on|||||Enable input of NULL elements in arrays.|When turned on, unquoted NULL in an array input value means a null value; otherwise it is taken literally.|Version and Platform Compatibility / Previous PostgreSQL Versions|true
authentication_timeout|integer|sighup|60|s|1|600||Sets the maximum allowed time to complete client authentication.||Connections and Authentication / Authentication|true
autovacuum|bool|sighup|on|||||Starts the autovacuum subprocess.||Autovacuum|true
autovacuum_analyze_scale_factor|real|sighup|0.1||0|100||Number of tuple inserts, updates, or deletes prior to analyze as a fraction of reltuples.||Autovacuum|true
autovacuum_analyze_threshold|integer|sighup|50||0|2147483647||Minimum number of tuple inserts, updates, or deletes prior to analyze.||Autovacuum|true
autovacuum_freeze_max_age|integer|postmaster|200000000||100000|2000000000||Age at which to autovacuum a table to prevent transaction ID wraparound.||Autovacuum|true
autovacuum_max_workers|integer|postmaster|3||1|262143||Sets the maximum number of simultaneously running autovacuum worker processes.||Autovacuum|true
autovacuum_multixact_freeze_max_age|integer|postmaster|400000000||10000|2000000000||Multixact age at which to autovacuum a table to prevent multixact wraparound.||Autovacuum|true
autovacuum_naptime|integer|sighup|60|s|1|2147483||Time to sleep between autovacuum runs.||Autovacuum|true
autovacuum_vacuum_cost_delay|real|sighup|2|ms|-1|100||Vacuum cost delay in milliseconds, for autovacuum.||Autovacuum|true
autovacuum_vacuum_cost_limit|integer|sighup|-1||-1|10000||Vacuum cost amount available before napping, for autovacuum.||Autovacuum|true
autovacuum_vacuum_insert_scale_factor|real|sighup|0.2||0|100||Number of tuple inserts prior to vacuum as a fraction of reltuples.||Autovacuum|true
autovacuum_vacuum_insert_threshold|integer|sighup|1000||-1|2147483647||Minimum number of tuple inserts prior to vacuum, or -1 to disable insert vacuums.||Autovacuum|true
autovacuum_vacuum_scale_factor|real|sighup|0.2||0|100||Number of tuple updates or deletes prior to vacuum as a fraction of reltuples.||Autovacuum|true
autovacuum_vacuum_threshold|integer|sighup|50||0|2147483647||Minimum number of tuple updates or deletes prior to vacuum.||Autovacuum|true
autovacuum_work_mem|integer|sighup|-1|kB|-1|2147483647||Sets the maximum memory to be used by each autovacuum worker process.||Resource Usage / Memory|true
backend_flush_after|integer|user|0|8kB|0|256||Number of pages after which previously performed writes are flushed to disk.||Resource Usage / Asynchronous Behavior|true
backslash_quote|enum|user|safe_encoding||||{safe_encoding,on,off}|Sets whether "\'" is allowed in string literals.||Version and Platform Compatibility / Previous PostgreSQL Versions|true
backtrace_functions|string|superuser||||||Log backtrace for errors in these functions.||Developer Options|true
bgwriter_delay|integer|sighup|200|ms|10|10000||Background writer sleep time between rounds.||Resource Usage / Background Writer|true
bgwriter_flush_after|integer|sighup|64|8kB|0|256||Number of pages after which previously performed writes are flushed to disk.||Resource Usage / Background Writer|true
bgwriter_lru_maxpages|integer|sighup|100||0|1073741823||Background writer maximum number of LRU pages to flush per round.||Resource Usage / Background Writer|true
bgwriter_lru_multiplier|real|sighup|2||0|10||Multiple of the average buffer usage to free per round.||Resource Usage / Background Writer|true
block_size|integer|internal|8192||8192|8192||Shows the size of a disk block.||Preset Options|true
bonjour|bool|postmaster|off|||||Enables advertising the server via Bonjour.||Connections and Authentication / Connection Settings|true
bonjour_name|string|postmaster||||||Sets the Bonjour service name.||Connections and Authentication / Connection Settings|true
bytea_output|enum|user|hex||||{escape,hex}|Sets the output format for bytea.||Client Connection Defaults / Statement Behavior|true
check_function_bodies|bool|user|on|||||Check routine bodies during CREATE FUNCTION and CREATE PROCEDURE.||Client Connection Defaults / Statement Behavior|true
checkpoint_completion_target|real|sighup|0.9||0|1||Time spent flushing dirty buffers during checkpoint, as fraction of checkpoint interval.||Write-Ahead Log / Checkpoints|true
checkpoint_flush_after|integer|sighup|32|8kB|0|256||Number of pages after which previously performed writes are flushed to disk.||Write-Ahead Log / Checkpoints|true
checkpoint_timeout|integer|sighup|300|s|30|86400||Sets the maximum time between automatic WAL checkpoints.||Write-Ahead Log / Checkpoints|true
checkpoint_warning|integer|sighup|30|s|0|2147483647||Sets the maximum time before warning if checkpoints triggered by WAL volume happen too frequently.|Write a message to the server log if checkpoints caused by the filling of WAL segment files happen more frequently than this amount of time. Zero turns off the warning.|Write-Ahead Log / Checkpoints|true
client_connection_check_interval|integer|user|0|ms|0|2147483647||Sets the time interval between checks for disconnection while running queries.||Connections and Authentication / TCP Settings|true
client_encoding|string|user|SQL_ASCII|||||Sets the client's character set encoding.||Client Connection Defaults / Locale and Formatting|true
client_min_messages|enum|user|notice||||{debug5,debug4,debug3,debug2,debug1,log,notice,warning,error}|Sets the message levels that are sent to the client.|Each level includes all the levels that follow it. The later the level, the fewer messages are sent.|Client Connection Defaults / Statement Behavior|true
cluster_name|string|postmaster||||||Sets the name of the cluster, which is included in the process title.||Reporting and Logging / Process Title|true
commit_delay|integer|superuser|0||0|100000||Sets the delay in microseconds between transaction commit and flushing WAL to disk.||Write-Ahead Log / Settings|true
commit_siblings|integer|user|5||0|1000||Sets the minimum number of concurrent open transactions required before performing commit_delay.||Write-Ahead Log / Settings|true
composite_type_mismatch|enum|superuser|error||||{error,warn,disabled}|Sets how version mismatches of composite values are handled.|Reading a composite value whose row type was altered incompatibly after the value was created normally causes PostgreSQL to report an error. This parameter controls that behavior. Anything other than "error", i.e. "warn" or "disabled", is not safe.|Developer Options|true
compute_query_id|enum|superuser|auto||||{auto,regress,on,off}|Enables in-core computation of query identifiers.||Statistics / Monitoring|true
config_file|string|postmaster||||||Sets the server's main configuration file.||File Locations|true
constraint_exclusion|enum|user|partition||||{partition,on,off}|Enables the planner to use constraints to optimize queries.|Table scans will be skipped if their constraints guarantee that no rows match the query.|Query Tuning / Other Planner Options|true
cpu_index_tuple_cost|real|user|0.005||0|1.79769e+308||Sets the planner's estimate of the cost of processing each index entry during an index scan.||Query Tuning / Planner Cost Constants|true
cpu_operator_cost|real|user|0.0025||0|1.79769e+308||Sets the planner's estimate of the cost of processing each operator or function call.||Query Tuning / Planner Cost Constants|true
cpu_tuple_cost|real|user|0.01||0|1.79769e+308||Sets the planner's estimate of the cost of processing each tuple (row).||Query Tuning / Planner Cost Constants|true
createrole_self_grant|string|user||||||Sets whether a CREATEROLE user automatically grants the role to themselves, and with which options.||Client Connection Defaults / Statement Behavior|true
cursor_tuple_fraction|real|user|0.1||0|1||Sets the planner's estimate of the fraction of a cursor's rows that will be retrieved.||Query Tuning / Other Planner Options|true
data_checksums|bool|internal|off|||||Shows whether data checksums are turned on for this cluster.||Preset Options|true
data_directory|string|postmaster||||||Sets the server's data directory.||File Locations|true
data_directory_mode|integer|internal|448||0|511||Shows the mode of the data directory.|The parameter value is a numeric mode specification in the form accepted by the chmod and umask system calls. (To use the customary octal format the number must start with a 0 (zero).)|Preset Options|true
data_sync_retry|bool|postmaster|off|||||Whether to continue running after a failure to sync data files.||Error Handling|true
DateStyle|string|user|ISO, MDY|||||Sets the display format for date and time values.|Also controls interpretation of ambiguous date inputs.|Client Connection Defaults / Locale and Formatting|true
db_user_namespace|bool|sighup|off|||||Enables per-database user names.||Connections and Authentication / Authentication|true
deadlock_timeout|integer|superuser|1000|ms|1|2147483647||Sets the time to wait on a lock before checking for deadlock.||Lock Management|true
debug_assertions|bool|internal|off|||||Shows whether the running server has assertion checks enabled.||Preset Options|true
debug_discard_caches|integer|superuser|0||0|0||Aggressively flush system caches for debugging purposes.||Developer Options|true
debug_io_direct|string|postmaster||||||Use direct I/O for file access.||Developer Options|true
debug_logical_replication_streaming|enum|user|buffered||||{buffered,immediate}|Forces immediate streaming or serialization of changes in large transactions.|On the publisher, it allows streaming or serializing each change in logical decoding. On the subscriber, it allows serialization of all changes to files and notifies the parallel apply workers to read and apply them at the end of the transaction.|Developer Options|true
debug_parallel_query|enum|user|off||||{off,on,regress}|Forces the planner's use parallel query nodes.|This can be useful for testing the parallel query infrastructure by forcing the planner to generate plans that contain nodes that perform tuple communication between workers and the main process.|Developer Options|true
debug_pretty_print|bool|user|on|||||Indents parse and plan tree displays.||Reporting and Logging / What to Log|true
debug_print_parse|bool|user|off|||||Logs each query's parse tree.||Reporting and Logging / What to Log|true
debug_print_plan|bool|user|off|||||Logs each query's execution plan.||Reporting and Logging / What to Log|true
debug_print_rewritten|bool|user|off|||||Logs each query's rewritten parse tree.||Reporting and Logging / What to Log|true
default_statistics_target|integer|user|100||1|10000||Sets the default statistics target.|This applies to table columns that have not had a column-specific target set via ALTER TABLE SET STATISTICS.|Query Tuning / Other Planner Options|true
default_table_access_method|string|user|heap|||||Sets the default table access method for new tables.||Client Connection Defaults / Statement Behavior|true
default_tablespace|string|user||||||Sets the default tablespace to create tables and indexes in.|An empty string selects the database's default tablespace.|Client Connection Defaults / Statement Behavior|true
default_text_search_config|string|user|pg_catalog.simple|||||Sets default text search configuration.||Client Connection Defaults / Locale and Formatting|true
default_toast_compression|enum|user|pglz||||{pglz,lz4}|Sets the default compression method for compressible values.||Client Connection Defaults / Statement Behavior|true
default_transaction_deferrable|bool|user|off|||||Sets the default deferrable status of new transactions.||Client Connection Defaults / Statement Behavior|true
default_transaction_isolation|enum|user|read committed||||{serializable,"repeatable read","read committed","read uncommitted"}|Sets the transaction isolation level of each new transaction.||Client Connection Defaults / Statement Behavior|true
default_transaction_read_only|bool|user|off|||||Sets the default read-only status of new transactions.||Client Connection Defaults / Statement Behavior|true
default_with_oids|bool|user|off|||||WITH OIDS is no longer supported; this can only be false.||Version and Platform Compatibility / Previous PostgreSQL Versions|false
dynamic_library_path|string|superuser|$libdir|||||Sets the path for dynamically loadable modules.|If a dynamically loadable module needs to be opened and the specified name does not have a directory component (i.e., the name does not contain a slash), the system will search this path for the specified file.|Client Connection Defaults / Other Defaults|true
dynamic_shared_memory_type|enum|postmaster|posix||||{posix,sysv,mmap}|Selects the dynamic shared memory implementation used.||Resource Usage / Memory|true
effective_cache_size|integer|user|524288|8kB|1|2147483647||Sets the planner's assumption about the total size of the data caches.|That is, the total size of the caches (kernel cache and shared buffers) used for PostgreSQL data files. This is measured in disk pages, which are normally 8 kB each.|Query Tuning / Planner Cost Constants|true
effective_io_concurrency|integer|user|1||0|1000||Number of simultaneous requests that can be handled efficiently by the disk subsystem.||Resource Usage / Asynchronous Behavior|true
enable_async_append|bool|user|on|||||Enables the planner's use of async append plans.||Query Tuning / Planner Method Configuration|true
enable_bitmapscan|bool|user|on|||||Enables the planner's use of bitmap-scan plans.||Query Tuning / Planner Method Configuration|true
enable_gathermerge|bool|user|on|||||Enables the planner's use of gather merge plans.||Query Tuning / Planner Method Configuration|true
enable_hashagg|bool|user|on|||||Enables the planner's use of hashed aggregation plans.||Query Tuning / Planner Method Configuration|true
enable_hashjoin|bool|user|on|||||Enables the planner's use of hash join plans.||Query Tuning / Planner Method Configuration|true
enable_incremental_sort|bool|user|on|||||Enables the planner's use of incremental sort steps.||Query Tuning / Planner Method Configuration|true
enable_indexonlyscan|bool|user|on|||||Enables the planner's use of index-only-scan plans.||Query Tuning / Planner Method Configuration|true
enable_indexscan|bool|user|on|||||Enables the planner's use of index-scan plans.||Query Tuning / Planner Method Configuration|true
enable_material|bool|user|on|||||Enables the planner's use of materialization.||Query Tuning / Planner Method Configuration|true
enable_memoize|bool|user|on|||||Enables the planner's use of memoization.||Query Tuning / Planner Method Configuration|true
enable_mergejoin|bool|user|on|||||Enables the planner's use of merge join plans.||Query Tuning / Planner Method Configuration|true
enable_nestloop|bool|user|on|||||Enables the planner's use of nested-loop join plans.||Query Tuning / Planner Method Configuration|true
enable_parallel_append|bool|user|on|||||Enables the planner's use of parallel append plans.||Query Tuning / Planner Method Configuration|true
enable_parallel_hash|bool|user|on|||||Enables the planner's use of parallel hash plans.||Query Tuning / Planner Method Configuration|true
enable_partition_pruning|bool|user|on|||||Enables plan-time and execution-time partition pruning.|Allows the query planner and executor to compare partition bounds to conditions in the query to determine which partitions must be scanned.|Query Tuning / Planner Method Configuration|true
enable_partitionwise_aggregate|bool|user|off|||||Enables partitionwise aggregation and grouping.||Query Tuning / Planner Method Configuration|true
enable_partitionwise_join|bool|user|off|||||Enables partitionwise join.||Query Tuning / Planner Method Configuration|true
enable_presorted_aggregate|bool|user|on|||||Enables the planner's ability to produce plans that provide presorted input for ORDER BY / DISTINCT aggregate functions.|Allows the query planner to build plans that provide presorted input for aggregate functions with an ORDER BY / DISTINCT clause.  When disabled, implicit sorts are always performed during execution.|Query Tuning / Planner Method Configuration|true
enable_seqscan|bool|user|on|||||Enables the planner's use of sequential-scan plans.||Query Tuning / Planner Method Configuration|true
enable_sort|bool|user|on|||||Enables the planner's use of explicit sort steps.||Query Tuning / Planner Method Configuration|true
enable_tidscan|bool|user|on|||||Enables the planner's use of TID scan plans.||Query Tuning / Planner Method Configuration|true
escape_string_warning|bool|user|on|||||Warn about backslash escapes in ordinary string literals.||Version and Platform Compatibility / Previous PostgreSQL Versions|true
event_source|string|postmaster|PostgreSQL|||||Sets the application name used to identify PostgreSQL messages in the event log.||Reporting and Logging / Where to Log|true
exit_on_error|bool|user|off|||||Terminate session on any error.||Error Handling|true
external_pid_file|string|postmaster||||||Writes the postmaster PID to the specified file.||File Locations|true
extra_float_digits|integer|user|1||-15|3||Sets the number of digits displayed for floating-point values.|This affects real, double precision, and geometric data types. A zero or negative parameter value is added to the standard number of digits (FLT_DIG or DBL_DIG as appropriate). Any value greater than zero selects precise output mode.|Client Connection Defaults / Locale and Formatting|true
file_extend_method|enum|sighup|posix_fallocate||||{posix_fallocate,write_zeros}|Selects the method used for extending data files.||Resource Usage / Disk|true
from_collapse_limit|integer|user|8||1|2147483647||Sets the FROM-list size beyond which subqueries are not collapsed.|The planner will merge subqueries into upper queries if the resulting FROM list would have no more than this many items.|Query Tuning / Other Planner Options|true
fsync|bool|sighup|on|||||Forces synchronization of updates to disk.|The server will use the fsync() system call in several places to make sure that updates are physically written to disk. This ensures that a database cluster will recover to a consistent state after an operating system or hardware crash.|Write-Ahead Log / Settings|true
full_page_writes|bool|sighup|on|||||Writes full pages to WAL when first modified after a checkpoint.|A page write in process during an operating system crash might be only partially written to disk.  During recovery, the row changes stored in WAL are not enough to recover.  This option writes pages when first modified after a checkpoint to WAL so full recovery is possible.|Write-Ahead Log / Settings|true
geqo|bool|user|on|||||Enables genetic query optimization.|This algorithm attempts to do planning without exhaustive searching.|Query Tuning / Genetic Query Optimizer|true
geqo_effort|integer|user|5||1|10||GEQO: effort is used to set the default for other GEQO parameters.||Query Tuning / Genetic Query Optimizer|true
geqo_generations|integer|user|0||0|2147483647||GEQO: number of iterations of the algorithm.|Zero selects a suitable default value.|Query Tuning / Genetic Query Optimizer|true
geqo_pool_size|integer|user|0||0|2147483647||GEQO: number of individuals in the population.|Zero selects a suitable default value.|Query Tuning / Genetic Query Optimizer|true
geqo_seed|real|user|0||0|1||GEQO: seed for random path selection.||Query Tuning / Genetic Query Optimizer|true
geqo_selection_bias|real|user|2||1.5|2||GEQO: selective pressure within the population.||Query Tuning / Genetic Query Optimizer|true
geqo_threshold|integer|user|12||2|2147483647||Sets the threshold of FROM items beyond which GEQO is used.||Query Tuning / Genetic Query Optimizer|true
gin_fuzzy_search_limit|integer|user|0||0|2147483647||Sets the maximum allowed result for exact search by GIN.||Client Connection Defaults / Other Defaults|true
gin_pending_list_limit|integer|user|4096|kB|64|2147483647||Sets the maximum size of the pending list for GIN index.||Client Connection Defaults / Statement Behavior|true
gss_accept_delegation|bool|sighup|off|||||Sets whether GSSAPI delegation should be accepted from the client.||Connections and Authentication / Authentication|true
hash_mem_multiplier|real|user|2||1|1000||Multiple of work_mem to use for hash tables.||Resource Usage / Memory|true
hba_file|string|postmaster||||||Sets the server's "hba" configuration file.||File Locations|true
hot_standby|bool|postmaster|on|||||Allows connections and queries during recovery.||Replication / Standby Servers|true
hot_standby_feedback|bool|sighup|off|||||Allows feedback from a hot standby to the primary that will avoid query conflicts.||Replication / Standby Servers|true
huge_page_size|integer|postmaster|0|kB|0|2147483647||The size of huge page that should be requested.||Resource Usage / Memory|true
huge_pages|enum|postmaster|try||||{off,on,try}|Use of huge pages on Linux or Windows.||Resource Usage / Memory|true
icu_validation_level|enum|user|warning||||{disabled,debug5,debug4,debug3,debug2,debug1,log,notice,warning,error}|Log level for reporting invalid ICU locale strings.||Client Connection Defaults / Locale and Formatting|true
ident_file|string|postmaster||||||Sets the server's "ident" configuration file.||File Locations|true
idle_in_transaction_session_timeout|integer|user|0|ms|0|2147483647||Sets the maximum allowed idle time between queries, when in a transaction.|A value of 0 turns off the timeout.|Client Connection Defaults / Statement Behavior|true
idle_session_timeout|integer|user|0|ms|0|2147483647||Sets the maximum allowed idle time between queries, when not in a transaction.|A value of 0 turns off the timeout.|Client Connection Defaults / Statement Behavior|true
ignore_checksum_failure|bool|superuser|off|||||Continues processing after a checksum failure.|Detection of a checksum failure normally causes PostgreSQL to report an error, aborting the current transaction. Setting ignore_checksum_failure to true causes the system to ignore the failure (but still report a warning), and continue processing. This behavior could cause crashes or other serious problems. Only has an effect if checksums are enabled.|Developer Options|true
ignore_invalid_pages|bool|postmaster|off|||||Continues recovery after an invalid pages failure.|Detection of WAL records having references to invalid pages during recovery causes PostgreSQL to raise a PANIC-level error, aborting the recovery. Setting ignore_invalid_pages to true causes the system to ignore invalid page references in WAL records (but still report a warning), and continue recovery. This behavior may cause crashes, data loss, propagate or hide corruption, or other serious problems. Only has an effect during recovery or in standby mode.|Developer Options|true
ignore_system_indexes|bool|backend|off|||||Disables reading from system indexes.|It does not prevent updating the indexes, so it is safe to use.  The worst consequence is slowness.|Developer Options|true
in_hot_standby|bool|internal|off|||||Shows whether hot standby is currently active.||Preset Options|true
integer_datetimes|bool|internal|on|||||Shows whether datetimes are integer based.||Preset Options|true
IntervalStyle|enum|user|postgres||||{postgres,postgres_verbose,sql_standard,iso_8601}|Sets the display format for interval values.||Client Connection Defaults / Locale and Formatting|true
is_superuser|bool|internal|off|||||Shows whether the current user is a superuser.||Ungrouped|false
jit|bool|user|on|||||Allow JIT compilation.||Query Tuning / Other Planner Options|true
jit_above_cost|real|user|100000||-1|1.79769e+308||Perform JIT compilation if query is more expensive.|-1 disables JIT compilation.|Query Tuning / Planner Cost Constants|true
jit_debugging_support|bool|superuser-backend|off|||||Register JIT-compiled functions with debugger.||Developer Options|true
jit_dump_bitcode|bool|superuser|off|||||Write out LLVM bitcode to facilitate JIT debugging.||Developer Options|true
jit_expressions|bool|user|on|||||Allow JIT compilation of expressions.||Developer Options|true
jit_inline_above_cost|real|user|500000||-1|1.79769e+308||Perform JIT inlining if query is more expensive.|-1 disables inlining.|Query Tuning / Planner Cost Constants|true
jit_optimize_above_cost|real|user|500000||-1|1.79769e+308||Optimize JIT-compiled functions if query is more expensive.|-1 disables optimization.|Query Tuning / Planner Cost Constants|true
jit_profiling_support|bool|superuser-backend|off|||||Register JIT-compiled functions with perf profiler.||Developer Options|true
jit_provider|string|postmaster|llvmjit|||||JIT provider to use.||Client Connection Defaults / Shared Library Preloading|true
jit_tuple_deforming|bool|user|on|||||Allow JIT compilation of tuple deforming.||Developer Options|true
join_collapse_limit|integer|user|8||1|2147483647||Sets the FROM-list size beyond which JOIN constructs are not flattened.|The planner will flatten explicit JOIN constructs into lists of FROM items whenever a list of no more than this many items would result.|Query Tuning / Other Planner Options|true
krb_caseins_users|bool|sighup|off|||||Sets whether Kerberos and GSSAPI user names should be treated as case-insensitive.||Connections and Authentication / Authentication|true
krb_server_keyfile|string|sighup|FILE:/usr/local/etc/postgresql/krb5.keytab|||||Sets the location of the Kerberos server key file.||Connections and Authentication / Authentication|true
lc_messages|string|superuser||||||Sets the language in which messages are displayed.||Client Connection Defaults / Locale and Formatting|true
lc_monetary|string|user|C|||||Sets the locale for formatting monetary amounts.||Client Connection Defaults / Locale and Formatting|true
lc_numeric|string|user|C|||||Sets the locale for formatting numbers.||Client Connection Defaults / Locale and Formatting|true
lc_time|string|user|C|||||Sets the locale for formatting date and time values.||Client Connection Defaults / Locale and Formatting|true
listen_addresses|string|postmaster|localhost|||||Sets the host name or IP address(es) to listen to.||Connections and Authentication / Connection Settings|true
lo_compat_privileges|bool|superuser|off|||||Enables backward compatibility mode for privilege checks on large objects.|Skips privilege checks when reading or modifying large objects, for compatibility with PostgreSQL releases prior to 9.0.|Version and Platform Compatibility / Previous PostgreSQL Versions|true
local_preload_libraries|string|user||||||Lists unprivileged shared libraries to preload into each backend.||Client Connection Defaults / Shared Library Preloading|true
lock_timeout|integer|user|0|ms|0|2147483647||Sets the maximum allowed duration of any wait for a lock.|A value of 0 turns off the timeout.|Client Connection Defaults / Statement Behavior|true
log_autovacuum_min_duration|integer|sighup|600000|ms|-1|2147483647||Sets the minimum execution time above which autovacuum actions will be logged.|Zero prints all actions. -1 turns autovacuum logging off.|Reporting and Logging / What to Log|true
log_checkpoints|bool|sighup|on|||||Logs each checkpoint.||Reporting and Logging / What to Log|true
log_connections|bool|superuser-backend|off|||||Logs each successful connection.||Reporting and Logging / What to Log|true
log_destination|string|sighup|stderr|||||Sets the destination for server log output.|Valid values are combinations of "stderr", "syslog", "csvlog", "jsonlog", and "eventlog", depending on the platform.|Reporting and Logging / Where to Log|true
log_directory|string|sighup|log|||||Sets the destination directory for log files.|Can be specified as relative to the data directory or as absolute path.|Reporting and Logging / Where to Log|true
log_disconnections|bool|superuser-backend|off|||||Logs end of a session, including duration.||Reporting and Logging / What to Log|true
log_duration|bool|superuser|off|||||Logs the duration of each completed SQL statement.||Reporting and Logging / What to Log|true
log_error_verbosity|enum|superuser|default||||{terse,default,verbose}|Sets the verbosity of logged messages.||Reporting and Logging / What to Log|true
log_executor_stats|bool|superuser|off|||||Writes executor performance statistics to the server log.||Statistics / Monitoring|true
log_file_mode|integer|sighup|384||0|511||Sets the file permissions for log files.|The parameter value is expected to be a numeric mode specification in the form accepted by the chmod and umask system calls. (To use the customary octal format the number must start with a 0 (zero).)|Reporting and Logging / Where to Log|true
log_filename|string|sighup|postgresql-%Y-%m-%d_%H%M%S.log|||||Sets the file name pattern for log files.||Reporting and Logging / Where to Log|true
log_hostname|bool|sighup|off|||||Logs the host name in the connection logs.|By default, connection logs only show the IP address of the connecting host. If you want them to show the host name you can turn this on, but depending on your host name resolution setup it might impose a non-negligible performance penalty.|Reporting and Logging / What to Log|true
log_line_prefix|string|sighup|%m [%p] |||||Controls information prefixed to each log line.|If blank, no prefix is used.|Reporting and Logging / What to Log|true
log_lock_waits|bool|superuser|off|||||Logs long lock waits.||Reporting and Logging / What to Log|true
log_min_duration_sample|integer|superuser|-1|ms|-1|2147483647||Sets the minimum execution time above which a sample of statements will be logged. Sampling is determined by log_statement_sample_rate.|Zero logs a sample of all queries. -1 turns this feature off.|Reporting and Logging / When to Log|true
log_min_duration_statement|integer|superuser|-1|ms|-1|2147483647||Sets the minimum execution time above which all statements will be logged.|Zero prints all queries. -1 turns this feature off.|Reporting and Logging / When to Log|true
log_min_error_statement|enum|superuser|error||||{debug5,debug4,debug3,debug2,debug1,info,notice,warning,error,log,fatal,panic}|Causes all statements generating error at or above this level to be logged.|Each level includes all the levels that follow it. The later the level, the fewer messages are sent.|Reporting and Logging / When to Log|true
log_min_messages|enum|superuser|warning||||{debug5,debug4,debug3,debug2,debug1,info,notice,warning,error,log,fatal,panic}|Sets the message levels that are logged.|Each level includes all the levels that follow it. The later the level, the fewer messages are sent.|Reporting and Logging / When to Log|true
log_parameter_max_length|integer|superuser|-1|B|-1|1073741823||Sets the maximum length in bytes of data logged for bind parameter values when logging statements.|-1 to print values in full.|Reporting and Logging / What to Log|true
log_parameter_max_length_on_error|integer|user|0|B|-1|1073741823||Sets the maximum length in bytes of data logged for bind parameter values when logging statements, on error.|-1 to print values in full.|Reporting and Logging / What to Log|true
log_parser_stats|bool|superuser|off|||||Writes parser performance statistics to the server log.||Statistics / Monitoring|true
log_planner_stats|bool|superuser|off|||||Writes planner performance statistics to the server log.||Statistics / Monitoring|true
log_recovery_conflict_waits|bool|sighup|off|||||Logs standby recovery conflict waits.||Reporting and Logging / What to Log|true
log_replication_commands|bool|superuser|off|||||Logs each replication command.||Reporting and Logging / What to Log|true
log_rotation_age|integer|sighup|1440|min|0|35791394||Sets the amount of time to wait before forcing log file rotation.||Reporting and Logging / Where to Log|true
log_rotation_size|integer|sighup|10240|kB|0|2097151||Sets the maximum size a log file can reach before being rotated.||Reporting and Logging / Where to Log|true
log_startup_progress_interval|integer|sighup|10000|ms|0|2147483647||Time between progress updates for long-running startup operations.|0 turns this feature off.|Reporting and Logging / When to Log|true
log_statement|enum|superuser|none||||{none,ddl,mod,all}|Sets the type of statements logged.||Reporting and Logging / What to Log|true
log_statement_sample_rate|real|superuser|1||0|1||Fraction of statements exceeding log_min_duration_sample to be logged.|Use a value between 0.0 (never log) and 1.0 (always log).|Reporting and Logging / When to Log|true
log_statement_stats|bool|superuser|off|||||Writes cumulative performance statistics to the server log.||Statistics / Monitoring|true
log_temp_files|integer|superuser|-1|kB|-1|2147483647||Log the use of temporary files larger than this number of kilobytes.|Zero logs all files. The default is -1 (turning this feature off).|Reporting and Logging / What to Log|true
log_timezone|string|sighup|GMT|||||Sets the time zone to use in log messages.||Reporting and Logging / What to Log|true
log_transaction_sample_rate|real|superuser|0||0|1||Sets the fraction of transactions from which to log all statements.|Use a value between 0.0 (never log) and 1.0 (log all statements for all transactions).|Reporting and Logging / When to Log|true
log_truncate_on_rotation|bool|sighup|off|||||Truncate existing log files of same name during log rotation.||Reporting and Logging / Where to Log|true
logging_collector|bool|postmaster|off|||||Start a subprocess to capture stderr, csvlog and/or jsonlog into log files.||Reporting and Logging / Where to Log|true
logical_decoding_work_mem|integer|user|65536|kB|64|2147483647||Sets the maximum memory to be used for logical decoding.|This much memory can be used by each internal reorder buffer before spilling to disk.|Resource Usage / Memory|true
maintenance_io_concurrency|integer|user|10||0|1000||A variant of effective_io_concurrency that is used for maintenance work.||Resource Usage / Asynchronous Behavior|true
maintenance_work_mem|integer|user|65536|kB|1024|2147483647||Sets the maximum memory to be used for maintenance operations.|This includes operations such as VACUUM and CREATE INDEX.|Resource Usage / Memory|true
max_connections|integer|postmaster|100||1|262143||Sets the maximum number of concurrent connections.||Connections and Authentication / Connection Settings|true
max_files_per_process|integer|postmaster|1000||64|2147483647||Sets the maximum number of simultaneously open files for each server process.||Resource Usage / Kernel Resources|true
max_function_args|integer|internal|100||100|100||Shows the maximum number of function arguments.||Preset Options|true
max_identifier_length|integer|internal|63||63|63||Shows the maximum identifier length.||Preset Options|true
max_index_keys|integer|internal|32||32|32||Shows the maximum number of index keys.||Preset Options|true
max_locks_per_transaction|integer|postmaster|64||10|2147483647||Sets the maximum number of locks per transaction.|The shared lock table is sized on the assumption that at most max_locks_per_transaction objects per server process or prepared transaction will need to be locked at any one time.|Lock Management|true
max_logical_replication_workers|integer|postmaster|4||0|262143||Maximum number of logical replication worker processes.||Replication / Subscribers|true
max_parallel_apply_workers_per_subscription|integer|sighup|2||0|1024||Maximum number of parallel apply workers per subscription.||Replication / Subscribers|true
max_parallel_maintenance_workers|integer|user|2||0|1024||Sets the maximum number of parallel processes per maintenance operation.||Resource Usage / Asynchronous Behavior|true
max_parallel_workers|integer|user|8||0|1024||Sets the maximum number of parallel workers that can be active at one time.||Resource Usage / Asynchronous Behavior|true
max_parallel_workers_per_gather|integer|user|2||0|1024||Sets the maximum number of parallel processes per executor node.||Resource Usage / Asynchronous Behavior|true
max_pred_locks_per_page|integer|sighup|2||0|2147483647||Sets the maximum number of predicate-locked tuples per page.|If more than this number of tuples on the same page are locked by a connection, those locks are replaced by a page-level lock.|Lock Management|true
max_pred_locks_per_relation|integer|sighup|-2||-2147483648|2147483647||Sets the maximum number of predicate-locked pages and tuples per relation.|If more than this total of pages and tuples in the same relation are locked by a connection, those locks are replaced by a relation-level lock.|Lock Management|true
max_pred_locks_per_transaction|integer|postmaster|64||10|2147483647||Sets the maximum number of predicate locks per transaction.|The shared predicate lock table is sized on the assumption that at most max_pred_locks_per_transaction objects per server process or prepared transaction will need to be locked at any one time.|Lock Management|true
max_prepared_transactions|integer|postmaster|0||0|262143||Sets the maximum number of simultaneously prepared transactions.||Resource Usage / Memory|true
max_replication_slots|integer|postmaster|10||0|262143||Sets the maximum number of simultaneously defined replication slots.||Replication / Sending Servers|true
max_slot_wal_keep_size|integer|sighup|-1|MB|-1|2147483647||Sets the maximum WAL size that can be reserved by replication slots.|Replication slots will be marked as failed, and segments released for deletion or recycling, if this much space is occupied by WAL on disk.|Replication / Sending Servers|true
max_stack_depth|integer|superuser|100|kB|100|2147483647||Sets the maximum stack depth, in kilobytes.||Resource Usage / Memory|true
max_standby_archive_delay|integer|sighup|30000|ms|-1|2147483647||Sets the maximum delay before canceling queries when a hot standby server is processing archived WAL data.||Replication / Standby Servers|true
max_standby_streaming_delay|integer|sighup|30000|ms|-1|2147483647||Sets the maximum delay before canceling queries when a hot standby server is processing streamed WAL data.||Replication / Standby Servers|true
max_sync_workers_per_subscription|integer|sighup|2||0|262143||Maximum number of table synchronization workers per subscription.||Replication / Subscribers|true
max_wal_senders|integer|postmaster|10||0|262143||Sets the maximum number of simultaneously running WAL sender processes.||Replication / Sending Servers|true
max_wal_size|integer|sighup|1024|MB|2|2147483647||Sets the WAL size that triggers a checkpoint.||Write-Ahead Log / Checkpoints|true
max_worker_processes|integer|postmaster|8||0|262143||Maximum number of concurrent worker processes.||Resource Usage / Asynchronous Behavior|true
min_dynamic_shared_memory|integer|postmaster|0|MB|0|2147483647||Amount of dynamic shared memory reserved at startup.||Resource Usage / Memory|true
min_parallel_index_scan_size|integer|user|64|8kB|0|715827882||Sets the minimum amount of index data for a parallel scan.|If the planner estimates that it will read a number of index pages too small to reach this limit, a parallel scan will not be considered.|Query Tuning / Planner Cost Constants|true
min_parallel_table_scan_size|integer|user|1024|8kB|0|715827882||Sets the minimum amount of table data for a parallel scan.|If the planner estimates that it will read a number of table pages too small to reach this limit, a parallel scan will not be considered.|Query Tuning / Planner Cost Constants|true
min_wal_size|integer|sighup|80|MB|2|2147483647||Sets the minimum size to shrink the WAL to.||Write-Ahead Log / Checkpoints|true
old_snapshot_threshold|integer|postmaster|-1|min|-1|86400||Time before a snapshot is too old to read pages changed after the snapshot was taken.|A value of -1 disables this feature.|Resource Usage / Asynchronous Behavior|true
output_plugin_libraries|string|superuser|pgoutput, test_decoding|||||Lists libraries that may be named as logical decoding output plugins.|Users with REPLICATION privileges may only use plugins in this list when creating logical replication slots.|Replication / Sending Servers|true
parallel_leader_participation|bool|user|on|||||Controls whether Gather and Gather Merge also run subplans.|Should gather nodes also run subplans or just gather tuples?|Resource Usage / Asynchronous Behavior|true
parallel_setup_cost|real|user|1000||0|1.79769e+308||Sets the planner's estimate of the cost of starting up worker processes for parallel query.||Query Tuning / Planner Cost Constants|true
parallel_tuple_cost|real|user|0.1||0|1.79769e+308||Sets the planner's estimate of the cost of passing each tuple (row) from worker to leader backend.||Query Tuning / Planner Cost Constants|true
password_encryption|enum|user|scram-sha-256||||{md5,scram-sha-256}|Chooses the algorithm for encrypting passwords.||Connections and Authentication / Authentication|true
plan_cache_mode|enum|user|auto||||{auto,force_generic_plan,force_custom_plan}|Controls the planner's selection of custom or generic plan.|Prepared statements can have custom and generic plans, and the planner will attempt to choose which is better.  This can be set to override the default behavior.|Query Tuning / Other Planner Options|true
port|integer|postmaster|5432||1|65535||Sets the TCP port the server listens on.||Connections and Authentication / Connection Settings|true
post_auth_delay|integer|backend|0|s|0|2147||Sets the amount of time to wait after authentication on connection startup.|This allows attaching a debugger to the process.|Developer Options|true
pre_auth_delay|integer|sighup|0|s|0|60||Sets the amount of time to wait before authentication on connection startup.|This allows attaching a debugger to the process.|Developer Options|true
primary_conninfo|string|sighup||||||Sets the connection string to be used to connect to the sending server.||Replication / Standby Servers|true
primary_slot_name|string|sighup||||||Sets the name of the replication slot to use on the sending server.||Replication / Standby Servers|true
quote_all_identifiers|bool|user|off|||||When generating SQL fragments, quote all identifiers.||Version and Platform Compatibility / Previous PostgreSQL Versions|true
random_page_cost|real|user|4||0|1.79769e+308||Sets the planner's estimate of the cost of a nonsequentially fetched disk page.||Query Tuning / Planner Cost Constants|true
recovery_end_command|string|sighup||||||Sets the shell command that will be executed once at the end of recovery.||Write-Ahead Log / Archive Recovery|true
recovery_init_sync_method|enum|sighup|fsync||||{fsync,syncfs}|Sets the method for synchronizing the data directory before crash recovery.||Error Handling|true
recovery_min_apply_delay|integer|sighup|0|ms|0|2147483647||Sets the minimum delay for applying changes during recovery.||Replication / Standby Servers|true
recovery_prefetch|enum|sighup|try||||{off,on,try}|Prefetch referenced blocks during recovery.|Look ahead in the WAL to find references to uncached data.|Write-Ahead Log / Recovery|true
recovery_target|string|postmaster||||||Set to "immediate" to end recovery as soon as a consistent state is reached.||Write-Ahead Log / Recovery Target|true
recovery_target_action|enum|postmaster|pause||||{pause,promote,shutdown}|Sets the action to perform upon reaching the recovery target.||Write-Ahead Log / Recovery Target|true
recovery_target_inclusive|bool|postmaster|on|||||Sets whether to include or exclude transaction with recovery target.||Write-Ahead Log / Recovery Target|true
recovery_target_lsn|string|postmaster||||||Sets the LSN of the write-ahead log location up to which recovery will proceed.||Write-Ahead Log / Recovery Target|true
recovery_target_name|string|postmaster||||||Sets the named restore point up to which recovery will proceed.||Write-Ahead Log / Recovery Target|true
recovery_target_time|string|postmaster||||||Sets the time stamp up to which recovery will proceed.||Write-Ahead Log / Recovery Target|true
recovery_target_timeline|string|postmaster|latest|||||Specifies the timeline to recover into.||Write-Ahead Log / Recovery Target|true
recovery_target_xid|string|postmaster||||||Sets the transaction ID up to which recovery will proceed.||Write-Ahead Log / Recovery Target|true
recursive_worktable_factor|real|user|10||0.001|1e+06||Sets the planner's estimate of the average size of a recursive query's working table.||Query Tuning / Other Planner Options|true
remove_temp_files_after_crash|bool|sighup|on|||||Remove temporary files after backend crash.||Developer Options|true
reserved_connections|integer|postmaster|0||0|262143||Sets the number of connection slots reserved for roles with privileges of pg_use_reserved_connections.||Connections and Authentication / Connection Settings|true
restart_after_crash|bool|sighup|on|||||Reinitialize server after backend crash.||Error Handling|true
restore_command|string|sighup||||||Sets the shell command that will be called to retrieve an archived WAL file.||Write-Ahead Log / Archive Recovery|true
restrict_nonsystem_relation_kind|string|user||||||Prohibits access to non-system relations of specified kinds.||Client Connection Defaults / Statement Behavior|true
role|string|user|none|||||Sets the current role.||Ungrouped|false
row_security|bool|user|on|||||Enable row security.|When enabled, row security will be applied to all users.|Client Connection Defaults / Statement Behavior|true
scram_iterations|integer|user|4096||1|2147483647||Sets the iteration count for SCRAM secret generation.||Connections and Authentication / Authentication|true
search_path|string|user|"$user", public|||||Sets the schema search order for names that are not schema-qualified.||Client Connection Defaults / Statement Behavior|true
seed|real|user|0||-1|1||Sets the seed for random-number generation.||Ungrouped|false
segment_size|integer|internal|131072|8kB|131072|131072||Shows the number of pages per disk file.||Preset Options|true
send_abort_for_crash|bool|sighup|off|||||Send SIGABRT not SIGQUIT to child processes after backend crash.||Developer Options|true
send_abort_for_kill|bool|sighup|off|||||Send SIGABRT not SIGKILL to stuck child processes.||Developer Options|true
seq_page_cost|real|user|1||0|1.79769e+308||Sets the planner's estimate of the cost of a sequentially fetched disk page.||Query Tuning / Planner Cost Constants|true
server_encoding|string|internal|SQL_ASCII|||||Shows the server (database) character set encoding.||Preset Options|true
server_version|string|internal|16.16|||||Shows the server version.||Preset Options|true
server_version_num|integer|internal|160016||160016|160016||Shows the server version as an integer.||Preset Options|true
session_authorization|string|user||||||Sets the session user name.||Ungrouped|false
session_preload_libraries|string|superuser||||||Lists shared libraries to preload into each backend.||Client Connection Defaults / Shared Library Preloading|true
session_replication_role|enum|superuser|origin||||{origin,replica,local}|Sets the session's behavior for triggers and rewrite rules.||Client Connection Defaults / Statement Behavior|true
shared_buffers|integer|postmaster|16384|8kB|16|1073741823||Sets the number of shared memory buffers used by the server.||Resource Usage / Memory|true
shared_memory_size|integer|internal|0|MB|0|2147483647||Shows the size of the server's main shared memory area (rounded up to the nearest MB).||Preset Options|true
shared_memory_size_in_huge_pages|integer|internal|-1||-1|2147483647||Shows the number of huge pages needed for the main shared memory area.|-1 indicates that the value could not be determined.|Preset Options|true
shared_memory_type|enum|postmaster|mmap||||{sysv,mmap}|Selects the shared memory implementation used for the main shared memory region.||Resource Usage / Memory|true
shared_preload_libraries|string|postmaster||||||Lists shared libraries to preload into server.||Client Connection Defaults / Shared Library Preloading|true
ssl|bool|sighup|off|||||Enables SSL connections.||Connections and Authentication / SSL|true
ssl_ca_file|string|sighup||||||Location of the SSL certificate authority file.||Connections and Authentication / SSL|true
ssl_cert_file|string|sighup|server.crt|||||Location of the SSL server certificate file.||Connections and Authentication / SSL|true
ssl_ciphers|string|sighup|HIGH:MEDIUM:+3DES:!aNULL|||||Sets the list of allowed SSL ciphers.||Connections and Authentication / SSL|true
ssl_crl_dir|string|sighup||||||Location of the SSL certificate revocation list directory.||Connections and Authentication / SSL|true
ssl_crl_file|string|sighup||||||Location of the SSL certificate revocation list file.||Connections and Authentication / SSL|true
ssl_dh_params_file|string|sighup||||||Location of the SSL DH parameters file.||Connections and Authentication / SSL|true
ssl_ecdh_curve|string|sighup|prime256v1|||||Sets the curve to use for ECDH.||Connections and Authentication / SSL|true
ssl_key_file|string|sighup|server.key|||||Location of the SSL server private key file.||Connections and Authentication / SSL|true
ssl_library|string|internal|OpenSSL|||||Shows the name of the SSL library.||Preset Options|true
ssl_max_protocol_version|enum|sighup|||||{"",TLSv1,TLSv1.1,TLSv1.2,TLSv1.3}|Sets the maximum SSL/TLS protocol version to use.||Connections and Authentication / SSL|true
ssl_min_protocol_version|enum|sighup|TLSv1.2||||{TLSv1,TLSv1.1,TLSv1.2,TLSv1.3}|Sets the minimum SSL/TLS protocol version to use.||Connections and Authentication / SSL|true
ssl_passphrase_command|string|sighup||||||Command to obtain passphrases for SSL.||Connections and Authentication / SSL|true
ssl_passphrase_command_supports_reload|bool|sighup|off|||||Controls whether ssl_passphrase_command is called during server reload.||Connections and Authentication / SSL|true
ssl_prefer_server_ciphers|bool|sighup|on|||||Give priority to server ciphersuite order.||Connections and Authentication / SSL|true
ssl_renegotiation_limit|integer|user|0||0|0||SSL renegotiation is no longer supported; this can only be 0.||Version and Platform Compatibility / Previous PostgreSQL Versions|false
standard_conforming_strings|bool|user|on|||||Causes '...' strings to treat backslashes literally.||Version and Platform Compatibility / Previous PostgreSQL Versions|true
statement_timeout|integer|user|0|ms|0|2147483647||Sets the maximum allowed duration of any statement.|A value of 0 turns off the timeout.|Client Connection Defaults / Statement Behavior|true
stats_fetch_consistency|enum|user|cache||||{none,cache,snapshot}|Sets the consistency of accesses to statistics data.||Statistics / Cumulative Query and Index Statistics|true
superuser_reserved_connections|integer|postmaster|3||0|262143||Sets the number of connection slots reserved for superusers.||Connections and Authentication / Connection Settings|true
synchronize_seqscans|bool|user|on|||||Enable synchronized sequential scans.||Version and Platform Compatibility / Previous PostgreSQL Versions|true
synchronous_commit|enum|user|on||||{local,remote_write,remote_apply,on,off}|Sets the current transaction's synchronization level.||Write-Ahead Log / Settings|true
synchronous_standby_names|string|sighup||||||Number of synchronous standbys and list of names of potential synchronous ones.||Replication / Primary Server|true
syslog_facility|enum|sighup|local0||||{local0,local1,local2,local3,local4,local5,local6,local7}|Sets the syslog "facility" to be used when syslog enabled.||Reporting and Logging / Where to Log|true
syslog_ident|string|sighup|postgres|||||Sets the program name used to identify PostgreSQL messages in syslog.||Reporting and Logging / Where to Log|true
syslog_sequence_numbers|bool|sighup|on|||||Add sequence number to syslog messages to avoid duplicate suppression.||Reporting and Logging / Where to Log|true
syslog_split_messages|bool|sighup|on|||||Split messages sent to syslog by lines and to fit into 1024 bytes.||Reporting and Logging / Where to Log|true
tcp_keepalives_count|integer|user|0||0|2147483647||Maximum number of TCP keepalive retransmits.|Number of consecutive keepalive retransmits that can be lost before a connection is considered dead. A value of 0 uses the system default.|Connections and Authentication / TCP Settings|true
tcp_keepalives_idle|integer|user|0|s|0|2147483647||Time between issuing TCP keepalives.|A value of 0 uses the system default.|Connections and Authentication / TCP Settings|true
tcp_keepalives_interval|integer|user|0|s|0|2147483647||Time between TCP keepalive retransmits.|A value of 0 uses the system default.|Connections and Authentication / TCP Settings|true
tcp_user_timeout|integer|user|0|ms|0|2147483647||TCP user timeout.|A value of 0 uses the system default.|Connections and Authentication / TCP Settings|true
temp_buffers|integer|user|1024|8kB|100|1073741823||Sets the maximum number of temporary buffers used by each session.||Resource Usage / Memory|true
temp_file_limit|integer|superuser|-1|kB|-1|2147483647||Limits the total size of all temporary files used by each process.|-1 means no limit.|Resource Usage / Disk|true
temp_tablespaces|string|user||||||Sets the tablespace(s) to use for temporary tables and sort files.||Client Connection Defaults / Statement Behavior|true
TimeZone|string|user|GMT|||||Sets the time zone for displaying and interpreting time stamps.||Client Connection Defaults / Locale and Formatting|true
timezone_abbreviations|string|user||||||Selects a file of time zone abbreviations.||Client Connection Defaults / Locale and Formatting|true
trace_notify|bool|user|off|||||Generates debugging output for LISTEN and NOTIFY.||Developer Options|true
trace_recovery_messages|enum|sighup|log||||{debug5,debug4,debug3,debug2,debug1,log,notice,warning,error}|Enables logging of recovery-related debugging information.|Each level includes all the levels that follow it. The later the level, the fewer messages are sent.|Developer Options|true
trace_sort|bool|user|off|||||Emit information about resource usage in sorting.||Developer Options|true
track_activities|bool|superuser|on|||||Collects information about executing commands.|Enables the collection of information on the currently executing command of each session, along with the time at which that command began execution.|Statistics / Cumulative Query and Index Statistics|true
track_activity_query_size|integer|postmaster|1024|B|100|1048576||Sets the size reserved for pg_stat_activity.query, in bytes.||Statistics / Cumulative Query and Index Statistics|true
track_commit_timestamp|bool|postmaster|off|||||Collects transaction commit time.||Replication / Sending Servers|true
track_counts|bool|superuser|on|||||Collects statistics on database activity.||Statistics / Cumulative Query and Index Statistics|true
track_functions|enum|superuser|none||||{none,pl,all}|Collects function-level statistics on database activity.||Statistics / Cumulative Query and Index Statistics|true
track_io_timing|bool|superuser|off|||||Collects timing statistics for database I/O activity.||Statistics / Cumulative Query and Index Statistics|true
track_wal_io_timing|bool|superuser|off|||||Collects timing statistics for WAL I/O activity.||Statistics / Cumulative Query and Index Statistics|true
transaction_deferrable|bool|user|off|||||Whether to defer a read-only serializable transaction until it can be executed with no possible serialization failures.||Client Connection Defaults / Statement Behavior|true
transaction_isolation|enum|user|read committed||||{serializable,"repeatable read","read committed","read uncommitted"}|Sets the current transaction's isolation level.||Client Connection Defaults / Statement Behavior|true
transaction_read_only|bool|user|off|||||Sets the current transaction's read-only status.||Client Connection Defaults / Statement Behavior|true
transform_null_equals|bool|user|off|||||Treats "expr=NULL" as "expr IS NULL".|When turned on, expressions of the form expr = NULL (or NULL = expr) are treated as expr IS NULL, that is, they return true if expr evaluates to the null value, and false otherwise. The correct behavior of expr = NULL is to always return null (unknown).|Version and Platform Compatibility / Other Platforms and Clients|true
unix_socket_directories|string|postmaster|/run/postgresql|||||Sets the directories where Unix-domain sockets will be created.||Connections and Authentication / Connection Settings|true
unix_socket_group|string|postmaster||||||Sets the owning group of the Unix-domain socket.|The owning user of the socket is always the user that starts the server.|Connections and Authentication / Connection Settings|true
unix_socket_permissions|integer|postmaster|511||0|511||Sets the access permissions of the Unix-domain socket.|Unix-domain sockets use the usual Unix file system permission set. The parameter value is expected to be a numeric mode specification in the form accepted by the chmod and umask system calls. (To use the customary octal format the number must start with a 0 (zero).)|Connections and Authentication / Connection Settings|true
update_process_title|bool|superuser|on|||||Updates the process title to show the active SQL command.|Enables updating of the process title every time a new SQL command is received by the server.|Reporting and Logging / Process Title|true
vacuum_buffer_usage_limit|integer|user|256|kB|0|16777216||Sets the buffer pool size for VACUUM, ANALYZE, and autovacuum.||Resource Usage / Memory|true
vacuum_cost_delay|real|user|0|ms|0|100||Vacuum cost delay in milliseconds.||Resource Usage / Cost-Based Vacuum Delay|true
vacuum_cost_limit|integer|user|200||1|10000||Vacuum cost amount available before napping.||Resource Usage / Cost-Based Vacuum Delay|true
vacuum_cost_page_dirty|integer|user|20||0|10000||Vacuum cost for a page dirtied by vacuum.||Resource Usage / Cost-Based Vacuum Delay|true
vacuum_cost_page_hit|integer|user|1||0|10000||Vacuum cost for a page found in the buffer cache.||Resource Usage / Cost-Based Vacuum Delay|true
vacuum_cost_page_miss|integer|user|2||0|10000||Vacuum cost for a page not found in the buffer cache.||Resource Usage / Cost-Based Vacuum Delay|true
vacuum_failsafe_age|integer|user|1600000000||0|2100000000||Age at which VACUUM should trigger failsafe to avoid a wraparound outage.||Client Connection Defaults / Statement Behavior|true
vacuum_freeze_min_age|integer|user|50000000||0|1000000000||Minimum age at which VACUUM should freeze a table row.||Client Connection Defaults / Statement Behavior|true
vacuum_freeze_table_age|integer|user|150000000||0|2000000000||Age at which VACUUM should scan whole table to freeze tuples.||Client Connection Defaults / Statement Behavior|true
vacuum_multixact_failsafe_age|integer|user|1600000000||0|2100000000||Multixact age at which VACUUM should trigger failsafe to avoid a wraparound outage.||Client Connection Defaults / Statement Behavior|true
vacuum_multixact_freeze_min_age|integer|user|5000000||0|1000000000||Minimum age at which VACUUM should freeze a MultiXactId in a table row.||Client Connection Defaults / Statement Behavior|true
vacuum_multixact_freeze_table_age|integer|user|150000000||0|2000000000||Multixact age at which VACUUM should scan whole table to freeze tuples.||Client Connection Defaults / Statement Behavior|true
wal_block_size|integer|internal|8192||8192|8192||Shows the block size in the write ahead log.||Preset Options|true
wal_buffers|integer|postmaster|-1|8kB|-1|262143||Sets the number of disk-page buffers in shared memory for WAL.||Write-Ahead Log / Settings|true
wal_compression|enum|superuser|off||||{pglz,lz4,zstd,on,off}|Compresses full-page writes written in WAL file with specified method.||Write-Ahead Log / Settings|true
wal_consistency_checking|string|superuser||||||Sets the WAL resource managers for which WAL consistency checks are done.|Full-page images will be logged for all data blocks and cross-checked against the results of WAL replay.|Developer Options|true
wal_decode_buffer_size|integer|postmaster|524288|B|65536|1073741823||Buffer size for reading ahead in the WAL during recovery.|Maximum distance to read ahead in the WAL to prefetch referenced data blocks.|Write-Ahead Log / Recovery|true
wal_init_zero|bool|superuser|on|||||Writes zeroes to new WAL files before first use.||Write-Ahead Log / Settings|true
wal_keep_size|integer|sighup|0|MB|0|2147483647||Sets the size of WAL files held for standby servers.||Replication / Sending Servers|true
wal_level|enum|postmaster|replica||||{minimal,replica,logical}|Sets the level of information written to the WAL.||Write-Ahead Log / Settings|true
wal_log_hints|bool|postmaster|off|||||Writes full pages to WAL when first modified after a checkpoint, even for a non-critical modification.||Write-Ahead Log / Settings|true
wal_receiver_create_temp_slot|bool|sighup|off|||||Sets whether a WAL receiver should create a temporary replication slot if no permanent slot is configured.||Replication / Standby Servers|true
wal_receiver_status_interval|integer|sighup|10|s|0|2147483||Sets the maximum interval between WAL receiver status reports to the sending server.||Replication / Standby Servers|true
wal_receiver_timeout|integer|sighup|60000|ms|0|2147483647||Sets the maximum wait time to receive data from the sending server.||Replication / Standby Servers|true
wal_recycle|bool|superuser|on|||||Recycles WAL files by renaming them.||Write-Ahead Log / Settings|true
wal_retrieve_retry_interval|integer|sighup|5000|ms|1|2147483647||Sets the time to wait before retrying to retrieve WAL after a failed attempt.||Replication / Standby Servers|true
wal_segment_size|integer|internal|16777216|B|1048576|1073741824||Shows the size of write ahead log segments.||Preset Options|true
wal_sender_timeout|integer|user|60000|ms|0|2147483647||Sets the maximum time to wait for WAL replication.||Replication / Sending Servers|true
wal_skip_threshold|integer|user|2048|kB|0|2147483647||Minimum size of new file to fsync instead of writing WAL.||Write-Ahead Log / Settings|true
wal_sync_method|enum|sighup|fdatasync||||{fsync,fdatasync,open_sync,open_datasync}|Selects the method used for forcing WAL updates to disk.||Write-Ahead Log / Settings|true
wal_writer_delay|integer|sighup|200|ms|1|10000||Time between WAL flushes performed in the WAL writer.||Write-Ahead Log / Settings|true
wal_writer_flush_after|integer|sighup|128|8kB|0|2147483647||Amount of WAL written out by WAL writer that triggers a flush.||Write-Ahead Log / Settings|true
work_mem|integer|user|4096|kB|64|2147483647||Sets the maximum memory to be used for query workspaces.|This much memory can be used by each internal sort operation and hash table before switching to temporary disk files.|Resource Usage / Memory|true
xmlbinary|enum|user|base64||||{base64,hex}|Sets how binary values are to be encoded in XML.||Client Connection Defaults / Statement Behavior|true
xmloption|enum|user|content||||{content,document}|Sets whether XML data in implicit parsing and serialization operations is to be considered as documents or content fragments.||Client Connection Defaults / Statement Behavior|true
zero_damaged_pages|bool|superuser|off|||||Continues processing past damaged page headers.|Detection of a damaged page header normally causes PostgreSQL to report an error, aborting the current transaction. Setting zero_damaged_pages to true causes the system to instead report a warning, zero out the damaged page, and continue processing. This behavior will destroy data, namely all the rows on the damaged page.|Developer Options|true
)HYLEON_SETTINGS";

std::string LowerAscii(std::string_view text) {
  std::string lower;
  lower.reserve(text.size());
  for (const char c : text) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return lower;
}

std::string_view Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
    text.remove_suffix(1);
  }
  return text;
}

PgSettingType ParseType(std::string_view text) {
  if (text == "bool") {
    return PgSettingType::kBool;
  }
  if (text == "integer") {
    return PgSettingType::kInteger;
  }
  if (text == "real") {
    return PgSettingType::kReal;
  }
  if (text == "enum") {
    return PgSettingType::kEnum;
  }
  return PgSettingType::kString;
}

PgSettingContext ParseContext(std::string_view text) {
  if (text == "internal") {
    return PgSettingContext::kInternal;
  }
  if (text == "postmaster") {
    return PgSettingContext::kPostmaster;
  }
  if (text == "sighup") {
    return PgSettingContext::kSighup;
  }
  if (text == "backend") {
    return PgSettingContext::kBackend;
  }
  if (text == "superuser-backend") {
    return PgSettingContext::kSuperuserBackend;
  }
  if (text == "superuser") {
    return PgSettingContext::kSuperuser;
  }
  return PgSettingContext::kUser;
}

std::vector<PgSettingMetadata> ParseEntries() {
  std::vector<PgSettingMetadata> entries;
  std::string_view remaining(kPgSettingsData);
  while (!remaining.empty()) {
    const size_t line_end = remaining.find('\n');
    const std::string_view line =
        line_end == std::string_view::npos ? remaining : remaining.substr(0, line_end);
    remaining =
        line_end == std::string_view::npos ? std::string_view() : remaining.substr(line_end + 1);
    if (Trim(line).empty()) {
      continue;
    }
    std::array<std::string_view, 12> fields;
    size_t start = 0;
    size_t field = 0;
    while (field < fields.size()) {
      const size_t separator = line.find('|', start);
      fields.at(field) = separator == std::string_view::npos
                             ? line.substr(start)
                             : line.substr(start, separator - start);
      field++;
      if (separator == std::string_view::npos) {
        break;
      }
      start = separator + 1;
    }
    PgSettingMetadata entry;
    entry.name = fields[0];
    entry.type = ParseType(fields[1]);
    entry.context = ParseContext(fields[2]);
    entry.boot_value = fields[3];
    entry.unit = fields[4];
    entry.min_value = fields[5];
    entry.max_value = fields[6];
    entry.enum_values = fields[7];
    entry.short_desc = fields[8];
    entry.extra_desc = fields[9];
    entry.category = fields[10];
    entry.show_all = fields[11] == "true";
    entries.push_back(entry);
  }
  return entries;
}

const std::vector<PgSettingMetadata>& Entries() {
  static const std::vector<PgSettingMetadata> entries = ParseEntries();
  return entries;
}

const std::unordered_map<std::string, size_t>& EntryIndex() {
  static const std::unordered_map<std::string, size_t> index = [] {
    std::unordered_map<std::string, size_t> result;
    const auto& entries = Entries();
    result.reserve(entries.size());
    for (size_t position = 0; position < entries.size(); position++) {
      result.emplace(LowerAscii(entries[position].name), position);
    }
    return result;
  }();
  return index;
}

std::string SqlLiteral(std::string_view text) {
  std::string result = "'";
  for (const char c : text) {
    result.push_back(c);
    if (c == '\'') {
      result.push_back('\'');
    }
  }
  result.push_back('\'');
  return result;
}

std::vector<std::string_view> SplitEnumValues(std::string_view text) {
  std::vector<std::string_view> values;
  if (text.size() < 2 || text.front() != '{' || text.back() != '}') {
    return values;
  }
  size_t position = 1;
  while (position + 1 < text.size()) {
    if (text[position] == ',') {
      position++;
      continue;
    }
    if (text[position] == '"') {
      position++;
      const size_t start = position;
      while (position < text.size() && text[position] != '"') {
        position++;
      }
      values.push_back(text.substr(start, position - start));
      if (position < text.size()) {
        position++;
      }
      continue;
    }
    const size_t start = position;
    while (position < text.size() && text[position] != ',' && text[position] != '}') {
      position++;
    }
    values.push_back(text.substr(start, position - start));
  }
  return values;
}

std::string SqlEnumValues(std::string_view text) {
  const std::vector<std::string_view> values = SplitEnumValues(text);
  if (values.empty()) {
    return "NULL::VARCHAR[]";
  }
  std::string list = "[";
  for (size_t index = 0; index < values.size(); index++) {
    if (index > 0) {
      list += ", ";
    }
    list += SqlLiteral(values[index]);
  }
  list += "]";
  return list;
}

std::string_view TypeName(PgSettingType type) {
  switch (type) {
    case PgSettingType::kBool:
      return "bool";
    case PgSettingType::kInteger:
      return "integer";
    case PgSettingType::kReal:
      return "real";
    case PgSettingType::kEnum:
      return "enum";
    case PgSettingType::kString:
      break;
  }
  return "string";
}

std::string_view ContextName(PgSettingContext context) {
  switch (context) {
    case PgSettingContext::kInternal:
      return "internal";
    case PgSettingContext::kPostmaster:
      return "postmaster";
    case PgSettingContext::kSighup:
      return "sighup";
    case PgSettingContext::kBackend:
      return "backend";
    case PgSettingContext::kSuperuserBackend:
      return "superuser-backend";
    case PgSettingContext::kSuperuser:
      return "superuser";
    case PgSettingContext::kUser:
      break;
  }
  return "user";
}

}

const std::vector<PgSettingMetadata>& PgSettingMetadataEntries() {
  return Entries();
}

const PgSettingMetadata* FindPgSettingMetadata(std::string_view name) {
  const auto found = EntryIndex().find(LowerAscii(name));
  if (found == EntryIndex().end()) {
    return nullptr;
  }
  return &Entries()[found->second];
}

std::string PgSettingsViewSelect() {
  std::string sql;
  sql +=
      "WITH meta(name, boot_value, unit, category, short_desc, extra_desc, context, vartype, "
      "min_val, max_val, enumvals, reset_val, show_all) AS (VALUES ";
  bool first = true;
  for (const auto& entry : Entries()) {
    if (!first) {
      sql += ", ";
    }
    first = false;
    sql += "(" + SqlLiteral(entry.name) + ", " + SqlLiteral(entry.boot_value) + ", " +
           SqlLiteral(entry.unit) + ", " + SqlLiteral(entry.category) + ", " +
           SqlLiteral(entry.short_desc) + ", " + SqlLiteral(entry.extra_desc) + ", " +
           SqlLiteral(ContextName(entry.context)) + ", " + SqlLiteral(TypeName(entry.type)) + ", " +
           SqlLiteral(entry.min_value) + ", " + SqlLiteral(entry.max_value) + ", " +
           SqlEnumValues(entry.enum_values) + ", " + SqlLiteral(entry.boot_value) + ", " +
           (entry.show_all ? "true" : "false") + ")";
  }
  sql +=
      "), engine AS (SELECT lower(name) AS lower_name, name, value, description, input_type "
      "FROM duckdb_settings()) ";
  sql +=
      "SELECT meta.name AS name, coalesce(engine.value, meta.boot_value) AS setting, "
      "NULLIF(meta.unit, '') AS unit, NULLIF(meta.category, '') AS category, "
      "NULLIF(meta.short_desc, '') AS short_desc, NULLIF(meta.extra_desc, '') AS extra_desc, "
      "NULLIF(meta.context, '') AS context, NULLIF(meta.vartype, '') AS vartype, "
      "CASE WHEN engine.value IS NOT NULL AND engine.value IS DISTINCT FROM meta.boot_value "
      "THEN 'session' ELSE 'default' END AS source, "
      "NULLIF(meta.min_val, '') AS min_val, NULLIF(meta.max_val, '') AS max_val, "
      "meta.enumvals AS enumvals, meta.boot_value AS boot_val, meta.reset_val AS reset_val, "
      "NULL::VARCHAR AS sourcefile, NULL::INTEGER AS sourceline, false AS pending_restart "
      "FROM meta LEFT JOIN engine ON engine.lower_name = lower(meta.name) WHERE meta.show_all "
      "UNION ALL SELECT engine.name AS name, engine.value AS setting, NULL::VARCHAR AS unit, "
      "NULL::VARCHAR AS category, engine.description AS short_desc, NULL::VARCHAR AS extra_desc, "
      "'user'::VARCHAR AS context, "
      "CASE WHEN engine.input_type = 'VARCHAR' THEN 'string' "
      "WHEN engine.input_type = 'BOOLEAN' THEN 'bool' "
      "WHEN engine.input_type LIKE '%INT%' THEN 'integer' "
      "WHEN engine.input_type IN ('FLOAT', 'DOUBLE') THEN 'real' ELSE 'string' END AS vartype, "
      "'default'::VARCHAR AS source, NULL::VARCHAR AS min_val, NULL::VARCHAR AS max_val, "
      "NULL::VARCHAR[] AS enumvals, engine.value AS boot_val, engine.value AS reset_val, "
      "NULL::VARCHAR AS sourcefile, NULL::INTEGER AS sourceline, false AS pending_restart "
      "FROM engine WHERE engine.lower_name NOT IN (SELECT lower(name) FROM meta)";
  return sql;
}

}
