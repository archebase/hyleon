#pragma once

#include "metadata/metadata_names.hpp"
#include "metadata/metadata_store.hpp"
#include "metadata_shared.hpp"
#include "metadata_sql.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/numeric_text.hpp"
#include "pgwire/transaction_failure.hpp"
#include "pgwire/whitespace.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hyleon::metadata {

inline int64_t NowUnixSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

inline std::string NowIso8601() {
  const auto now = std::chrono::system_clock::now();
  const auto seconds = std::chrono::system_clock::to_time_t(now);
  std::tm utc{};
#if defined(_WIN32)
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  std::ostringstream stream;
  stream << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
  return stream.str();
}

inline std::string Iso8601FromUnixSeconds(int64_t unix_seconds) {
  const auto seconds = static_cast<std::time_t>(unix_seconds);
  std::tm utc{};
#if defined(_WIN32)
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  std::ostringstream stream;
  stream << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
  return stream.str();
}

inline std::string StatisticsCollectedAt(const StatisticsInfo& statistics) {
  return statistics.collected_at.empty() ? NowIso8601() : statistics.collected_at;
}

std::unique_ptr<MetadataStore> CreateDuckdbMetadataStore(const MetadataConfig& config);
std::unique_ptr<MetadataStore> CreatePostgresMetadataStore(const MetadataConfig& config);

std::string MetadataSchemaDdl(MetadataBackend backend);

inline constexpr int64_t kOldestMigratableMetadataSchemaVersion = 4;

inline constexpr int64_t kNoMetadataSchemaVersion = -1;

inline constexpr std::string_view kRollbackStatement = "ROLLBACK";

inline constexpr std::string_view kCommitStatement = "COMMIT";

void CheckMetadataSchemaVersion(int64_t found);

struct MetadataRegistryState {
  bool version_table_present = false;
  int64_t recorded_version = kNoMetadataSchemaVersion;
  int64_t hyleon_table_count = 0;
  bool legacy_version_table_present = false;
  int64_t legacy_recorded_version = kNoMetadataSchemaVersion;
  int64_t legacy_table_count = 0;
};

template <class CountTables, class ReadVersion>
MetadataRegistryState ReadMetadataRegistryState(const CountTables& count_tables,
                                                const ReadVersion& read_version) {
  MetadataRegistryState registry;
  registry.version_table_present = count_tables(sql::kCountMetadataVersionTables) > 0;
  registry.hyleon_table_count = count_tables(sql::kCountMetadataTables);
  if (registry.version_table_present) {
    registry.recorded_version = read_version();
  }
  return registry;
}

template <class CountTables, class ReadVersion>
void ReadLegacyMetadataRegistryState(MetadataRegistryState& registry,
                                     const CountTables& count_tables,
                                     const ReadVersion& read_version) {
  registry.legacy_version_table_present = count_tables(sql::kCountLegacyMetadataVersionTables) > 0;
  registry.legacy_table_count = count_tables(sql::kCountLegacyMetadataTables);
  if (registry.legacy_version_table_present) {
    registry.legacy_recorded_version = read_version();
  }
}

inline void CheckMetadataRegistryVersion(const MetadataRegistryState& registry) {
  if (registry.legacy_table_count > 0 || registry.legacy_version_table_present) {
    if (!registry.legacy_version_table_present) {
      throw MetadataError("metadata: the registry holds " +
                          std::to_string(registry.legacy_table_count) +
                          " legacy metadata table(s) but no alloy_metadata_version table, so the "
                          "schema version it was written with cannot be determined; this build "
                          "refuses to write to it");
    }
    if (registry.version_table_present || registry.hyleon_table_count > 0) {
      throw MetadataError(
          "metadata: the registry holds both legacy and renamed metadata tables; "
          "this build refuses to write to it");
    }
    CheckMetadataSchemaVersion(registry.legacy_recorded_version);
    return;
  }
  if (registry.version_table_present) {
    CheckMetadataSchemaVersion(registry.recorded_version);
    return;
  }
  if (registry.hyleon_table_count > 0) {
    throw MetadataError("metadata: the registry holds " +
                        std::to_string(registry.hyleon_table_count) +
                        " hyleon table(s) but no hyleon_metadata_version table, so the schema "
                        "version it was written with cannot be determined; this build refuses to "
                        "write to it");
  }
}

struct MetadataTableRename {
  const char* old_name;
  const char* new_name;
};

inline constexpr std::array<MetadataTableRename, 17> kMetadataTableRenames{{
    {"alloy_catalog", "hyleon_catalog"},
    {"alloy_schema", "hyleon_schema"},
    {"alloy_table", "hyleon_table"},
    {"alloy_index", "hyleon_index"},
    {"alloy_index_version", "hyleon_index_version"},
    {"alloy_function", "hyleon_function"},
    {"alloy_timestamp_oracle", "hyleon_timestamp_oracle"},
    {"alloy_transaction", "hyleon_transaction"},
    {"alloy_transaction_participant", "hyleon_transaction_participant"},
    {"alloy_transaction_visibility", "hyleon_transaction_visibility"},
    {"alloy_transaction_gc_task", "hyleon_transaction_gc_task"},
    {"alloy_metadata_version", "hyleon_metadata_version"},
    {"alloy_commit", "hyleon_commit"},
    {"alloy_object_version", "hyleon_object_version"},
    {"alloy_table_statistics", "hyleon_table_statistics"},
    {"alloy_partitioned_table", "hyleon_partitioned_table"},
    {"alloy_partition", "hyleon_partition"},
}};

struct MetadataSequenceRename {
  const char* old_name;
  const char* new_name;
  const char* table;
  const char* column;
};

inline constexpr std::array<MetadataSequenceRename, 6> kMetadataSequenceRenames{{
    {"alloy_catalog_id_seq", "hyleon_catalog_id_seq", "hyleon_catalog", "id"},
    {"alloy_schema_id_seq", "hyleon_schema_id_seq", "hyleon_schema", "id"},
    {"alloy_table_id_seq", "hyleon_table_id_seq", "hyleon_table", "id"},
    {"alloy_index_id_seq", "hyleon_index_id_seq", "hyleon_index", "id"},
    {"alloy_function_id_seq", "hyleon_function_id_seq", "hyleon_function", "id"},
    {"alloy_transaction_gc_task_id_seq", "hyleon_transaction_gc_task_id_seq",
     "hyleon_transaction_gc_task", "task_id"},
}};

template <class Execute, class TableExists, class SequenceExists, class RenameSequence>
void RenameLegacyMetadataTablesAndSequences(const Execute& execute, const TableExists& table_exists,
                                            const SequenceExists& sequence_exists,
                                            const RenameSequence& rename_sequence) {
  for (const auto& rename : kMetadataTableRenames) {
    if (table_exists(rename.old_name)) {
      execute("ALTER TABLE " + std::string(rename.old_name) + " RENAME TO " +
              std::string(rename.new_name));
    }
  }
  for (const auto& rename : kMetadataSequenceRenames) {
    if (sequence_exists(rename.old_name)) {
      rename_sequence(rename.old_name, rename.new_name);
    }
  }
}

struct MetadataColumnMigration {
  const char* table;
  const char* column;
  const char* definition;
};

inline constexpr std::array<MetadataColumnMigration, 19> kMetadataColumnMigrations{{
    {"hyleon_catalog", "purge_started_at", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_schema", "purge_started_at", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_table", "statistics_retention", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_table", "purge_started_at", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_table", "dataset_version", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_table", "fragments_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_index", "dataset_version", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_index", "metadata_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_index", "covered_fragments_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_index", "uncovered_fragments_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_table", "catalog_fragments_json", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_table", "fragments_version", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_transaction_gc_task", "payload", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_transaction_gc_task", "claimed_by", "TEXT NOT NULL DEFAULT ''"},
    {"hyleon_transaction_gc_task", "claim_expires_at_unix_seconds", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_transaction_participant", "write_mode", "TEXT NOT NULL DEFAULT 'base_write'"},
    {"hyleon_catalog", "owner_id", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_schema", "owner_id", "BIGINT NOT NULL DEFAULT 0"},
    {"hyleon_table", "owner_id", "BIGINT NOT NULL DEFAULT 0"},
}};

template <class ColumnPresent, class AddColumn>
void RunMetadataColumnMigrations(const ColumnPresent& present, const AddColumn& add) {
  std::vector<const MetadataColumnMigration*> missing;
  for (const auto& migration : kMetadataColumnMigrations) {
    if (!present(migration.table, migration.column)) {
      missing.push_back(&migration);
    }
  }
  for (const auto* const migration : missing) {
    add("ALTER TABLE " + std::string(migration->table) + " ADD COLUMN " +
        std::string(migration->column) + " " + migration->definition);
  }
}

enum class MetadataTransactionState : std::uint8_t { Idle, Active, Failed, Unknown };

inline const char* MetadataTransactionStateName(MetadataTransactionState state) {
  switch (state) {
    case MetadataTransactionState::Idle:
      return "idle";
    case MetadataTransactionState::Active:
      return "active";
    case MetadataTransactionState::Failed:
      return "failed";
    case MetadataTransactionState::Unknown:
      return "unknown";
  }
  return "unknown";
}

inline bool MetadataTransactionNeedsRecovery(MetadataTransactionState state) {
  return state != MetadataTransactionState::Idle;
}

inline constexpr std::string_view kMetadataTransactionName = "metadata";

inline constexpr std::string_view kDuckdbTransactionName = "duckdb";

inline constexpr std::string_view kPostgresTransactionName = "postgres";

using pgwire::MergeTransactionFailure;
using pgwire::TransactionFailure;
using pgwire::TransactionFailureSqlstate;
using pgwire::TransactionStatementFailure;

template <class Rollback>
pgwire::FailureReport CleanupTransactionFailure(Rollback&& rollback,
                                                std::string_view transaction_name,
                                                std::string_view unreported_reason,
                                                std::string& broken_reason) {
  try {
    return std::forward<Rollback>(rollback)();
  } catch (...) {
    const std::exception_ptr thrown_error = std::current_exception();
    const pgwire::FailureReport thrown = pgwire::DescribeCaughtException(unreported_reason);
    broken_reason = "metadata: " + pgwire::CleanupFailure(transaction_name) + ": " + thrown.message;
    const pgwire::FailureReport cleanup{broken_reason,
                                        std::string(TransactionFailureSqlstate(thrown.sqlstate))};
    if (pgwire::IsFatalException(thrown_error)) {
      throw duckdb::FatalException("metadata: a fatal error escaped " + cleanup.message);
    }
    return cleanup;
  }
}

inline int64_t ParseMetadataInteger(const std::string& text, std::string_view where) {
  if (text.empty()) {
    throw MetadataError("metadata: " + std::string(where) +
                        " holds no text to read an integer from");
  }
  int64_t value = 0;
  if (!pgwire::ParseDecimalInteger(text, value)) {
    throw MetadataError("metadata: " + std::string(where) + " holds '" + text +
                        "', which is not a decimal integer");
  }
  return value;
}

inline std::string DescribeCurrentException() {
  const std::exception_ptr thrown = std::current_exception();
  if (pgwire::IsFatalException(thrown)) {
    std::rethrow_exception(thrown);
  }
  return pgwire::DescribeCaughtException("metadata: the transaction body failed").message;
}

inline std::string OpenMetadataDatabaseFailure(const std::string& path, const std::string& reason) {
  return "metadata: cannot open the DuckDB metadata database '" + path + "': " + reason +
         " (the duckdb backend keeps an exclusive lock on its registry file, so one registry is "
         "served by one process at a time; use the postgres backend when several processes must "
         "share one)";
}

inline bool IsUniqueConstraintViolation(const std::string& message) {
  return message.find("violates unique constraint") != std::string::npos ||
         message.find("violates primary key constraint") != std::string::npos ||
         message.find("PRIMARY KEY or UNIQUE constraint violation") != std::string::npos;
}

inline std::string PgErrorText(const char* message) {
  return std::string(pgwire::TrimTrailingNewlines(message != nullptr ? std::string_view(message)
                                                                     : std::string_view()));
}

template <class Result>
CatalogInfo ReadCatalogRow(Result& result, int64_t row) {
  CatalogInfo catalog;
  catalog.id = result.Int64At(row, 0, "catalog id");
  catalog.name = result.TextAt(row, 1);
  catalog.location = result.TextAt(row, 2);
  catalog.endpoint = result.TextAt(row, 5);
  catalog.deleted = result.BooleanAt(row, 6, "catalog deleted flag");
  catalog.created_at = result.TextAt(row, 7);
  catalog.updated_at = result.TextAt(row, 8);
  catalog.purge_started_at = result.TextAt(row, 9);
  catalog.owner_id = result.Int64At(row, 10, "catalog owner id");
  const auto storage = ParseCatalogStorage(result.TextAt(row, 3));
  const auto ownership = ParseCatalogOwnership(result.TextAt(row, 4));
  if (!storage || !ownership) {
    throw MetadataError("metadata: catalog '" + catalog.name +
                        "' carries a declaration this build does not know");
  }
  catalog.storage = *storage;
  catalog.ownership = *ownership;
  return catalog;
}

template <class Result, class ReadRow>
auto ReadRows(Result& result, ReadRow read_row) {
  using RowType = decltype(read_row(result, 0));
  const auto count = result.Rows();
  std::vector<RowType> rows;
  rows.reserve(static_cast<std::size_t>(count));
  for (decltype(result.Rows()) row = 0; row < count; row++) {
    rows.push_back(read_row(result, row));
  }
  return rows;
}

template <class Result>
std::string ReadTextRow(Result& result, int64_t row) {
  return result.TextAt(row, 0);
}

template <class Result>
std::vector<std::string> ReadTextRows(Result& result) {
  return ReadRows(result, &ReadTextRow<Result>);
}

template <class Result>
std::vector<int64_t> ReadIdColumn(Result& result, std::string_view where) {
  return ReadRows(result,
                  [where](Result& source, int64_t row) { return source.Int64At(row, 0, where); });
}

template <class Result>
std::pair<std::string, std::string> ReadTextPairRow(Result& result, int64_t row) {
  return {result.TextAt(row, 0), result.TextAt(row, 1)};
}

template <class Result>
std::vector<std::pair<std::string, std::string>> ReadTextPairRows(Result& result) {
  return ReadRows(result, &ReadTextPairRow<Result>);
}

template <class Result>
std::pair<int64_t, std::string> ReadLedgerTablePathRow(Result& result, int64_t row) {
  return {result.Int64At(row, 0, "ledger table id"), result.TextAt(row, 1)};
}

template <class Result>
std::vector<std::pair<int64_t, std::string>> ReadLedgerTablePathRows(Result& result) {
  return ReadRows(result, &ReadLedgerTablePathRow<Result>);
}

template <class Result>
VisibleVersionRow ReadVisibleVersionRow(Result& result, int64_t row) {
  VisibleVersionRow entry;
  entry.commit_tsn = result.Int64At(row, 0, "visible history commit tsn");
  entry.dataset_version = result.Int64At(row, 1, "visible history dataset version");
  entry.path = result.TextAt(row, 2);
  entry.transaction_id = result.TextAt(row, 3);
  entry.memwal_ranges = result.TextAt(row, 4);
  entry.base_publication_kind = result.TextAt(row, 5);
  entry.write_mode = result.TextAt(row, 6);
  entry.maintenance_cutoff_tsn = result.Int64At(row, 7, "visible history maintenance cutoff tsn");
  return entry;
}

template <class Result>
std::vector<VisibleVersionRow> ReadVisibleVersionRows(Result& result) {
  return ReadRows(result, &ReadVisibleVersionRow<Result>);
}

template <class Result>
GcTask ReadGcTaskRow(Result& result, int64_t row) {
  GcTask task;
  task.task_id = result.Int64At(row, 0, "gc task id");
  task.kind = result.TextAt(row, 1);
  task.table_id = result.Int64At(row, 2, "gc task table id");
  task.path = result.TextAt(row, 3);
  task.dataset_version = result.Int64At(row, 4, "gc task dataset version");
  task.payload = result.TextAt(row, 5);
  task.attempts = result.Int64At(row, 6, "gc task attempts");
  return task;
}

template <class Result>
std::vector<GcTask> ReadGcTaskRows(Result& result) {
  return ReadRows(result, &ReadGcTaskRow<Result>);
}

template <class Result>
std::vector<CatalogInfo> ReadCatalogRows(Result& result) {
  return ReadRows(result, &ReadCatalogRow<Result>);
}

template <class Result>
SchemaInfo ReadSchemaRow(Result& result, int64_t row) {
  SchemaInfo schema;
  schema.id = result.Int64At(row, 0, "schema id");
  schema.catalog_id = result.Int64At(row, 1, "schema catalog id");
  schema.name = result.TextAt(row, 2);
  schema.location = result.TextAt(row, 3);
  schema.deleted = result.BooleanAt(row, 4, "schema deleted flag");
  schema.purge_started_at = result.TextAt(row, 5);
  schema.owner_id = result.Int64At(row, 6, "schema owner id");
  return schema;
}

template <class Result>
std::vector<SchemaInfo> ReadSchemaRows(Result& result) {
  return ReadRows(result, &ReadSchemaRow<Result>);
}

template <class Result>
TableInfo ReadTableRow(Result& result, int64_t row) {
  TableInfo info;
  info.id = result.Int64At(row, 0, "table id");
  info.schema_id = result.Int64At(row, 1, "table schema id");
  info.name = result.TextAt(row, 2);
  info.location = result.TextAt(row, 3);
  info.version = result.Int64At(row, 4, "table version");
  info.snapshot_id = result.TextAt(row, 5);
  info.deleted = result.BooleanAt(row, 6, "table deleted flag");
  info.statistics_retention = result.Int64At(row, 7, "table statistics retention");
  info.purge_started_at = result.TextAt(row, 8);
  info.dataset_version = result.Int64At(row, 9, "table dataset version");
  info.fragments_json = result.TextAt(row, 10);
  info.catalog_fragments_json = result.TextAt(row, 11);
  info.fragments_version = result.Int64At(row, 12, "table fragments version");
  info.owner_id = result.Int64At(row, 13, "table owner id");
  return info;
}

template <class Result>
std::vector<TableInfo> ReadTableRows(Result& result) {
  return ReadRows(result, &ReadTableRow<Result>);
}

template <class Result, class RowType, class ReadRow>
bool ReadSingleRow(Result& result, RowType& out, ReadRow read_row) {
  out = RowType();
  if (result.Rows() == 0) {
    return false;
  }
  out = read_row(result, 0);
  return true;
}

template <class Result>
SchemaInfo ReadSchemaVersionRow(Result& result, int64_t row) {
  SchemaInfo schema;
  schema.id = result.Int64At(row, 0, "the schema id");
  schema.catalog_id = result.Int64At(row, 1, "the schema catalog id");
  schema.name = result.TextAt(row, 2);
  schema.location = result.TextAt(row, 3);
  return schema;
}

template <class Result>
TableInfo ReadTableVersionRow(Result& result, int64_t row) {
  TableInfo info;
  info.id = result.Int64At(row, 0, "the table id");
  info.schema_id = result.Int64At(row, 1, "the table schema id");
  info.name = result.TextAt(row, 2);
  info.location = result.TextAt(row, 3);
  return info;
}

template <class Result>
bool ReadSingleSchemaVersionRow(Result& result, SchemaInfo& schema) {
  return ReadSingleRow(result, schema, &ReadSchemaVersionRow<Result>);
}

template <class Result>
bool ReadSingleTableVersionRow(Result& result, TableInfo& table) {
  return ReadSingleRow(result, table, &ReadTableVersionRow<Result>);
}

template <class Result>
std::vector<SchemaInfo> ReadSchemaVersionRows(Result& result) {
  return ReadRows(result, &ReadSchemaVersionRow<Result>);
}

template <class Result>
std::vector<TableInfo> ReadTableVersionRows(Result& result) {
  return ReadRows(result, &ReadTableVersionRow<Result>);
}

template <class Result>
PartitionInfo ReadPartitionRow(Result& result, int64_t row) {
  PartitionInfo info;
  info.table_id = result.Int64At(row, 0, "partition table id");
  info.partition_name = result.TextAt(row, 1);
  info.lower_bound = result.Int64At(row, 2, "partition lower bound");
  info.upper_bound = result.Int64At(row, 3, "partition upper bound");
  info.location = result.TextAt(row, 4);
  info.dataset_version = result.Int64At(row, 5, "partition dataset version");
  info.row_count = result.Int64At(row, 6, "partition row count");
  info.fragment_count = result.Int64At(row, 7, "partition fragment count");
  info.status = result.TextAt(row, 8);
  info.created_at = result.TextAt(row, 9);
  info.updated_at = result.TextAt(row, 10);
  return info;
}

template <class Result>
std::vector<PartitionInfo> ReadPartitionRows(Result& result) {
  return ReadRows(result, &ReadPartitionRow<Result>);
}

template <class Result>
PartitionSpecInfo ReadPartitionSpecRow(Result& result, int64_t row) {
  PartitionSpecInfo info;
  info.table_id = result.Int64At(row, 0, "partition table id");
  info.partition_column = result.TextAt(row, 1);
  info.partition_method = result.TextAt(row, 2);
  info.spec_json = result.TextAt(row, 3);
  info.created_at = result.TextAt(row, 4);
  info.updated_at = result.TextAt(row, 5);
  return info;
}

template <class Result>
bool ReadSinglePartitionRow(Result& result, PartitionInfo& partition) {
  return ReadSingleRow(result, partition, &ReadPartitionRow<Result>);
}

template <class Result>
bool ReadSinglePartitionSpecRow(Result& result, PartitionSpecInfo& spec) {
  return ReadSingleRow(result, spec, &ReadPartitionSpecRow<Result>);
}

template <class Result>
bool ReadSingleTableRow(Result& result, TableInfo& table) {
  return ReadSingleRow(result, table, &ReadTableRow<Result>);
}

template <class Result>
bool ReadSingleCatalogRow(Result& result, CatalogInfo& catalog) {
  return ReadSingleRow(result, catalog, &ReadCatalogRow<Result>);
}

template <class Result>
bool ReadSingleSchemaRow(Result& result, SchemaInfo& schema) {
  return ReadSingleRow(result, schema, &ReadSchemaRow<Result>);
}

template <class Result>
StatisticsInfo ReadStatisticsRow(Result& result, int64_t row) {
  StatisticsInfo info;
  info.snapshot_id = result.TextAt(row, 0);
  info.row_count = result.Int64At(row, 1, "table row count");
  info.columns_json = result.TextAt(row, 2);
  info.collected_at = result.TextAt(row, 3);
  return info;
}

template <class Result>
IndexInfo ReadIndexRow(Result& result, int64_t row) {
  IndexInfo info;
  info.id = result.Int64At(row, 0, "index id");
  info.table_id = result.Int64At(row, 1, "index table id");
  info.name = result.TextAt(row, 2);
  info.index_type = result.TextAt(row, 3);
  info.columns_json = result.TextAt(row, 4);
  info.params_json = result.TextAt(row, 5);
  info.rows_indexed = result.Int64At(row, 6, "index row count");
  info.size_bytes = result.Int64At(row, 7, "index size");
  info.details_json = result.TextAt(row, 8);
  info.deleted = result.BooleanAt(row, 9, "index deleted flag");
  info.version = result.Int64At(row, 10, "index version");
  info.created_at = result.TextAt(row, 11);
  info.updated_at = result.TextAt(row, 12);
  info.dataset_version = result.Int64At(row, 13, "index dataset version");
  info.metadata_json = result.TextAt(row, 14);
  info.covered_fragments_json = result.TextAt(row, 15);
  info.uncovered_fragments_json = result.TextAt(row, 16);
  return info;
}

template <class Result>
std::vector<IndexInfo> ReadIndexRows(Result& result) {
  return ReadRows(result, &ReadIndexRow<Result>);
}

template <class Result>
bool ReadSingleIndexRow(Result& result, IndexInfo& index) {
  return ReadSingleRow(result, index, &ReadIndexRow<Result>);
}

template <class Result>
std::vector<StatisticsInfo> ReadStatisticsRows(Result& result) {
  return ReadRows(result, &ReadStatisticsRow<Result>);
}

template <class Result>
FunctionInfo ReadFunctionRow(Result& result, int64_t row) {
  FunctionInfo info;
  info.id = result.Int64At(row, 0, "function id");
  info.name = result.TextAt(row, 1);
  info.argument_types = result.TextAt(row, 2);
  info.return_type = result.TextAt(row, 3);
  info.library = result.TextAt(row, 4);
  info.content_digest = result.TextAt(row, 5);
  info.disabled = result.BooleanAt(row, 6, "function disabled flag");
  info.created_at = result.TextAt(row, 7);
  info.restore_error = result.TextAt(row, 8);
  return info;
}

template <class Result>
bool ReadSingleFunctionRow(Result& result, FunctionInfo& function) {
  return ReadSingleRow(result, function, &ReadFunctionRow<Result>);
}

template <class Result>
std::vector<FunctionInfo> ReadFunctionRows(Result& result) {
  return ReadRows(result, &ReadFunctionRow<Result>);
}

template <class Result>
RoleInfo ReadRoleRow(Result& result, int64_t row) {
  RoleInfo role;
  role.id = result.Int64At(row, 0, "role id");
  role.name = result.TextAt(row, 1);
  role.superuser = result.BooleanAt(row, 2, "role superuser flag");
  role.can_login = result.BooleanAt(row, 3, "role can_login flag");
  role.password_verifier = result.TextAt(row, 4);
  role.created_at = result.TextAt(row, 5);
  role.updated_at = result.TextAt(row, 6);
  return role;
}

template <class Result>
bool ReadSingleRoleRow(Result& result, RoleInfo& role) {
  return ReadSingleRow(result, role, &ReadRoleRow<Result>);
}

template <class Result>
std::vector<RoleInfo> ReadRoleRows(Result& result) {
  return ReadRows(result, &ReadRoleRow<Result>);
}

template <class Result>
RoleMemberInfo ReadRoleMemberRow(Result& result, int64_t row) {
  RoleMemberInfo member;
  member.id = result.Int64At(row, 0, "role member id");
  member.role_id = result.Int64At(row, 1, "role member role id");
  member.member_id = result.Int64At(row, 2, "role member member id");
  member.grantor_id = result.Int64At(row, 3, "role member grantor id");
  return member;
}

template <class Result>
bool ReadSingleRoleMemberRow(Result& result, RoleMemberInfo& member) {
  return ReadSingleRow(result, member, &ReadRoleMemberRow<Result>);
}

template <class Result>
std::vector<RoleMemberInfo> ReadRoleMemberRows(Result& result) {
  return ReadRows(result, &ReadRoleMemberRow<Result>);
}

template <class Result>
PrivilegeInfo ReadPrivilegeRow(Result& result, int64_t row) {
  PrivilegeInfo privilege;
  privilege.object_type = result.TextAt(row, 0);
  privilege.object_id = result.Int64At(row, 1, "privilege object id");
  privilege.role_id = result.Int64At(row, 2, "privilege role id");
  privilege.privilege = result.TextAt(row, 3);
  privilege.grantor_id = result.Int64At(row, 4, "privilege grantor id");
  return privilege;
}

template <class Result>
std::vector<PrivilegeInfo> ReadPrivilegeRows(Result& result) {
  return ReadRows(result, &ReadPrivilegeRow<Result>);
}

inline MetadataParam ParamText(std::string value) {
  MetadataParam parameter;
  parameter.kind = MetadataParamKind::Text;
  parameter.text = std::move(value);
  return parameter;
}

inline MetadataParam ParamNumber(int64_t value) {
  MetadataParam parameter;
  parameter.kind = MetadataParamKind::Integer;
  parameter.integer = value;
  return parameter;
}

inline MetadataParam ParamBoolean(bool value) {
  MetadataParam parameter;
  parameter.kind = MetadataParamKind::Boolean;
  parameter.boolean = value;
  return parameter;
}

enum class MetadataWriteOutcome : std::uint8_t { Changed, Unchanged, Duplicate };

inline TableUpdateResult TableUpdateResultOf(MetadataWriteOutcome outcome) {
  switch (outcome) {
    case MetadataWriteOutcome::Duplicate:
      return TableUpdateResult::NameTaken;
    case MetadataWriteOutcome::Changed:
      return TableUpdateResult::Updated;
    case MetadataWriteOutcome::Unchanged:
      return TableUpdateResult::VersionConflict;
  }
  return TableUpdateResult::VersionConflict;
}

inline WriteResult WriteResultOf(MetadataWriteOutcome outcome) {
  if (outcome == MetadataWriteOutcome::Duplicate) {
    return WriteResult::Duplicate;
  }
  if (outcome == MetadataWriteOutcome::Changed) {
    return WriteResult::Changed;
  }
  return WriteResult::Unchanged;
}

template <class Backend, class Body>
void RunMetadataTransaction(Backend& backend, Body&& body) {
  if (backend.InSessionTransaction()) {
    std::forward<Body>(body)();
    return;
  }
  backend.Execute(backend.TransactionBeginStatement());
  try {
    std::forward<Body>(body)();
  } catch (...) {
    const std::exception_ptr thrown = std::current_exception();
    const pgwire::FailureReport original =
        pgwire::DescribeCaughtException("metadata: the transaction body failed");
    const pgwire::FailureReport cleanup = backend.CleanupTransaction();
    if (pgwire::IsFatalException(thrown)) {
      std::rethrow_exception(thrown);
    }
    if (!cleanup.message.empty()) {
      const pgwire::FailureReport merged =
          MergeTransactionFailure(original, kMetadataTransactionName, cleanup, cleanup.sqlstate);
      throw MetadataError(merged.message, merged.sqlstate);
    }
    throw;
  }
  std::string commit_failure;
  if (!backend.TryExecuteCommit(commit_failure)) {
    const pgwire::FailureReport cleanup = backend.CleanupTransaction();
    const std::string message =
        "metadata: cannot commit the metadata transaction: " + commit_failure;
    const std::string_view commit_sqlstate = TransactionFailureSqlstate(commit_failure);
    const pgwire::FailureReport merged =
        MergeTransactionFailure(pgwire::FailureReport{message, std::string(commit_sqlstate)},
                                kMetadataTransactionName, cleanup, commit_sqlstate);
    throw MetadataError(merged.message, merged.sqlstate);
  }
}

template <class ReadById, class RenameRow, class InTransaction>
TableUpdateResult SwapTablesShared(int64_t first_id, int64_t second_id, int64_t first_version,
                                   int64_t second_version, ReadById read_by_id,
                                   RenameRow rename_row, InTransaction in_transaction) {
  TableInfo first;
  TableInfo second;
  if (!read_by_id(first_id, first) || !read_by_id(second_id, second)) {
    return TableUpdateResult::NotFound;
  }
  if (first.version != first_version || second.version != second_version) {
    return TableUpdateResult::VersionConflict;
  }
  const auto temporary =
      "__hyleon_swap_" + std::to_string(first_id) + "_" + std::to_string(second_id);
  bool conflicted = false;
  try {
    in_transaction([&]() {
      if (!rename_row(first_id, temporary, first_version) ||
          !rename_row(second_id, first.name, second_version) ||
          !rename_row(first_id, second.name, first_version + 1)) {
        conflicted = true;
        throw MetadataError("metadata: the swap lost a version");
      }
    });
  } catch (const MetadataError&) {
    if (!conflicted) {
      throw;
    }
    return TableUpdateResult::VersionConflict;
  }
  return TableUpdateResult::Updated;
}

template <class Backend>
TableUpdateResult SwapTablesOf(Backend& backend, int64_t first_id, int64_t second_id,
                               int64_t first_version, int64_t second_version) {
  return SwapTablesShared(
      first_id, second_id, first_version, second_version,
      [&backend](int64_t table_id, TableInfo& table) {
        return backend.ReadTableById(table_id, table);
      },
      [&backend](int64_t table_id, const std::string& name, int64_t expected_version) {
        return backend.RenameRow(table_id, name, expected_version);
      },
      [&backend](auto&& body) {
        RunMetadataTransaction(backend, std::forward<decltype(body)>(body));
      });
}

struct MetadataRestoreNameClash {};

inline void ValidateStatisticsRetention(int64_t retention, int64_t minimum) {
  if (retention >= minimum && retention <= kMaximumStatisticsRetention) {
    return;
  }
  throw MetadataError("metadata: statistics_retention must be between " + std::to_string(minimum) +
                          " and " + std::to_string(kMaximumStatisticsRetention) + ", not " +
                          std::to_string(retention),
                      pgwire::sqlstate::INVALID_PARAMETER_VALUE);
}

inline void ValidatePartitionBounds(int64_t lower, int64_t upper) {
  if (lower >= upper) {
    throw MetadataError("metadata: partition lower bound must be less than upper bound");
  }
}

inline void ValidatePartitionSpec(const PartitionSpecInfo& spec) {
  if (spec.table_id <= 0 || spec.partition_column.empty() || spec.partition_method != "RANGE") {
    throw MetadataError("metadata: invalid partition specification");
  }
}

inline MetadataError UnexpectedConstraintViolation(std::string_view what) {
  return MetadataError("metadata: cannot " + std::string(what) +
                       ": the statement reported a constraint violation it does not have");
}

inline MetadataError MetadataTransactionConflict() {
  return {"metadata: transaction conflict", pgwire::sqlstate::SERIALIZATION_FAILURE};
}

inline MetadataError MetadataTransactionDisappearedBeforePrepare() {
  return {"metadata: transaction disappeared before prepare",
          pgwire::sqlstate::SERIALIZATION_FAILURE};
}

template <class Backend>
struct MetadataWrites {
  static void RequireNoRow(Backend& backend, const char* probe, const MetadataParams& params,
                           std::string_view operation) {
    if (backend.ReadExists(probe, params, operation)) {
      throw MetadataTransactionConflict();
    }
  }

  static void RequireRow(Backend& backend, const char* probe, const MetadataParams& params,
                         std::string_view operation) {
    if (!backend.ReadExists(probe, params, operation)) {
      throw MetadataTransactionConflict();
    }
  }

  static WriteResult ClassifyZeroRows(Backend& backend, const char* probe,
                                      const MetadataParams& params) {
    return backend.ReadExists(probe, params) ? WriteResult::Unchanged : WriteResult::NotFound;
  }

  static WriteResult ClassifyNothingWritten(Backend& backend, const char* live_probe,
                                            const char* tombstone_probe,
                                            const MetadataParams& params) {
    if (backend.ReadExists(live_probe, params)) {
      return WriteResult::Duplicate;
    }
    if (backend.ReadExists(tombstone_probe, params)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::NotFound;
  }

  static WriteResult ClassifyWrite(Backend& backend, MetadataWriteOutcome outcome,
                                   std::string_view what, const char* probe,
                                   const MetadataParams& params) {
    switch (outcome) {
      case MetadataWriteOutcome::Duplicate:
        throw UnexpectedConstraintViolation(what);
      case MetadataWriteOutcome::Changed:
        return WriteResult::Changed;
      case MetadataWriteOutcome::Unchanged:
        return ClassifyZeroRows(backend, probe, params);
    }
    return WriteResult::Unchanged;
  }

  static WriteResult ClassifyWriteOrAbsent(Backend& backend, MetadataWriteOutcome outcome,
                                           std::string_view what, const char* live_probe,
                                           const char* tombstone_probe,
                                           const MetadataParams& params) {
    switch (outcome) {
      case MetadataWriteOutcome::Duplicate:
        throw UnexpectedConstraintViolation(what);
      case MetadataWriteOutcome::Changed:
        return WriteResult::Changed;
      case MetadataWriteOutcome::Unchanged:
        return ClassifyNothingWritten(backend, live_probe, tombstone_probe, params);
    }
    return WriteResult::Unchanged;
  }

  static void RecordSchemaVersion(Backend& backend, int64_t catalog_id, const std::string& name,
                                  int64_t tsn) {
    (void)backend.ExecuteWrite("record schema version", sql::kObjectVersionInsertSchemaByName,
                               {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
  }

  static void RecordTableVersion(Backend& backend, int64_t schema_id, const std::string& name,
                                 int64_t tsn) {
    (void)backend.ExecuteWrite("record table version", sql::kObjectVersionInsertTableByName,
                               {ParamNumber(tsn), ParamNumber(schema_id), ParamText(name)});
  }

  static void CloseSchemaVersions(Backend& backend, int64_t catalog_id, const std::string& name,
                                  int64_t tsn) {
    (void)backend.ExecuteWrite("close schema version", sql::kObjectVersionCloseSchemaByName,
                               {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
    (void)backend.ExecuteWrite("close schema table versions",
                               sql::kObjectVersionCloseSchemaTablesByName,
                               {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
  }

  static void CloseTableVersions(Backend& backend, int64_t schema_id, const std::string& name,
                                 int64_t tsn) {
    (void)backend.ExecuteWrite("close table version", sql::kObjectVersionCloseTableByName,
                               {ParamNumber(tsn), ParamNumber(schema_id), ParamText(name)});
  }

  static void RecordIndexVersion(Backend& backend, int64_t index_id, int64_t tsn) {
    (void)backend.ExecuteWrite("record index version", sql::kInsertIndexVersionById,
                               {ParamNumber(tsn), ParamNumber(index_id)});
  }

  static void CloseIndexVersion(Backend& backend, int64_t index_id, int64_t tsn) {
    (void)backend.ExecuteWrite("close index version", sql::kCloseIndexVersionById,
                               {ParamNumber(tsn), ParamNumber(index_id)});
  }

  static void CloseIndexVersionByName(Backend& backend, const std::string& name, int64_t tsn) {
    (void)backend.ExecuteWrite("close index version by name", sql::kCloseIndexVersionByName,
                               {ParamNumber(tsn), ParamText(name)});
  }

  static void CloseIndexVersionsForTable(Backend& backend, int64_t table_id, int64_t tsn) {
    (void)backend.ExecuteWrite("close table index versions", sql::kCloseIndexVersionsForTable,
                               {ParamNumber(tsn), ParamNumber(table_id)});
  }

  static void CloseIndexVersionsForTableName(Backend& backend, int64_t schema_id,
                                             const std::string& name, int64_t tsn) {
    (void)backend.ExecuteWrite("close table index versions by name",
                               sql::kCloseIndexVersionsForTableName,
                               {ParamNumber(tsn), ParamNumber(schema_id), ParamText(name)});
  }

  static void CloseIndexVersionsForSchema(Backend& backend, int64_t catalog_id,
                                          const std::string& name, int64_t tsn) {
    (void)backend.ExecuteWrite("close schema index versions", sql::kCloseIndexVersionsForSchema,
                               {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
  }

  static void CloseIndexVersionsForCatalog(Backend& backend, const std::string& name, int64_t tsn) {
    (void)backend.ExecuteWrite("close catalog index versions", sql::kCloseIndexVersionsForCatalog,
                               {ParamNumber(tsn), ParamText(name)});
  }

  static void RecordIndexVersionsForTable(Backend& backend, int64_t table_id, int64_t tsn) {
    (void)backend.ExecuteWrite("record table index versions", sql::kInsertIndexVersionsForTable,
                               {ParamNumber(tsn), ParamNumber(table_id)});
  }

  static void RecordIndexVersionsForTableName(Backend& backend, int64_t schema_id,
                                              const std::string& name, int64_t tsn) {
    (void)backend.ExecuteWrite("record table index versions by name",
                               sql::kInsertIndexVersionsForTableName,
                               {ParamNumber(tsn), ParamNumber(schema_id), ParamText(name)});
  }

  static void RecordIndexVersionsForSchema(Backend& backend, int64_t catalog_id,
                                           const std::string& name, int64_t tsn) {
    (void)backend.ExecuteWrite("record schema index versions", sql::kInsertIndexVersionsForSchema,
                               {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(name)});
  }

  static void RecordIndexVersionsForCatalog(Backend& backend, const std::string& name,
                                            int64_t tsn) {
    (void)backend.ExecuteWrite("record catalog index versions", sql::kInsertIndexVersionsForCatalog,
                               {ParamNumber(tsn), ParamText(name)});
  }

  static WriteResult CreateCatalog(Backend& backend, const std::string& name,
                                   const std::string& location, CatalogStorage storage,
                                   CatalogOwnership ownership, const std::string& endpoint,
                                   CatalogInfo& catalog, int64_t owner_id) {
    const auto now = NowIso8601();
    const MetadataParams params{ParamText(name),
                                ParamText(location),
                                ParamText(std::string(NameOf(storage))),
                                ParamText(std::string(NameOf(ownership))),
                                ParamText(endpoint),
                                ParamText(now),
                                ParamNumber(owner_id)};
    catalog = CatalogInfo();
    switch (backend.ExecuteWrite("create catalog", sql::kInsertCatalog, params)) {
      case MetadataWriteOutcome::Duplicate:
        return WriteResult::Duplicate;
      case MetadataWriteOutcome::Changed:
      case MetadataWriteOutcome::Unchanged:
        break;
    }
    if (!backend.ReadCatalog(name, catalog)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult DropCatalog(Backend& backend, const std::string& name) {
    const auto now = NowIso8601();
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("drop catalog", sql::kDeleteCatalog,
                                     {ParamText(now), ParamText(name)});
      backend.ExecuteWrite("drop catalog indexes", sql::kDeleteCatalogIndexes,
                           {ParamText(now), ParamText(name)});
      backend.ExecuteWrite("drop catalog tables", sql::kDeleteCatalogTables,
                           {ParamText(now), ParamText(name)});
      backend.ExecuteWrite("drop catalog schemas", sql::kDeleteCatalogSchemas,
                           {ParamText(now), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Changed) {
        const auto tsn = backend.NextCommitTsn();
        CloseIndexVersionsForCatalog(backend, name, tsn);
      }
    });
    return ClassifyWriteOrAbsent(backend, outcome, "drop catalog '" + name + "'",
                                 sql::kProbeCatalog, sql::kProbeCatalogDropped, {ParamText(name)});
  }

  static WriteResult RestoreCatalog(Backend& backend, const std::string& name,
                                    const std::optional<std::string>& new_name,
                                    CatalogInfo& catalog) {
    const std::string restored = new_name.value_or(name);
    const auto now = NowIso8601();
    catalog = CatalogInfo();
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    try {
      RunMetadataTransaction(backend, [&]() {
        outcome = backend.ExecuteWrite("restore catalog", sql::kRestoreCatalog,
                                       {ParamText(restored), ParamText(now), ParamText(name)});
        if (outcome == MetadataWriteOutcome::Duplicate) {
          throw MetadataRestoreNameClash{};
        }
        if (outcome != MetadataWriteOutcome::Changed) {
          return;
        }
        backend.ExecuteWrite("restore catalog schemas", sql::kRestoreCatalogSchemas,
                             {ParamText(now), ParamText(restored)});
        backend.ExecuteWrite("restore catalog tables", sql::kRestoreCatalogTables,
                             {ParamText(now), ParamText(restored)});
        if (backend.ExecuteWrite("restore catalog indexes", sql::kRestoreCatalogIndexes,
                                 {ParamText(now), ParamText(restored)}) ==
            MetadataWriteOutcome::Duplicate) {
          throw MetadataRestoreNameClash{};
        }
        RecordIndexVersionsForCatalog(backend, restored, backend.NextCommitTsn());
      });
    } catch (const MetadataRestoreNameClash&) {
      return WriteResult::Duplicate;
    }
    switch (outcome) {
      case MetadataWriteOutcome::Duplicate:
        return WriteResult::Duplicate;
      case MetadataWriteOutcome::Changed:
        break;
      case MetadataWriteOutcome::Unchanged:
        return ClassifyNothingWritten(backend, sql::kProbeCatalog, sql::kProbeCatalogDropped,
                                      {ParamText(name)});
    }
    if (!backend.ReadCatalog(restored, catalog)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult BeginPurgeCatalog(Backend& backend, const std::string& name) {
    const auto now = NowIso8601();
    return ClassifyWrite(backend,
                         backend.ExecuteWrite("begin purge catalog", sql::kBeginPurgeCatalog,
                                              {ParamText(now), ParamText(now), ParamText(name)}),
                         "begin purging catalog '" + name + "'", sql::kProbeCatalogDropped,
                         {ParamText(name)});
  }

  static WriteResult PurgeCatalog(Backend& backend, const std::string& name) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      backend.ExecuteWrite("purge catalog privileges", sql::kPurgeCatalogPrivileges,
                           {ParamText(name)});
      backend.ExecuteWrite("purge catalog statistics", sql::kPurgeCatalogStatistics,
                           {ParamText(name)});
      backend.ExecuteWrite("purge catalog indexes", sql::kPurgeCatalogIndexes, {ParamText(name)});
      backend.ExecuteWrite("purge catalog tables", sql::kPurgeCatalogTables, {ParamText(name)});
      backend.ExecuteWrite("purge catalog schemas", sql::kPurgeCatalogSchemas, {ParamText(name)});
      outcome = backend.ExecuteWrite("purge catalog", sql::kPurgeCatalog, {ParamText(name)});
    });
    return ClassifyWrite(backend, outcome, "purge catalog '" + name + "'",
                         sql::kProbeCatalogDropped, {ParamText(name)});
  }

  static WriteResult CreateSchema(Backend& backend, int64_t catalog_id, const std::string& name,
                                  const std::string& location, SchemaInfo& schema,
                                  int64_t owner_id) {
    const auto now = NowIso8601();
    schema = SchemaInfo();
    const MetadataParams params{ParamNumber(catalog_id), ParamText(name), ParamText(location),
                                ParamText(now), ParamNumber(owner_id)};
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("create schema", sql::kInsertSchema, params);
      if (outcome != MetadataWriteOutcome::Duplicate) {
        RecordSchemaVersion(backend, catalog_id, name, backend.NextCommitTsn());
      }
    });
    switch (outcome) {
      case MetadataWriteOutcome::Duplicate:
        return WriteResult::Duplicate;
      case MetadataWriteOutcome::Changed:
      case MetadataWriteOutcome::Unchanged:
        break;
    }
    if (!backend.ReadSchema(catalog_id, name, schema)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult DropSchema(Backend& backend, int64_t catalog_id, const std::string& name) {
    const auto now = NowIso8601();
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("drop schema", sql::kDeleteSchema,
                                     {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      backend.ExecuteWrite("drop schema indexes", sql::kDeleteSchemaIndexes,
                           {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      backend.ExecuteWrite("drop schema tables", sql::kDeleteSchemaTables,
                           {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Changed) {
        const auto tsn = backend.NextCommitTsn();
        CloseSchemaVersions(backend, catalog_id, name, tsn);
        CloseIndexVersionsForSchema(backend, catalog_id, name, tsn);
      }
    });
    return ClassifyWriteOrAbsent(backend, outcome, "drop schema '" + name + "'", sql::kProbeSchema,
                                 sql::kProbeSchemaDropped,
                                 {ParamNumber(catalog_id), ParamText(name)});
  }

  static WriteResult RestoreSchema(Backend& backend, int64_t catalog_id, const std::string& name,
                                   const std::optional<std::string>& new_name, SchemaInfo& schema) {
    const std::string restored = new_name.value_or(name);
    const auto now = NowIso8601();
    schema = SchemaInfo();
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    try {
      RunMetadataTransaction(backend, [&]() {
        outcome = backend.ExecuteWrite(
            "restore schema", sql::kRestoreSchema,
            {ParamText(restored), ParamText(now), ParamNumber(catalog_id), ParamText(name)});
        if (outcome == MetadataWriteOutcome::Duplicate) {
          throw MetadataRestoreNameClash{};
        }
        if (outcome != MetadataWriteOutcome::Changed) {
          return;
        }
        backend.ExecuteWrite("restore schema tables", sql::kRestoreSchemaTables,
                             {ParamText(now), ParamNumber(catalog_id), ParamText(restored)});
        if (backend.ExecuteWrite("restore schema indexes", sql::kRestoreSchemaIndexes,
                                 {ParamText(now), ParamNumber(catalog_id), ParamText(restored)}) ==
            MetadataWriteOutcome::Duplicate) {
          throw MetadataRestoreNameClash{};
        }
        const auto tsn = backend.NextCommitTsn();
        RecordSchemaVersion(backend, catalog_id, restored, tsn);
        (void)backend.ExecuteWrite(
            "restore schema table versions", sql::kObjectVersionInsertSchemaTablesByName,
            {ParamNumber(tsn), ParamNumber(catalog_id), ParamText(restored)});
        RecordIndexVersionsForSchema(backend, catalog_id, restored, tsn);
      });
    } catch (const MetadataRestoreNameClash&) {
      return WriteResult::Duplicate;
    }
    switch (outcome) {
      case MetadataWriteOutcome::Duplicate:
        return WriteResult::Duplicate;
      case MetadataWriteOutcome::Changed:
        break;
      case MetadataWriteOutcome::Unchanged:
        return ClassifyNothingWritten(backend, sql::kProbeSchema, sql::kProbeSchemaDropped,
                                      {ParamNumber(catalog_id), ParamText(name)});
    }
    if (!backend.ReadSchema(catalog_id, restored, schema)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult BeginPurgeSchema(Backend& backend, int64_t catalog_id,
                                      const std::string& name) {
    const auto now = NowIso8601();
    return ClassifyWrite(backend,
                         backend.ExecuteWrite("begin purge schema", sql::kBeginPurgeSchema,
                                              {ParamText(now), ParamText(now),
                                               ParamNumber(catalog_id), ParamText(name)}),
                         "begin purging schema '" + name + "'", sql::kProbeSchemaDropped,
                         {ParamNumber(catalog_id), ParamText(name)});
  }

  static WriteResult PurgeSchema(Backend& backend, int64_t catalog_id, const std::string& name) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      backend.ExecuteWrite("purge schema privileges", sql::kPurgeSchemaPrivileges,
                           {ParamNumber(catalog_id), ParamText(name)});
      backend.ExecuteWrite("purge schema statistics", sql::kPurgeSchemaStatistics,
                           {ParamNumber(catalog_id), ParamText(name)});
      backend.ExecuteWrite("purge schema indexes", sql::kPurgeSchemaIndexes,
                           {ParamNumber(catalog_id), ParamText(name)});
      backend.ExecuteWrite("purge schema tables", sql::kPurgeSchemaTables,
                           {ParamNumber(catalog_id), ParamText(name)});
      outcome = backend.ExecuteWrite("purge schema", sql::kPurgeSchema,
                                     {ParamNumber(catalog_id), ParamText(name)});
    });
    return ClassifyWrite(backend, outcome, "purge schema '" + name + "'", sql::kProbeSchemaDropped,
                         {ParamNumber(catalog_id), ParamText(name)});
  }

  static WriteResult CreateTable(Backend& backend, int64_t schema_id, const std::string& name,
                                 const std::string& location, const std::string& snapshot_id,
                                 TableInfo& table, int64_t owner_id) {
    const auto now = NowIso8601();
    table = TableInfo();
    const MetadataParams params{ParamNumber(schema_id), ParamText(name), ParamText(location),
                                ParamText(snapshot_id), ParamText(now),  ParamNumber(owner_id)};
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("create table", sql::kInsertTable, params);
      if (outcome != MetadataWriteOutcome::Duplicate) {
        RecordTableVersion(backend, schema_id, name, backend.NextCommitTsn());
      }
    });
    switch (outcome) {
      case MetadataWriteOutcome::Duplicate:
        return WriteResult::Duplicate;
      case MetadataWriteOutcome::Changed:
      case MetadataWriteOutcome::Unchanged:
        break;
    }
    if (!backend.ReadTable(schema_id, name, table)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult ReplaceTable(Backend& backend, int64_t schema_id, const std::string& name,
                                  const std::string& location, const std::string& snapshot_id,
                                  TableInfo& table, int64_t owner_id) {
    const auto now = NowIso8601();
    table = TableInfo();
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    try {
      RunMetadataTransaction(backend, [&]() {
        const auto close_tsn = backend.NextCommitTsn();
        CloseTableVersions(backend, schema_id, name, close_tsn);
        CloseIndexVersionsForTableName(backend, schema_id, name, close_tsn);
        backend.ExecuteWrite("remove replaced table statistics",
                             sql::kDeleteReplacedTableStatistics,
                             {ParamNumber(schema_id), ParamText(name)});
        backend.ExecuteWrite("remove replaced table indexes", sql::kDeleteReplacedTableIndexes,
                             {ParamNumber(schema_id), ParamText(name)});
        backend.ExecuteWrite("remove replaced table privileges",
                             sql::kDeleteReplacedTablePrivileges,
                             {ParamNumber(schema_id), ParamText(name)});
        backend.ExecuteWrite("remove replaced table row", sql::kDeleteReplacedTable,
                             {ParamNumber(schema_id), ParamText(name)});
        outcome =
            backend.ExecuteWrite("create table", sql::kInsertTable,
                                 {ParamNumber(schema_id), ParamText(name), ParamText(location),
                                  ParamText(snapshot_id), ParamText(now), ParamNumber(owner_id)});
        if (outcome == MetadataWriteOutcome::Duplicate) {
          throw MetadataRestoreNameClash{};
        }
        RecordTableVersion(backend, schema_id, name, backend.NextCommitTsn());
      });
    } catch (const MetadataRestoreNameClash&) {
      return WriteResult::Duplicate;
    }
    if (!backend.ReadTable(schema_id, name, table)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult DropTable(Backend& backend, int64_t schema_id, const std::string& name) {
    const auto now = NowIso8601();
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("drop table", sql::kDeleteTable,
                                     {ParamText(now), ParamNumber(schema_id), ParamText(name)});
      backend.ExecuteWrite("drop table indexes", sql::kDeleteTableIndexes,
                           {ParamText(now), ParamNumber(schema_id), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Changed) {
        const auto tsn = backend.NextCommitTsn();
        CloseTableVersions(backend, schema_id, name, tsn);
        CloseIndexVersionsForTableName(backend, schema_id, name, tsn);
      }
    });
    return ClassifyWriteOrAbsent(backend, outcome, "drop table '" + name + "'", sql::kProbeTable,
                                 sql::kProbeTableDropped,
                                 {ParamNumber(schema_id), ParamText(name)});
  }

  static WriteResult BeginPurgeTable(Backend& backend, int64_t schema_id, const std::string& name) {
    const auto now = NowIso8601();
    return ClassifyWrite(backend,
                         backend.ExecuteWrite("begin purge table", sql::kBeginPurgeTable,
                                              {ParamText(now), ParamText(now),
                                               ParamNumber(schema_id), ParamText(name)}),
                         "begin purging table '" + name + "'", sql::kProbeTableDropped,
                         {ParamNumber(schema_id), ParamText(name)});
  }

  static WriteResult PurgeTable(Backend& backend, int64_t schema_id, const std::string& name) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      backend.ExecuteWrite("purge table privileges", sql::kPurgeTablePrivileges,
                           {ParamNumber(schema_id), ParamText(name)});
      backend.ExecuteWrite("remove dropped table statistics", sql::kDeleteDroppedTableStatistics,
                           {ParamNumber(schema_id), ParamText(name)});
      backend.ExecuteWrite("remove dropped table indexes", sql::kDeleteDroppedTableIndexes,
                           {ParamNumber(schema_id), ParamText(name)});
      outcome = backend.ExecuteWrite("remove dropped table row", sql::kDeleteDroppedTable,
                                     {ParamNumber(schema_id), ParamText(name)});
    });
    return ClassifyWrite(backend, outcome, "purge table '" + name + "'", sql::kProbeTableDropped,
                         {ParamNumber(schema_id), ParamText(name)});
  }

  static TableUpdateResult RestoreTable(Backend& backend, int64_t schema_id,
                                        const std::string& name,
                                        const std::optional<std::string>& new_name,
                                        TableInfo& table) {
    const std::string restored = new_name.value_or(name);
    const auto now = NowIso8601();
    table = TableInfo();
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    try {
      RunMetadataTransaction(backend, [&]() {
        outcome = backend.ExecuteWrite(
            "restore table", sql::kRestoreTable,
            {ParamText(restored), ParamText(now), ParamNumber(schema_id), ParamText(name)});
        if (outcome == MetadataWriteOutcome::Duplicate) {
          throw MetadataRestoreNameClash{};
        }
        if (outcome != MetadataWriteOutcome::Changed) {
          return;
        }
        if (backend.ExecuteWrite("restore table indexes", sql::kRestoreTableIndexes,
                                 {ParamText(now), ParamNumber(schema_id), ParamText(restored)}) ==
            MetadataWriteOutcome::Duplicate) {
          throw MetadataRestoreNameClash{};
        }
        const auto tsn = backend.NextCommitTsn();
        RecordTableVersion(backend, schema_id, restored, tsn);
        RecordIndexVersionsForTableName(backend, schema_id, restored, tsn);
      });
    } catch (const MetadataRestoreNameClash&) {
      return TableUpdateResult::NameTaken;
    }
    switch (outcome) {
      case MetadataWriteOutcome::Duplicate:
        return TableUpdateResult::NameTaken;
      case MetadataWriteOutcome::Changed:
        break;
      case MetadataWriteOutcome::Unchanged:
        if (backend.ReadExists(sql::kProbeTable, {ParamNumber(schema_id), ParamText(name)})) {
          return TableUpdateResult::NameTaken;
        }
        return backend.ReadExists(sql::kProbeTableDropped,
                                  {ParamNumber(schema_id), ParamText(name)})
                   ? TableUpdateResult::VersionConflict
                   : TableUpdateResult::NotFound;
    }
    return backend.ReadTable(schema_id, restored, table) ? TableUpdateResult::Updated
                                                         : TableUpdateResult::VersionConflict;
  }

  static TableUpdateResult RenameTable(Backend& backend, int64_t table_id,
                                       const std::string& new_name, int64_t expected_version) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("rename table", sql::kRenameTable,
                                     {ParamText(new_name), ParamText(NowIso8601()),
                                      ParamNumber(table_id), ParamNumber(expected_version)});
      if (outcome == MetadataWriteOutcome::Changed) {
        const auto tsn = backend.NextCommitTsn();
        (void)backend.ExecuteWrite("close renamed table version", sql::kObjectVersionCloseTableById,
                                   {ParamNumber(tsn), ParamNumber(table_id)});
        (void)backend.ExecuteWrite("record renamed table version",
                                   sql::kObjectVersionInsertTableById,
                                   {ParamNumber(tsn), ParamNumber(table_id)});
      }
    });
    return TableUpdateResultOf(outcome);
  }

  static TableUpdateResult MoveTable(Backend& backend, int64_t table_id, int64_t new_schema_id,
                                     const std::string& new_location, int64_t expected_version) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite(
          "move table", sql::kMoveTable,
          {ParamNumber(new_schema_id), ParamText(new_location), ParamText(NowIso8601()),
           ParamNumber(table_id), ParamNumber(expected_version)});
      if (outcome == MetadataWriteOutcome::Changed) {
        const auto tsn = backend.NextCommitTsn();
        (void)backend.ExecuteWrite("close moved table version", sql::kObjectVersionCloseTableById,
                                   {ParamNumber(tsn), ParamNumber(table_id)});
        (void)backend.ExecuteWrite("record moved table version", sql::kObjectVersionInsertTableById,
                                   {ParamNumber(tsn), ParamNumber(table_id)});
      }
    });
    return TableUpdateResultOf(outcome);
  }

  static WriteResult UpdateTableSnapshot(Backend& backend, int64_t table_id,
                                         const std::string& snapshot_id, int64_t expected_version) {
    return ClassifyWrite(
        backend,
        backend.ExecuteWrite("update table snapshot", sql::kUpdateTableSnapshot,
                             {ParamText(snapshot_id), ParamText(NowIso8601()),
                              ParamNumber(table_id), ParamNumber(expected_version)}),
        "update the snapshot of table " + std::to_string(table_id), sql::kProbeTableById,
        {ParamNumber(table_id)});
  }

  static WriteResult UpdateTableFragments(Backend& backend, int64_t table_id,
                                          int64_t dataset_version,
                                          const std::string& fragments_json,
                                          int64_t expected_version) {
    return ClassifyWrite(
        backend,
        backend.ExecuteWrite(
            "update table fragments", sql::kUpdateTableFragments,
            {ParamNumber(dataset_version), ParamText(fragments_json), ParamText(NowIso8601()),
             ParamNumber(table_id), ParamNumber(expected_version)}),
        "update fragments of table " + std::to_string(table_id), sql::kProbeTableById,
        {ParamNumber(table_id)});
  }

  static WriteResult UpdateTableCatalogFragments(Backend& backend, int64_t table_id,
                                                 const std::string& fragments_json,
                                                 int64_t fragments_version,
                                                 int64_t expected_fragments_version) {
    return ClassifyWrite(
        backend,
        backend.ExecuteWrite(
            "update table catalog fragments", sql::kUpdateTableCatalogFragments,
            {ParamText(fragments_json), ParamNumber(fragments_version), ParamText(NowIso8601()),
             ParamNumber(table_id), ParamNumber(expected_fragments_version)}),
        "update the catalog fragments of table " + std::to_string(table_id), sql::kProbeTableById,
        {ParamNumber(table_id)});
  }

  static TableUpdateResult SetStatisticsRetention(Backend& backend, int64_t table_id,
                                                  int64_t retention, int64_t expected_version) {
    ValidateStatisticsRetention(retention, kStatisticsRetentionInherit);
    return TableUpdateResultOf(
        backend.ExecuteWrite("set statistics retention", sql::kSetStatisticsRetention,
                             {ParamNumber(retention), ParamText(NowIso8601()),
                              ParamNumber(table_id), ParamNumber(expected_version)}));
  }

  static void UpsertStatistics(Backend& backend, const StatisticsInfo& statistics,
                               int64_t retention) {
    ValidateStatisticsRetention(retention, kMinimumStatisticsRetention);
    RunMetadataTransaction(backend, [&]() {
      backend.ExecuteWrite("write statistics", sql::kUpsertStatistics,
                           {ParamNumber(statistics.table_id), ParamText(statistics.snapshot_id),
                            ParamNumber(statistics.row_count), ParamText(statistics.columns_json),
                            ParamText(StatisticsCollectedAt(statistics))});
      backend.ExecuteWrite("evict statistics", sql::kEvictStatistics,
                           {ParamNumber(statistics.table_id), ParamNumber(retention)});
    });
  }

  static WriteResult CreateIndex(Backend& backend, const IndexInfo& index, IndexInfo& result) {
    const auto now = NowIso8601();
    result = IndexInfo();
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite(
          "create index", sql::kInsertIndex,
          {ParamNumber(index.table_id), ParamText(index.name), ParamText(index.index_type),
           ParamText(index.columns_json), ParamText(index.params_json),
           ParamText(index.details_json), ParamText(now), ParamNumber(index.dataset_version),
           ParamText(index.metadata_json), ParamText(index.covered_fragments_json),
           ParamText(index.uncovered_fragments_json)});
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      const auto tsn = backend.NextCommitTsn();
      if (backend.ReadIndex(index.name, result)) {
        RecordIndexVersion(backend, result.id, tsn);
      }
    });
    if (outcome != MetadataWriteOutcome::Changed) {
      return WriteResult::Duplicate;
    }
    if (result.id == 0) {
      if (!backend.ReadIndex(index.name, result)) {
        return WriteResult::Unchanged;
      }
    }
    return WriteResult::Changed;
  }

  static WriteResult DropIndex(Backend& backend, int64_t index_id, int64_t expected_version) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("drop index", sql::kDeleteIndex,
                                     {ParamNumber(index_id), ParamNumber(expected_version)});
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      CloseIndexVersion(backend, index_id, backend.NextCommitTsn());
    });
    return ClassifyWrite(backend, outcome, "drop index " + std::to_string(index_id),
                         sql::kProbeIndexById, {ParamNumber(index_id)});
  }

  static WriteResult UpdateIndex(Backend& backend, int64_t index_id, int64_t rows_indexed,
                                 int64_t size_bytes, const std::string& details_json,
                                 int64_t expected_version) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite(
          "update index", sql::kUpdateIndex,
          {ParamNumber(rows_indexed), ParamNumber(size_bytes), ParamText(details_json),
           ParamText(NowIso8601()), ParamNumber(index_id), ParamNumber(expected_version)});
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      const auto tsn = backend.NextCommitTsn();
      CloseIndexVersion(backend, index_id, tsn);
      RecordIndexVersion(backend, index_id, tsn);
    });
    return ClassifyWrite(backend, outcome, "update index " + std::to_string(index_id),
                         sql::kProbeIndexById, {ParamNumber(index_id)});
  }

  static WriteResult UpdateIndexMetadata(Backend& backend, int64_t index_id, int64_t rows_indexed,
                                         int64_t size_bytes, const std::string& details_json,
                                         int64_t dataset_version, const std::string& metadata_json,
                                         const std::string& covered_fragments_json,
                                         const std::string& uncovered_fragments_json,
                                         int64_t expected_version) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite(
          "update index metadata", sql::kUpdateIndexMetadata,
          {ParamNumber(rows_indexed), ParamNumber(size_bytes), ParamText(details_json),
           ParamNumber(dataset_version), ParamText(metadata_json),
           ParamText(covered_fragments_json), ParamText(uncovered_fragments_json),
           ParamText(NowIso8601()), ParamNumber(index_id), ParamNumber(expected_version)});
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      const auto tsn = backend.NextCommitTsn();
      CloseIndexVersion(backend, index_id, tsn);
      RecordIndexVersion(backend, index_id, tsn);
    });
    return ClassifyWrite(backend, outcome, "update metadata of index " + std::to_string(index_id),
                         sql::kProbeIndexById, {ParamNumber(index_id)});
  }

  static WriteResult UpsertFunction(Backend& backend, const FunctionInfo& function) {
    const auto now = NowIso8601();
    const MetadataParams insert_params{
        ParamText(function.name),           ParamText(function.argument_types),
        ParamText(function.return_type),    ParamText(function.library),
        ParamText(function.content_digest), ParamBoolean(function.disabled),
        ParamText(function.restore_error),  ParamText(now)};
    switch (backend.ExecuteWrite("record function", sql::kInsertFunction, insert_params)) {
      case MetadataWriteOutcome::Duplicate:
        break;
      case MetadataWriteOutcome::Changed:
        return WriteResult::Changed;
      case MetadataWriteOutcome::Unchanged:
        return WriteResult::Unchanged;
    }
    FunctionInfo raced;
    if (!backend.ReadFunction(function.name, raced)) {
      return WriteResult::Unchanged;
    }
    return ClassifyWrite(
        backend,
        backend.ExecuteWrite("replace function", sql::kUpdateFunction,
                             {ParamText(function.argument_types), ParamText(function.return_type),
                              ParamText(function.library), ParamText(function.content_digest),
                              ParamBoolean(function.disabled), ParamText(function.restore_error),
                              ParamText(now), ParamText(function.name)}),
        "replace function '" + function.name + "'", sql::kProbeFunction,
        {ParamText(function.name)});
  }

  static WriteResult SetFunctionRestoreError(Backend& backend, const std::string& name,
                                             const std::string& error) {
    return ClassifyWrite(
        backend,
        backend.ExecuteWrite("record why a function was not loaded", sql::kSetFunctionRestoreError,
                             {ParamText(error), ParamText(NowIso8601()), ParamText(name)}),
        "record why function '" + name + "' was not loaded", sql::kProbeFunction,
        {ParamText(name)});
  }

  static WriteResult SetFunctionDisabled(Backend& backend, const std::string& name, bool disabled) {
    return ClassifyWrite(
        backend,
        backend.ExecuteWrite("record a disabled function", sql::kSetFunctionDisabled,
                             {ParamBoolean(disabled), ParamText(NowIso8601()), ParamText(name)}),
        "record function '" + name + "' as disabled", sql::kProbeFunction, {ParamText(name)});
  }

  static void RequirePrivilegeObjectType(std::string_view object_type) {
    if (object_type == "catalog" || object_type == "schema" || object_type == "table") {
      return;
    }
    throw MetadataError(
        "metadata: unknown privilege object type '" + std::string(object_type) + "'",
        pgwire::sqlstate::INVALID_PARAMETER_VALUE);
  }

  static bool ReadRoleByName(Backend& backend, const std::string& name, RoleInfo& role) {
    auto rows = backend.Read(sql::kGetRole, {ParamText(name)}, "read role");
    return ReadSingleRoleRow(rows, role);
  }

  static bool ReadRoleById(Backend& backend, int64_t id, RoleInfo& role) {
    auto rows = backend.Read(sql::kGetRoleById, {ParamNumber(id)}, "read role by id");
    return ReadSingleRoleRow(rows, role);
  }

  static bool ReadRoleMember(Backend& backend, int64_t role_id, int64_t member_id,
                             RoleMemberInfo& member) {
    auto rows = backend.Read(sql::kGetRoleMember, {ParamNumber(role_id), ParamNumber(member_id)},
                             "read role member");
    return ReadSingleRoleMemberRow(rows, member);
  }

  static WriteResult CreateRole(Backend& backend, RoleInfo& role) {
    const auto now = NowIso8601();
    const RoleInfo input = role;
    role = RoleInfo();
    const MetadataWriteOutcome outcome = backend.ExecuteWrite(
        "create role", sql::kInsertRole,
        {ParamText(input.name), ParamBoolean(input.superuser), ParamBoolean(input.can_login),
         ParamText(input.password_verifier), ParamText(now)});
    if (outcome == MetadataWriteOutcome::Duplicate) {
      return WriteResult::Duplicate;
    }
    if (!ReadRoleByName(backend, input.name, role)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static bool GetRole(Backend& backend, const std::string& name, RoleInfo& role) {
    role = RoleInfo();
    return ReadRoleByName(backend, name, role);
  }

  static bool GetRoleById(Backend& backend, int64_t id, RoleInfo& role) {
    role = RoleInfo();
    return ReadRoleById(backend, id, role);
  }

  static std::vector<RoleInfo> ListRoles(Backend& backend) {
    auto rows = backend.Read(sql::kListRoles, {}, "list roles");
    return ReadRoleRows(rows);
  }

  static WriteResult AlterRole(Backend& backend, const std::string& name, const RoleUpdate& update,
                               RoleInfo& role) {
    role = RoleInfo();
    bool found = false;
    bool changed = false;
    RunMetadataTransaction(backend, [&]() {
      auto rows = backend.Read(sql::kGetRole, {ParamText(name)}, "read role");
      if (rows.Rows() == 0) {
        return;
      }
      found = true;
      RoleInfo current;
      ReadSingleRoleRow(rows, current);
      role = current;
      const bool superuser = update.superuser.value_or(current.superuser);
      const bool can_login = update.can_login.value_or(current.can_login);
      std::string verifier = current.password_verifier;
      if (update.clear_password) {
        verifier.clear();
      } else if (update.password_verifier) {
        verifier = *update.password_verifier;
      }
      const bool superuser_changed = superuser != current.superuser;
      const bool can_login_changed = can_login != current.can_login;
      const bool verifier_changed = verifier != current.password_verifier;
      if (!superuser_changed && !can_login_changed && !verifier_changed) {
        return;
      }
      const auto now = NowIso8601();
      if (superuser_changed) {
        (void)backend.ExecuteWrite("set role superuser", sql::kUpdateRoleSuperuser,
                                   {ParamBoolean(superuser), ParamText(now), ParamText(name)});
      }
      if (can_login_changed) {
        (void)backend.ExecuteWrite("set role can_login", sql::kUpdateRoleCanLogin,
                                   {ParamBoolean(can_login), ParamText(now), ParamText(name)});
      }
      if (verifier_changed) {
        if (verifier.empty()) {
          (void)backend.ExecuteWrite("clear role password", sql::kClearRolePassword,
                                     {ParamText(now), ParamText(name)});
        } else {
          (void)backend.ExecuteWrite("set role password", sql::kUpdateRolePassword,
                                     {ParamText(verifier), ParamText(now), ParamText(name)});
        }
      }
      (void)backend.ExecuteWrite("touch role", sql::kTouchRole, {ParamText(now), ParamText(name)});
      changed = true;
    });
    if (!found) {
      return WriteResult::NotFound;
    }
    if (!changed) {
      return WriteResult::Unchanged;
    }
    if (!ReadRoleByName(backend, name, role)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult DropRole(Backend& backend, const std::string& name) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    bool missing = false;
    RunMetadataTransaction(backend, [&]() {
      RoleInfo role;
      if (!ReadRoleByName(backend, name, role)) {
        missing = true;
        return;
      }
      const MetadataParams id_params{ParamNumber(role.id)};
      if (backend.ReadExists(sql::kRoleOwnsCatalog, id_params) ||
          backend.ReadExists(sql::kRoleOwnsSchema, id_params) ||
          backend.ReadExists(sql::kRoleOwnsTable, id_params)) {
        throw MetadataError(
            "metadata: cannot drop role '" + name + "' because it still owns objects", "2BP01");
      }
      if (backend.ReadExists(sql::kRoleGrantorInMember, id_params) ||
          backend.ReadExists(sql::kRoleGrantorInPrivilege, id_params)) {
        throw MetadataError(
            "metadata: cannot drop role '" + name + "' because it is still recorded as a grantor",
            "2BP01");
      }
      (void)backend.ExecuteWrite("drop role memberships", sql::kDeleteRoleMemberships, id_params);
      (void)backend.ExecuteWrite("drop role privileges", sql::kDeleteRolePrivileges, id_params);
      outcome = backend.ExecuteWrite("drop role", sql::kDeleteRole, {ParamText(name)});
    });
    if (missing) {
      return WriteResult::NotFound;
    }
    return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::NotFound;
  }

  static WriteResult RenameRole(Backend& backend, const std::string& name,
                                const std::string& new_name, RoleInfo& role) {
    role = RoleInfo();
    bool found = false;
    bool duplicate = false;
    bool changed = false;
    RunMetadataTransaction(backend, [&]() {
      RoleInfo current;
      if (!ReadRoleByName(backend, name, current)) {
        return;
      }
      found = true;
      if (name == new_name) {
        role = current;
        return;
      }
      RoleInfo existing;
      if (ReadRoleByName(backend, new_name, existing)) {
        duplicate = true;
        return;
      }
      const MetadataWriteOutcome outcome =
          backend.ExecuteWrite("rename role", sql::kRenameRole,
                               {ParamText(new_name), ParamText(NowIso8601()), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Duplicate) {
        duplicate = true;
        return;
      }
      changed = outcome == MetadataWriteOutcome::Changed;
    });
    if (!found) {
      return WriteResult::NotFound;
    }
    if (duplicate) {
      return WriteResult::Duplicate;
    }
    if (!changed) {
      return WriteResult::Unchanged;
    }
    if (!ReadRoleByName(backend, new_name, role)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult ReassignOwned(Backend& backend, int64_t old_role_id, int64_t new_role_id) {
    if (old_role_id == new_role_id) {
      return WriteResult::Unchanged;
    }
    bool changed = false;
    RunMetadataTransaction(backend, [&]() {
      const auto now = NowIso8601();
      const auto apply = [&](const char* action, const char* statement,
                             const MetadataParams& params) {
        if (backend.ExecuteWrite(action, statement, params) == MetadataWriteOutcome::Changed) {
          changed = true;
        }
      };
      apply("reassign catalogs", sql::kReassignCatalogOwner,
            {ParamNumber(new_role_id), ParamText(now), ParamNumber(old_role_id)});
      apply("reassign schemas", sql::kReassignSchemaOwner,
            {ParamNumber(new_role_id), ParamText(now), ParamNumber(old_role_id)});
      apply("reassign tables", sql::kReassignTableOwner,
            {ParamNumber(new_role_id), ParamText(now), ParamNumber(old_role_id)});
      apply("reassign privilege grantors", sql::kReassignPrivilegeGrantor,
            {ParamNumber(new_role_id), ParamNumber(old_role_id)});
      apply("reassign membership grantors", sql::kReassignRoleMemberGrantor,
            {ParamNumber(new_role_id), ParamNumber(old_role_id)});
    });
    return changed ? WriteResult::Changed : WriteResult::Unchanged;
  }

  static WriteResult DropOwned(Backend& backend, int64_t role_id) {
    bool changed = false;
    RunMetadataTransaction(backend, [&]() {
      const auto tsn = backend.NextCommitTsn();
      const auto close = [&](const char* action, const char* statement) {
        if (backend.ExecuteWrite(action, statement, {ParamNumber(tsn), ParamNumber(role_id)}) ==
            MetadataWriteOutcome::Changed) {
          changed = true;
        }
      };
      close("close owned table versions", sql::kCloseOwnedTableVersions);
      close("close owned schema versions", sql::kCloseOwnedSchemaVersions);
      close("close owned index versions", sql::kCloseOwnedIndexVersions);
      const auto apply = [&](const char* action, const char* statement) {
        if (backend.ExecuteWrite(action, statement, {ParamNumber(role_id)}) ==
            MetadataWriteOutcome::Changed) {
          changed = true;
        }
      };
      apply("revoke privileges of an owned role", sql::kDeleteOwnedPrivileges);
      apply("revoke membership grants of an owned role", sql::kDeleteOwnedRoleMemberGrantors);
      apply("delete owned table statistics", sql::kDeleteOwnedTableStatistics);
      apply("delete owned partitions", sql::kDeleteOwnedPartitions);
      apply("delete owned partitioned tables", sql::kDeleteOwnedPartitionedTables);
      apply("delete owned indexes", sql::kDeleteOwnedIndexes);
      apply("delete owned tables", sql::kDeleteOwnedTables);
      apply("delete owned schemas", sql::kDeleteOwnedSchemas);
    });
    return changed ? WriteResult::Changed : WriteResult::Unchanged;
  }

  static WriteResult GrantRole(Backend& backend, int64_t role_id, int64_t member_id,
                               int64_t grantor_id, RoleMemberInfo& result) {
    result = RoleMemberInfo();
    bool missing = false;
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      if (!backend.ReadExists(sql::kProbeRoleById, {ParamNumber(role_id)}) ||
          !backend.ReadExists(sql::kProbeRoleById, {ParamNumber(member_id)}) ||
          !backend.ReadExists(sql::kProbeRoleById, {ParamNumber(grantor_id)})) {
        missing = true;
        return;
      }
      auto rows = backend.Read(sql::kListRoleMembers, {}, "list role members");
      const auto existing = ReadRoleMemberRows(rows);
      std::vector<int64_t> pending{role_id};
      std::vector<int64_t> seen;
      while (!pending.empty()) {
        const int64_t current = pending.back();
        pending.pop_back();
        if (current == member_id) {
          throw MetadataError("metadata: granting role " + std::to_string(role_id) + " to role " +
                                  std::to_string(member_id) + " would create a membership cycle",
                              "2BP01");
        }
        if (std::find(seen.begin(), seen.end(), current) != seen.end()) {
          continue;
        }
        seen.push_back(current);
        for (const auto& entry : existing) {
          if (entry.member_id == current) {
            pending.push_back(entry.role_id);
          }
        }
      }
      outcome = backend.ExecuteWrite(
          "grant role", sql::kInsertRoleMember,
          {ParamNumber(role_id), ParamNumber(member_id), ParamNumber(grantor_id)});
    });
    if (missing) {
      return WriteResult::NotFound;
    }
    if (outcome == MetadataWriteOutcome::Duplicate) {
      return WriteResult::Duplicate;
    }
    if (outcome != MetadataWriteOutcome::Changed) {
      return WriteResult::Unchanged;
    }
    if (!ReadRoleMember(backend, role_id, member_id, result)) {
      return WriteResult::Unchanged;
    }
    return WriteResult::Changed;
  }

  static WriteResult RevokeRole(Backend& backend, int64_t role_id, int64_t member_id) {
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("revoke role", sql::kDeleteRoleMember,
                                     {ParamNumber(role_id), ParamNumber(member_id)});
    });
    return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::NotFound;
  }

  static std::vector<RoleMemberInfo> ListRoleMembers(Backend& backend) {
    auto rows = backend.Read(sql::kListRoleMembers, {}, "list role members");
    return ReadRoleMemberRows(rows);
  }

  static std::vector<RoleMemberInfo> ListRoleMembersForMember(Backend& backend, int64_t member_id) {
    auto rows = backend.Read(sql::kListRoleMembersForMember, {ParamNumber(member_id)},
                             "list role memberships of a member");
    return ReadRoleMemberRows(rows);
  }

  static WriteResult GrantPrivilege(Backend& backend, const PrivilegeInfo& privilege) {
    RequirePrivilegeObjectType(privilege.object_type);
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome =
          backend.ExecuteWrite("grant privilege", sql::kInsertPrivilege,
                               {ParamText(privilege.object_type), ParamNumber(privilege.object_id),
                                ParamNumber(privilege.role_id), ParamText(privilege.privilege),
                                ParamNumber(privilege.grantor_id)});
    });
    return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::Unchanged;
  }

  static WriteResult RevokePrivilege(Backend& backend, std::string_view object_type,
                                     int64_t object_id, int64_t role_id,
                                     std::string_view privilege) {
    RequirePrivilegeObjectType(object_type);
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("revoke privilege", sql::kDeletePrivilege,
                                     {ParamText(std::string(object_type)), ParamNumber(object_id),
                                      ParamNumber(role_id), ParamText(std::string(privilege))});
    });
    return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::NotFound;
  }

  static std::vector<PrivilegeInfo> ListPrivileges(Backend& backend, std::string_view object_type,
                                                   int64_t object_id) {
    RequirePrivilegeObjectType(object_type);
    auto rows = backend.Read(sql::kListPrivileges,
                             {ParamText(std::string(object_type)), ParamNumber(object_id)},
                             "list privileges");
    return ReadPrivilegeRows(rows);
  }

  static std::vector<PrivilegeInfo> ListPrivilegesForRole(Backend& backend, int64_t role_id) {
    auto rows = backend.Read(sql::kListPrivilegesForRole, {ParamNumber(role_id)},
                             "list privileges of a role");
    return ReadPrivilegeRows(rows);
  }

  static WriteResult SetOwner(Backend& backend, std::string_view object_type, int64_t object_id,
                              int64_t owner_id) {
    RequirePrivilegeObjectType(object_type);
    const char* statement = nullptr;
    const char* probe = nullptr;
    if (object_type == "catalog") {
      statement = sql::kSetCatalogOwner;
      probe = sql::kProbeCatalogId;
    } else if (object_type == "schema") {
      statement = sql::kSetSchemaOwner;
      probe = sql::kProbeSchemaId;
    } else {
      statement = sql::kSetTableOwner;
      probe = sql::kProbeAnyTableId;
    }
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome = backend.ExecuteWrite("set object owner", statement,
                                     {ParamNumber(owner_id), ParamNumber(object_id)});
    });
    if (outcome == MetadataWriteOutcome::Changed) {
      return WriteResult::Changed;
    }
    return backend.ReadExists(probe, {ParamNumber(object_id)}) ? WriteResult::Unchanged
                                                               : WriteResult::NotFound;
  }

  static int64_t ClaimUnownedObjects(Backend& backend, int64_t owner_id) {
    int64_t claimed = 0;
    RunMetadataTransaction(backend, [&]() {
      auto catalogs = backend.Read(sql::kListUnownedCatalogIds, {}, "list unowned catalogs");
      auto schemas = backend.Read(sql::kListUnownedSchemaIds, {}, "list unowned schemas");
      auto tables = backend.Read(sql::kListUnownedTableIds, {}, "list unowned tables");
      claimed = static_cast<int64_t>(catalogs.Rows()) + static_cast<int64_t>(schemas.Rows()) +
                static_cast<int64_t>(tables.Rows());
      (void)backend.ExecuteWrite("claim unowned catalogs", sql::kClaimUnownedCatalog,
                                 {ParamNumber(owner_id)});
      (void)backend.ExecuteWrite("claim unowned schemas", sql::kClaimUnownedSchema,
                                 {ParamNumber(owner_id)});
      (void)backend.ExecuteWrite("claim unowned tables", sql::kClaimUnownedTable,
                                 {ParamNumber(owner_id)});
    });
    return claimed;
  }

  static WriteResult DeletePrivilegesForObject(Backend& backend, std::string_view object_type,
                                               int64_t object_id) {
    RequirePrivilegeObjectType(object_type);
    MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
    RunMetadataTransaction(backend, [&]() {
      outcome =
          backend.ExecuteWrite("delete privileges of an object", sql::kDeletePrivilegesForObject,
                               {ParamText(std::string(object_type)), ParamNumber(object_id)});
    });
    return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::Unchanged;
  }

  static WriteResult CreatePartitionSpec(Backend& backend, const PartitionSpecInfo& spec) {
    ValidatePartitionSpec(spec);
    return WriteResultOf(backend.ExecuteWrite(
        "create partition specification", sql::kInsertPartitionSpec,
        {ParamNumber(spec.table_id), ParamText(spec.partition_column),
         ParamText(spec.partition_method), ParamText(spec.spec_json), ParamText(NowIso8601())}));
  }

  static WriteResult AddPartition(Backend& backend, const PartitionInfo& partition) {
    ValidatePartitionBounds(partition.lower_bound, partition.upper_bound);
    if (backend.ReadExists(sql::kPartitionOverlap,
                           {ParamNumber(partition.table_id), ParamNumber(partition.lower_bound),
                            ParamNumber(partition.upper_bound)})) {
      throw MetadataError("metadata: partition bounds overlap an ACTIVE partition");
    }
    return WriteResultOf(backend.ExecuteWrite(
        "add partition", sql::kInsertPartition,
        {ParamNumber(partition.table_id), ParamText(partition.partition_name),
         ParamNumber(partition.lower_bound), ParamNumber(partition.upper_bound),
         ParamText(partition.location), ParamText(NowIso8601())}));
  }

  static WriteResult UpdatePartitionVersion(Backend& backend, int64_t table_id,
                                            const std::string& name, int64_t dataset_version,
                                            int64_t row_count, int64_t fragment_count,
                                            int64_t expected_version) {
    return WriteResultOf(backend.ExecuteWrite(
        "update partition version", sql::kUpdatePartitionVersion,
        {ParamNumber(dataset_version), ParamNumber(row_count), ParamNumber(fragment_count),
         ParamText(NowIso8601()), ParamNumber(table_id), ParamText(name),
         ParamNumber(expected_version)}));
  }

  static void InsertBaselineVisibility(Backend& backend, const char* operation, int64_t table_id,
                                       int64_t dataset_version, const std::string& path,
                                       const std::string& transaction_id) {
    (void)backend.ExecuteWrite(operation, sql::kTransactionInsertVisibleBaseline,
                               {ParamNumber(table_id), ParamNumber(dataset_version),
                                ParamText(path), ParamText(transaction_id)});
  }

  static void InsertTransactionParticipant(Backend& backend, const std::string& transaction_id,
                                           const TransactionParticipant& participant) {
    (void)backend.ExecuteWrite(
        "insert transaction participant", sql::kTransactionInsertParticipant,
        {ParamText(transaction_id), ParamNumber(participant.table_id),
         ParamNumber(participant.base_version), ParamText(participant.path),
         ParamBoolean(participant.memwal), ParamText(participant.write_mode)});
  }
};

struct PlannedVisibility {
  int64_t table_id = 0;
  int64_t visible_version = 0;
  std::string path;
  std::string memwal_ranges;
  std::string base_publication_kind;
  std::string write_mode;
  int64_t maintenance_cutoff_tsn = 0;
};

template <class Backend>
struct TransactionLifecycle {
  using Writes = MetadataWrites<Backend>;

  static void Prepare(Backend& backend, const std::string& txid, int64_t snapshot_tsn,
                      const std::vector<TransactionParticipant>& participants) {
    RunMetadataTransaction(backend, [&]() {
      const auto now = NowIso8601();
      const auto inserted =
          backend.ExecuteWrite("insert transaction", sql::kTransactionInsertTx,
                               {ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
      if (inserted != MetadataWriteOutcome::Changed) {
        throw MetadataTransactionDisappearedBeforePrepare();
      }
      for (const auto& participant : participants) {
        Writes::InsertBaselineVisibility(backend, "insert baseline visibility",
                                         participant.table_id, participant.base_version,
                                         participant.path, txid);
        Writes::InsertTransactionParticipant(backend, txid, participant);
      }
    });
  }

  static void Abort(Backend& backend, const std::string& txid) {
    RunMetadataTransaction(backend, [&]() {
      const auto now = NowIso8601();
      const auto aborted =
          backend.ExecuteWrite("mark transaction aborted", sql::kTransactionMarkAborted,
                               {ParamText(now), ParamText(txid)});
      if (aborted != MetadataWriteOutcome::Changed) {
        return;
      }
      {
        auto participants = backend.Read(sql::kTransactionListParticipants, {ParamText(txid)},
                                         "list transaction participants");
        for (decltype(participants.Rows()) row = 0; row < participants.Rows(); row++) {
          const auto base_version = participants.Int64At(row, 3, "participant base version");
          const auto new_version = participants.Int64At(row, 1, "participant new version");
          if (new_version > base_version) {
            (void)backend.ExecuteWrite(
                "record hidden version gc task", sql::kTransactionRecordGcTask,
                {ParamText("version"),
                 ParamNumber(participants.Int64At(row, 0, "participant table id")),
                 ParamText(participants.TextAt(row, 2)), ParamNumber(new_version), ParamText(""),
                 ParamText(now)});
          }
        }
      }
      {
        auto memwal = backend.Read(sql::kTransactionListMemWalParticipants, {ParamText(txid)},
                                   "list memwal participants");
        for (decltype(memwal.Rows()) row = 0; row < memwal.Rows(); row++) {
          (void)backend.ExecuteWrite(
              "record memwal gc task", sql::kTransactionRecordGcTask,
              {ParamText("memwal_tx:" + txid),
               ParamNumber(memwal.Int64At(row, 0, "memwal table id")),
               ParamText(memwal.TextAt(row, 1)), ParamNumber(0), ParamText(""), ParamText(now)});
        }
      }
      {
        auto created = backend.Read(sql::kTransactionSelectTxBaselineVisibility, {ParamText(txid)},
                                    "list created table artifacts");
        for (decltype(created.Rows()) row = 0; row < created.Rows(); row++) {
          const auto table_id = created.Int64At(row, 0, "created table id");
          auto live =
              backend.Read(sql::kProbeTableById, {ParamNumber(table_id)}, "check live table");
          if (live.Rows() > 0) {
            continue;
          }
          const auto path = created.TextAt(row, 1);
          if (!path.empty()) {
            (void)backend.ExecuteWrite(
                "record orphan dataset gc task", sql::kTransactionRecordGcTask,
                {ParamText("dataset_path"), ParamNumber(table_id), ParamText(path), ParamNumber(0),
                 ParamText(""), ParamText(now)});
          }
          (void)backend.ExecuteWrite("delete orphan visibility",
                                     sql::kTransactionDeleteOrphanVisibility,
                                     {ParamNumber(table_id)});
        }
      }
    });
  }

  static void Ensure(Backend& backend, const std::string& txid, int64_t snapshot_tsn) {
    RunMetadataTransaction(backend, [&]() {
      const auto now = NowIso8601();
      (void)backend.ExecuteWrite("ensure transaction", sql::kTransactionEnsureTx,
                                 {ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
      (void)backend.ExecuteWrite("touch transaction", sql::kTransactionTouch,
                                 {ParamText(now), ParamText(txid)});
    });
  }

  static int64_t GcWatermark(Backend& backend, int64_t retention_seconds) {
    int64_t watermark = 0;
    if (retention_seconds > 0) {
      auto retained = backend.Read(sql::kTransactionRetentionFloor,
                                   {ParamNumber(NowUnixSeconds() - retention_seconds)},
                                   "read the retention watermark");
      if (retained.Rows() > 0) {
        watermark = retained.Int64At(0, 0, "the retention watermark");
      }
    }
    auto active = backend.Read(sql::kTransactionMinActiveWriteSnapshot, {},
                               "read the minimum active write snapshot");
    if (active.Rows() > 0) {
      const auto active_snapshot = active.Int64At(0, 0, "the minimum active write snapshot");
      if (active_snapshot >= 0 && active_snapshot < watermark) {
        watermark = active_snapshot;
      }
    }
    return watermark;
  }

  static bool LatestVisibleCommitTsn(Backend& backend, int64_t table_id, int64_t& commit_tsn) {
    auto latest = backend.Read(sql::kTransactionLatestVisibleCommit, {ParamNumber(table_id)},
                               "read the latest visible commit tsn");
    if (latest.Rows() == 0) {
      return false;
    }
    commit_tsn = latest.Int64At(0, 0, "the latest visible commit tsn");
    return true;
  }

  static int64_t CurrentCommitTsn(Backend& backend) {
    auto latest = backend.Read(sql::kTimestampOracleSelect, {}, "read the current commit tsn");
    return latest.Rows() == 0 ? 0 : latest.Int64At(0, 0, "the current commit tsn");
  }

  static int64_t CommitPrepared(Backend& backend, const std::string& txid,
                                const std::vector<TransactionParticipant>& participants,
                                const std::vector<DdlOperation>& ddl_operations) {
    return CommitImpl(backend, txid, participants, ddl_operations, false, 0);
  }

  static int64_t CommitImplicit(Backend& backend, const std::string& txid, int64_t snapshot_tsn,
                                const std::vector<TransactionParticipant>& participants,
                                const std::vector<DdlOperation>& ddl_operations) {
    return CommitImpl(backend, txid, participants, ddl_operations, true, snapshot_tsn);
  }

  static int64_t CommitImpl(Backend& backend, const std::string& txid,
                            const std::vector<TransactionParticipant>& participants,
                            const std::vector<DdlOperation>& ddl_operations,
                            bool implicit_transaction, int64_t implicit_snapshot_tsn) {
    int64_t commit_tsn = 0;
    RunMetadataTransaction(backend, [&]() {
      const auto now = NowIso8601();
      auto conflict = []() -> void { throw MetadataTransactionConflict(); };
      int64_t snapshot_tsn = 0;
      if (implicit_transaction) {
        snapshot_tsn = implicit_snapshot_tsn;
        (void)backend.ExecuteWrite("ensure transaction", sql::kTransactionEnsureTx,
                                   {ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
        for (const auto& participant : participants) {
          if (participant.write_mode == "base_write") {
            throw MetadataError(
                "metadata: implicit transaction commit does not support base writes");
          }
          if (!participant.memwal) {
            (void)backend.ExecuteWrite(
                "insert baseline visibility", sql::kTransactionInsertVisibleBaseline,
                {ParamNumber(participant.table_id), ParamNumber(participant.base_version),
                 ParamText(participant.path), ParamText(txid)});
          }
        }
      } else {
        {
          auto state = backend.Read(sql::kTransactionReadState, {ParamText(txid)},
                                    "read the transaction state");
          const bool prepared = state.Rows() > 0 && state.TextAt(0, 0) == "PREPARED";
          if (!prepared) {
            throw MetadataError("metadata: transaction is not prepared");
          }
        }
        {
          auto snapshot = backend.Read(sql::kTransactionReadSnapshot, {ParamText(txid)},
                                       "read the transaction snapshot tsn");
          if (snapshot.Rows() > 0) {
            snapshot_tsn = snapshot.Int64At(0, 0, "the transaction snapshot tsn");
          }
        }
      }
      auto require_table_unchanged = [&](int64_t table_id) {
        auto latest = backend.Read(sql::kTransactionLatestVisibleCommit, {ParamNumber(table_id)},
                                   "read the latest visible commit tsn");
        if (latest.Rows() > 0 &&
            latest.Int64At(0, 0, "the latest visible commit tsn") > snapshot_tsn) {
          conflict();
        }
      };
      std::vector<PlannedVisibility> planned_visibility;
      for (const auto& participant : participants) {
        auto latest =
            backend.Read(sql::kTransactionLatestVersion, {ParamNumber(participant.table_id)},
                         "read the latest visible dataset version");
        const bool has_latest = latest.Rows() > 0;
        const int64_t latest_version =
            has_latest ? latest.Int64At(0, 0, "the latest visible dataset version")
                       : participant.base_version;
        const bool version_changed = has_latest && latest_version != participant.base_version;
        const bool append_only = participant.write_mode == "append_only";
        const bool concurrent_memwal_write = participant.memwal && !append_only;
        if (participant.maintenance_compaction) {
          if (version_changed || participant.new_version <= participant.base_version) {
            conflict();
          }
          Writes::RequireNoRow(backend, sql::kTransactionNonAppendWriteAfterSnapshot,
                               {ParamNumber(participant.table_id), ParamNumber(snapshot_tsn)},
                               "check non-append commits after snapshot");
        } else if (append_only || concurrent_memwal_write) {
          if (version_changed) {
            Writes::RequireNoRow(backend, sql::kTransactionLogicalBasePublicationAfter,
                                 {ParamNumber(participant.table_id), ParamNumber(snapshot_tsn)},
                                 "check logical base publications after snapshot");
          }
        } else {
          if (version_changed) {
            conflict();
          }
          require_table_unchanged(participant.table_id);
        }
        PlannedVisibility planned;
        planned.table_id = participant.table_id;
        planned.path = participant.path;
        planned.memwal_ranges = participant.memwal ? participant.memwal_ranges : "";
        planned.write_mode = participant.write_mode;
        if (participant.maintenance_compaction) {
          planned.visible_version = participant.new_version;
          planned.base_publication_kind = "maintenance";
          planned.maintenance_cutoff_tsn = participant.maintenance_cutoff_tsn;
        } else if (append_only) {
          planned.visible_version = latest_version;
        } else {
          planned.visible_version = participant.new_version;
          if (participant.memwal && participant.base_version > participant.new_version) {
            planned.visible_version = participant.base_version;
          }
          planned.base_publication_kind =
              planned.visible_version != participant.base_version ? "logical" : "";
        }
        planned_visibility.push_back(std::move(planned));
      }
      if (implicit_transaction) {
        auto allocated =
            backend.Read(sql::kTimestampOracleIncrementReturning, {}, "allocate the commit tsn");
        if (allocated.Rows() == 0) {
          throw MetadataError("metadata: commit sequence row is missing");
        }
        commit_tsn = allocated.Int64At(0, 0, "the allocated commit tsn");
      } else {
        (void)backend.ExecuteWrite("increment timestamp oracle", sql::kTimestampOracleIncrement,
                                   {});
        auto sequence =
            backend.Read(sql::kTimestampOracleSelect, {}, "read the allocated commit tsn");
        if (sequence.Rows() == 0) {
          throw MetadataError("metadata: commit sequence row is missing");
        }
        commit_tsn = sequence.Int64At(0, 0, "the allocated commit tsn");
      }
      (void)backend.ExecuteWrite("record commit timestamp", sql::kTransactionInsertCommit,
                                 {ParamNumber(commit_tsn), ParamNumber(NowUnixSeconds())});
      for (const auto& operation : ddl_operations) {
        CommitDdlOperation(backend, txid, now, commit_tsn, snapshot_tsn, operation,
                           require_table_unchanged);
      }
      for (const auto& planned : planned_visibility) {
        (void)backend.ExecuteWrite(
            "record visible dataset version", sql::kTransactionInsertVisible,
            {ParamNumber(planned.table_id), ParamNumber(commit_tsn),
             ParamNumber(planned.visible_version), ParamText(planned.path), ParamText(txid),
             ParamText(planned.memwal_ranges), ParamText(planned.base_publication_kind),
             ParamText(planned.write_mode), ParamNumber(planned.maintenance_cutoff_tsn)});
      }
      if (implicit_transaction) {
        for (const auto& participant : participants) {
          std::string memwal_ranges;
          for (const auto& planned : planned_visibility) {
            if (planned.table_id == participant.table_id) {
              memwal_ranges = planned.memwal_ranges;
              break;
            }
          }
          (void)backend.ExecuteWrite(
              "insert transaction participant", sql::kTransactionInsertParticipantWithRanges,
              {ParamText(txid), ParamNumber(participant.table_id),
               ParamNumber(participant.base_version), ParamNumber(participant.new_version),
               ParamText(participant.path), ParamText(participant.memwal ? "true" : "false"),
               ParamText(participant.write_mode), ParamText(memwal_ranges)});
        }
      } else {
        for (const auto& participant : participants) {
          if (participant.memwal && !participant.memwal_ranges.empty()) {
            (void)backend.ExecuteWrite("update participant memwal ranges",
                                       sql::kTransactionUpdateParticipantMemWalRanges,
                                       {ParamText(participant.memwal_ranges), ParamText(txid),
                                        ParamNumber(participant.table_id)});
          }
          (void)backend.ExecuteWrite("mark transaction participant",
                                     sql::kTransactionMarkParticipant,
                                     {ParamNumber(participant.new_version), ParamText(txid),
                                      ParamNumber(participant.table_id)});
        }
      }
      const auto committed =
          backend.ExecuteWrite("mark transaction committed", sql::kTransactionMarkCommitted,
                               {ParamNumber(commit_tsn), ParamText(now), ParamText(txid)});
      if (committed != MetadataWriteOutcome::Changed) {
        throw MetadataError("metadata: transaction is not prepared");
      }
    });
    return commit_tsn;
  }

private:
  template <class RequireTableUnchanged>
  static void CommitDdlOperation(Backend& backend, const std::string& txid, const std::string& now,
                                 int64_t commit_tsn, int64_t snapshot_tsn,
                                 const DdlOperation& operation,
                                 RequireTableUnchanged& require_table_unchanged) {
    const auto& action = operation.action;
    const auto table_id = operation.table_id;
    const auto schema_id = operation.schema_id;
    const auto catalog_id = operation.catalog_id;
    const auto name = operation.name;
    const auto new_name = operation.new_name;
    const auto location = operation.location;
    const auto path = operation.path;
    const auto dataset_version = operation.dataset_version;
    const auto index_type = operation.index_type;
    const auto columns_json = operation.columns_json;
    const auto params_json = operation.params_json;
    const auto details_json = operation.details_json;
    const auto replace_existing = operation.replace_existing;
    const auto index_id = operation.index_id;
    const auto index_version = operation.index_version;
    if (action == "CREATE_TABLE") {
      Writes::RequireRow(backend, sql::kTransactionLiveSchemaById, {ParamNumber(schema_id)},
                         "check schema");
      Writes::RequireNoRow(backend, sql::kProbeTable, {ParamNumber(schema_id), ParamText(name)},
                           "check table name");
      (void)backend.ExecuteWrite(
          "commit pending create table", sql::kTransactionCommitCreateTable,
          {ParamNumber(table_id), ParamNumber(schema_id), ParamText(name), ParamText(location),
           ParamText(now), ParamNumber(dataset_version), ParamNumber(operation.owner_id)});
      Writes::InsertBaselineVisibility(backend, "insert pending table baseline", table_id,
                                       dataset_version, path, txid);
      (void)backend.ExecuteWrite("record pending table version", sql::kObjectVersionInsertTableById,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
    } else if (action == "RENAME_TABLE") {
      Writes::RequireRow(backend, sql::kTransactionLiveTableByIdentity,
                         {ParamNumber(table_id), ParamNumber(schema_id), ParamText(name)},
                         "check live table");
      if (name != new_name) {
        Writes::RequireNoRow(backend, sql::kProbeTable,
                             {ParamNumber(schema_id), ParamText(new_name)},
                             "check target table name");
      }
      require_table_unchanged(table_id);
      (void)backend.ExecuteWrite("close renamed table version", sql::kObjectVersionCloseTableById,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("commit pending rename table", sql::kTransactionCommitRenameTable,
                                 {ParamText(new_name), ParamText(now), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("record renamed table version", sql::kObjectVersionInsertTableById,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
    } else if (action == "CREATE_SCHEMA") {
      Writes::RequireNoRow(backend, sql::kTransactionLiveSchemaByName,
                           {ParamNumber(catalog_id), ParamText(name)}, "check schema name");
      (void)backend.ExecuteWrite(
          "commit pending create schema", sql::kTransactionCommitCreateSchema,
          {ParamNumber(schema_id), ParamNumber(catalog_id), ParamText(name), ParamText(location),
           ParamText(now), ParamNumber(operation.owner_id)});
      (void)backend.ExecuteWrite("record pending schema version",
                                 sql::kObjectVersionInsertSchemaById,
                                 {ParamNumber(commit_tsn), ParamNumber(schema_id)});
    } else if (action == "DROP_SCHEMA") {
      {
        auto live = backend.Read(sql::kTransactionLiveSchemaByName,
                                 {ParamNumber(catalog_id), ParamText(name)}, "check live schema");
        const bool missing =
            live.Rows() == 0 || live.Int64At(0, 0, "the live schema id") != schema_id;
        if (missing) {
          throw MetadataTransactionConflict();
        }
      }
      Writes::RequireNoRow(
          backend, sql::kTransactionObjectVersionChangedAfterSnapshot,
          {ParamNumber(schema_id), ParamNumber(catalog_id), ParamNumber(snapshot_tsn)},
          "check schema changes");
      {
        auto tables = backend.Read(sql::kTransactionSelectSchemaTableIds, {ParamNumber(schema_id)},
                                   "list schema tables");
        const std::vector<int64_t> table_ids = ReadIdColumn(tables, "schema table id");
        for (const auto id : table_ids) {
          require_table_unchanged(id);
          Writes::RequireNoRow(backend, sql::kTransactionActiveBaseParticipant,
                               {ParamNumber(id), ParamText(txid)}, "check active base participant");
        }
      }
      (void)backend.ExecuteWrite("close dropped schema version", sql::kObjectVersionCloseSchemaById,
                                 {ParamNumber(commit_tsn), ParamNumber(schema_id)});
      (void)backend.ExecuteWrite("close dropped schema table versions",
                                 sql::kObjectVersionCloseSchemaTablesById,
                                 {ParamNumber(commit_tsn), ParamNumber(schema_id)});
      (void)backend.ExecuteWrite(
          "close dropped schema index versions", sql::kCloseIndexVersionsForSchema,
          {ParamNumber(commit_tsn), ParamNumber(catalog_id), ParamText(name)});
      (void)backend.ExecuteWrite("drop schema indexes", sql::kDeleteSchemaIndexes,
                                 {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      (void)backend.ExecuteWrite("drop schema tables", sql::kDeleteSchemaTables,
                                 {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      (void)backend.ExecuteWrite("drop schema", sql::kDeleteSchema,
                                 {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
    } else if (action == "CREATE_INDEX") {
      Writes::RequireRow(backend, sql::kProbeTableById, {ParamNumber(table_id)}, "check table");
      require_table_unchanged(table_id);
      Writes::RequireNoRow(backend, sql::kTransactionActiveBaseParticipant,
                           {ParamNumber(table_id), ParamText(txid)},
                           "check active base participant");
      if (!replace_existing) {
        Writes::RequireNoRow(backend, sql::kTransactionLiveIndexIdByName, {ParamText(name)},
                             "check index name");
      }
      (void)backend.ExecuteWrite("close replaced index versions", sql::kCloseIndexVersionByName,
                                 {ParamNumber(commit_tsn), ParamText(name)});
      (void)backend.ExecuteWrite("delete pending index by name",
                                 sql::kTransactionCommitDeleteIndexByName, {ParamText(name)});
      (void)backend.ExecuteWrite(
          "commit pending create index", sql::kTransactionCommitInsertIndex,
          {ParamNumber(table_id), ParamText(name), ParamText(index_type), ParamText(columns_json),
           ParamText(params_json), ParamText(details_json), ParamText(now)});
      IndexInfo created_index;
      if (backend.ReadIndex(name, created_index)) {
        (void)backend.ExecuteWrite("record pending index version", sql::kInsertIndexVersionById,
                                   {ParamNumber(commit_tsn), ParamNumber(created_index.id)});
      }
    } else if (action == "DROP_INDEX") {
      {
        auto live_index = backend.Read(sql::kTransactionLiveIndexVersion, {ParamNumber(index_id)},
                                       "check live index");
        const bool missing = live_index.Rows() == 0 ||
                             live_index.Int64At(0, 0, "the live index version") != index_version;
        if (missing) {
          throw MetadataTransactionConflict();
        }
      }
      require_table_unchanged(table_id);
      Writes::RequireNoRow(backend, sql::kTransactionActiveBaseParticipant,
                           {ParamNumber(table_id), ParamText(txid)},
                           "check active base participant");
      (void)backend.ExecuteWrite("close dropped index version", sql::kCloseIndexVersionById,
                                 {ParamNumber(commit_tsn), ParamNumber(index_id)});
      const auto dropped =
          backend.ExecuteWrite("commit pending drop index", sql::kDeleteIndex,
                               {ParamNumber(index_id), ParamNumber(index_version)});
      if (dropped != MetadataWriteOutcome::Changed) {
        throw MetadataTransactionConflict();
      }
    } else if (action == "DROP_TABLE") {
      Writes::RequireRow(backend, sql::kTransactionLiveTableByIdentity,
                         {ParamNumber(table_id), ParamNumber(schema_id), ParamText(name)},
                         "check live table");
      require_table_unchanged(table_id);
      Writes::RequireNoRow(backend, sql::kTransactionActiveBaseParticipant,
                           {ParamNumber(table_id), ParamText(txid)},
                           "check active base participant");
      (void)backend.ExecuteWrite("close dropped table version", sql::kObjectVersionCloseTableById,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("close dropped table index versions",
                                 sql::kCloseIndexVersionsForTable,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("commit pending drop table", sql::kTransactionCommitDropTable,
                                 {ParamText(now), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("tombstone pending drop table indexes",
                                 sql::kTransactionCommitDropTableIndexes,
                                 {ParamText(now), ParamNumber(table_id)});
    }
  }
};

template <class Derived>
struct MetadataStoreDelegates : public MetadataStore {
  using Writes = MetadataWrites<Derived>;
  using Lifecycle = TransactionLifecycle<Derived>;

  void BeginSessionTransaction() override {
    backend().BeginSessionTransaction();
  }

  void CommitSessionTransaction() override {
    backend().CommitSessionTransaction();
  }

  void RollbackSessionTransaction() override {
    backend().RollbackSessionTransaction();
  }

  WriteResult CreateCatalog(const std::string& name, const std::string& location,
                            CatalogStorage storage, CatalogOwnership ownership,
                            const std::string& endpoint, CatalogInfo& catalog,
                            int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::CreateCatalog(backend(), name, location, storage, ownership, endpoint, catalog,
                                 owner_id);
  }

  WriteResult DropCatalog(const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::DropCatalog(backend(), name);
  }

  WriteResult RestoreCatalog(const std::string& name, const std::optional<std::string>& new_name,
                             CatalogInfo& catalog) override {
    const auto lease = backend().Acquire();
    return Writes::RestoreCatalog(backend(), name, new_name, catalog);
  }

  WriteResult BeginPurgeCatalog(const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::BeginPurgeCatalog(backend(), name);
  }

  WriteResult PurgeCatalog(const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::PurgeCatalog(backend(), name);
  }

  WriteResult CreateSchema(int64_t catalog_id, const std::string& name, const std::string& location,
                           SchemaInfo& schema, int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::CreateSchema(backend(), catalog_id, name, location, schema, owner_id);
  }

  WriteResult DropSchema(int64_t catalog_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::DropSchema(backend(), catalog_id, name);
  }

  WriteResult RestoreSchema(int64_t catalog_id, const std::string& name,
                            const std::optional<std::string>& new_name,
                            SchemaInfo& schema) override {
    const auto lease = backend().Acquire();
    return Writes::RestoreSchema(backend(), catalog_id, name, new_name, schema);
  }

  WriteResult BeginPurgeSchema(int64_t catalog_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::BeginPurgeSchema(backend(), catalog_id, name);
  }

  WriteResult PurgeSchema(int64_t catalog_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::PurgeSchema(backend(), catalog_id, name);
  }

  WriteResult CreatePartitionSpec(const PartitionSpecInfo& spec) override {
    const auto lease = backend().Acquire();
    return Writes::CreatePartitionSpec(backend(), spec);
  }

  WriteResult AddPartition(const PartitionInfo& partition) override {
    const auto lease = backend().Acquire();
    return Writes::AddPartition(backend(), partition);
  }

  WriteResult UpdatePartitionVersion(int64_t table_id, const std::string& name,
                                     int64_t dataset_version, int64_t row_count,
                                     int64_t fragment_count, int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdatePartitionVersion(backend(), table_id, name, dataset_version, row_count,
                                          fragment_count, expected_version);
  }

  WriteResult CreateTable(int64_t schema_id, const std::string& name, const std::string& location,
                          const std::string& snapshot_id, TableInfo& table,
                          int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::CreateTable(backend(), schema_id, name, location, snapshot_id, table, owner_id);
  }

  WriteResult ReplaceTable(int64_t schema_id, const std::string& name, const std::string& location,
                           const std::string& snapshot_id, TableInfo& table,
                           int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::ReplaceTable(backend(), schema_id, name, location, snapshot_id, table, owner_id);
  }

  WriteResult DropTable(int64_t schema_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::DropTable(backend(), schema_id, name);
  }

  WriteResult BeginPurgeTable(int64_t schema_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::BeginPurgeTable(backend(), schema_id, name);
  }

  WriteResult PurgeTable(int64_t schema_id, const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::PurgeTable(backend(), schema_id, name);
  }

  TableUpdateResult RestoreTable(int64_t schema_id, const std::string& name,
                                 const std::optional<std::string>& new_name,
                                 TableInfo& table) override {
    const auto lease = backend().Acquire();
    return Writes::RestoreTable(backend(), schema_id, name, new_name, table);
  }

  TableUpdateResult RenameTable(int64_t table_id, const std::string& new_name,
                                int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::RenameTable(backend(), table_id, new_name, expected_version);
  }

  TableUpdateResult MoveTable(int64_t table_id, int64_t new_schema_id,
                              const std::string& new_location, int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::MoveTable(backend(), table_id, new_schema_id, new_location, expected_version);
  }

  WriteResult UpdateTableSnapshot(int64_t table_id, const std::string& snapshot_id,
                                  int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateTableSnapshot(backend(), table_id, snapshot_id, expected_version);
  }

  WriteResult UpdateTableFragments(int64_t table_id, int64_t dataset_version,
                                   const std::string& fragments_json,
                                   int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateTableFragments(backend(), table_id, dataset_version, fragments_json,
                                        expected_version);
  }

  WriteResult UpdateTableCatalogFragments(int64_t table_id, const std::string& fragments_json,
                                          int64_t fragments_version,
                                          int64_t expected_fragments_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateTableCatalogFragments(backend(), table_id, fragments_json,
                                               fragments_version, expected_fragments_version);
  }

  TableUpdateResult SetStatisticsRetention(int64_t table_id, int64_t retention,
                                           int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::SetStatisticsRetention(backend(), table_id, retention, expected_version);
  }

  WriteResult CreateRole(RoleInfo& role) override {
    const auto lease = backend().Acquire();
    return Writes::CreateRole(backend(), role);
  }

  bool GetRole(const std::string& name, RoleInfo& result) override {
    const auto lease = backend().Acquire();
    return Writes::GetRole(backend(), name, result);
  }

  bool GetRoleById(int64_t id, RoleInfo& result) override {
    const auto lease = backend().Acquire();
    return Writes::GetRoleById(backend(), id, result);
  }

  std::vector<RoleInfo> ListRoles() override {
    const auto lease = backend().Acquire();
    return Writes::ListRoles(backend());
  }

  WriteResult AlterRole(const std::string& name, const RoleUpdate& update,
                        RoleInfo& result) override {
    const auto lease = backend().Acquire();
    return Writes::AlterRole(backend(), name, update, result);
  }

  WriteResult RenameRole(const std::string& name, const std::string& new_name,
                         RoleInfo& result) override {
    const auto lease = backend().Acquire();
    return Writes::RenameRole(backend(), name, new_name, result);
  }

  WriteResult DropRole(const std::string& name) override {
    const auto lease = backend().Acquire();
    return Writes::DropRole(backend(), name);
  }

  WriteResult ReassignOwned(int64_t old_role_id, int64_t new_role_id) override {
    const auto lease = backend().Acquire();
    return Writes::ReassignOwned(backend(), old_role_id, new_role_id);
  }

  WriteResult DropOwned(int64_t role_id) override {
    const auto lease = backend().Acquire();
    return Writes::DropOwned(backend(), role_id);
  }

  WriteResult GrantRole(int64_t role_id, int64_t member_id, int64_t grantor_id,
                        RoleMemberInfo& result) override {
    const auto lease = backend().Acquire();
    return Writes::GrantRole(backend(), role_id, member_id, grantor_id, result);
  }

  WriteResult RevokeRole(int64_t role_id, int64_t member_id) override {
    const auto lease = backend().Acquire();
    return Writes::RevokeRole(backend(), role_id, member_id);
  }

  std::vector<RoleMemberInfo> ListRoleMembers() override {
    const auto lease = backend().Acquire();
    return Writes::ListRoleMembers(backend());
  }

  std::vector<RoleMemberInfo> ListRoleMembersForMember(int64_t member_id) override {
    const auto lease = backend().Acquire();
    return Writes::ListRoleMembersForMember(backend(), member_id);
  }

  WriteResult GrantPrivilege(const PrivilegeInfo& privilege) override {
    const auto lease = backend().Acquire();
    return Writes::GrantPrivilege(backend(), privilege);
  }

  WriteResult RevokePrivilege(std::string_view object_type, int64_t object_id, int64_t role_id,
                              std::string_view privilege) override {
    const auto lease = backend().Acquire();
    return Writes::RevokePrivilege(backend(), object_type, object_id, role_id, privilege);
  }

  std::vector<PrivilegeInfo> ListPrivileges(std::string_view object_type,
                                            int64_t object_id) override {
    const auto lease = backend().Acquire();
    return Writes::ListPrivileges(backend(), object_type, object_id);
  }

  std::vector<PrivilegeInfo> ListPrivilegesForRole(int64_t role_id) override {
    const auto lease = backend().Acquire();
    return Writes::ListPrivilegesForRole(backend(), role_id);
  }

  WriteResult SetOwner(std::string_view object_type, int64_t object_id, int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::SetOwner(backend(), object_type, object_id, owner_id);
  }

  int64_t ClaimUnownedObjects(int64_t owner_id) override {
    const auto lease = backend().Acquire();
    return Writes::ClaimUnownedObjects(backend(), owner_id);
  }

  WriteResult DeletePrivilegesForObject(std::string_view object_type, int64_t object_id) override {
    const auto lease = backend().Acquire();
    return Writes::DeletePrivilegesForObject(backend(), object_type, object_id);
  }

  void UpsertStatistics(const StatisticsInfo& statistics, int64_t retention) override {
    const auto lease = backend().Acquire();
    Writes::UpsertStatistics(backend(), statistics, retention);
  }

  WriteResult CreateIndex(const IndexInfo& index, IndexInfo& result) override {
    const auto lease = backend().Acquire();
    return Writes::CreateIndex(backend(), index, result);
  }

  WriteResult DropIndex(int64_t index_id, int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::DropIndex(backend(), index_id, expected_version);
  }

  WriteResult UpdateIndex(int64_t index_id, int64_t rows_indexed, int64_t size_bytes,
                          const std::string& details_json, int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateIndex(backend(), index_id, rows_indexed, size_bytes, details_json,
                               expected_version);
  }

  WriteResult UpdateIndexMetadata(int64_t index_id, int64_t rows_indexed, int64_t size_bytes,
                                  const std::string& details_json, int64_t dataset_version,
                                  const std::string& metadata_json,
                                  const std::string& covered_fragments_json,
                                  const std::string& uncovered_fragments_json,
                                  int64_t expected_version) override {
    const auto lease = backend().Acquire();
    return Writes::UpdateIndexMetadata(backend(), index_id, rows_indexed, size_bytes, details_json,
                                       dataset_version, metadata_json, covered_fragments_json,
                                       uncovered_fragments_json, expected_version);
  }

  WriteResult UpsertFunction(const FunctionInfo& function) override {
    const auto lease = backend().Acquire();
    return Writes::UpsertFunction(backend(), function);
  }

  WriteResult SetFunctionRestoreError(const std::string& name, const std::string& error) override {
    const auto lease = backend().Acquire();
    return Writes::SetFunctionRestoreError(backend(), name, error);
  }

  WriteResult SetFunctionDisabled(const std::string& name, bool disabled) override {
    const auto lease = backend().Acquire();
    return Writes::SetFunctionDisabled(backend(), name, disabled);
  }

  void PrepareTransaction(const std::string& txid, int64_t snapshot_tsn,
                          const std::vector<TransactionParticipant>& participants) override {
    const auto lease = backend().Acquire();
    Lifecycle::Prepare(backend(), txid, snapshot_tsn, participants);
  }

  int64_t CommitPreparedTransaction(const std::string& txid,
                                    const std::vector<TransactionParticipant>& participants,
                                    const std::vector<DdlOperation>& ddl_operations) override {
    const auto lease = backend().Acquire();
    return Lifecycle::CommitPrepared(backend(), txid, participants, ddl_operations);
  }

  int64_t CommitImplicitTransaction(const std::string& txid, int64_t snapshot_tsn,
                                    const std::vector<TransactionParticipant>& participants,
                                    const std::vector<DdlOperation>& ddl_operations) override {
    const auto lease = backend().Acquire();
    return Lifecycle::CommitImplicit(backend(), txid, snapshot_tsn, participants, ddl_operations);
  }

  void AbortPreparedTransaction(const std::string& txid) override {
    const auto lease = backend().Acquire();
    Lifecycle::Abort(backend(), txid);
  }

  void RecordDatasetBaseline(int64_t table_id, int64_t dataset_version,
                             const std::string& path) override {
    const auto lease = backend().Acquire();
    Writes::InsertBaselineVisibility(backend(), "record dataset baseline", table_id,
                                     dataset_version, path, "baseline");
  }

  int64_t GcWatermark(int64_t retention_seconds) override {
    const auto lease = backend().Acquire();
    return Lifecycle::GcWatermark(backend(), retention_seconds);
  }

  bool LatestVisibleCommitTsn(int64_t table_id, int64_t& commit_tsn) override {
    const auto lease = backend().Acquire();
    return Lifecycle::LatestVisibleCommitTsn(backend(), table_id, commit_tsn);
  }

  int64_t CurrentCommitTsn() override {
    const auto lease = backend().Acquire();
    return Lifecycle::CurrentCommitTsn(backend());
  }

  void EnsureTransaction(const std::string& txid, int64_t snapshot_tsn) override {
    const auto lease = backend().Acquire();
    Lifecycle::Ensure(backend(), txid, snapshot_tsn);
  }

  bool GetCatalog(const std::string& name, CatalogInfo& catalog) override {
    const auto lease = backend().Acquire();
    return backend().ReadCatalog(name, catalog);
  }

  bool GetSchema(int64_t catalog_id, const std::string& name, SchemaInfo& schema) override {
    const auto lease = backend().Acquire();
    return backend().ReadSchema(catalog_id, name, schema);
  }

  bool GetTable(int64_t schema_id, const std::string& name, TableInfo& table) override {
    const auto lease = backend().Acquire();
    return backend().ReadTable(schema_id, name, table);
  }

  bool GetIndex(const std::string& name, IndexInfo& index) override {
    const auto lease = backend().Acquire();
    return backend().ReadIndex(name, index);
  }

  bool GetFunction(const std::string& name, FunctionInfo& result) override {
    const auto lease = backend().Acquire();
    return backend().ReadFunction(name, result);
  }

  TableUpdateResult SwapTables(int64_t first_id, int64_t second_id, int64_t first_version,
                               int64_t second_version) override {
    const auto lease = backend().Acquire();
    return SwapTablesOf(backend(), first_id, second_id, first_version, second_version);
  }

  void UpdateTableWriteVersion(const std::string& txid, int64_t table_id,
                               int64_t new_version) override {
    const auto lease = backend().Acquire();
    const auto now = NowIso8601();
    (void)backend().ExecuteWrite(
        "update participant version", sql::kTransactionMarkParticipant,
        {ParamNumber(new_version), ParamText(txid), ParamNumber(table_id)});
    (void)backend().ExecuteWrite("touch transaction", sql::kTransactionTouch,
                                 {ParamText(now), ParamText(txid)});
  }

  void UpdateParticipantMemWalArtifacts(const std::string& txid, int64_t table_id,
                                        const std::string& artifacts) override {
    const auto lease = backend().Acquire();
    const auto now = NowIso8601();
    (void)backend().ExecuteWrite("update participant memwal ranges",
                                 sql::kTransactionUpdateParticipantMemWalRanges,
                                 {ParamText(artifacts), ParamText(txid), ParamNumber(table_id)});
    (void)backend().ExecuteWrite("touch transaction", sql::kTransactionTouch,
                                 {ParamText(now), ParamText(txid)});
  }

  void RecordGcTask(const std::string& kind, int64_t table_id, const std::string& path,
                    int64_t dataset_version, const std::string& payload) override {
    const auto lease = backend().Acquire();
    (void)backend().ExecuteWrite(
        "record gc task", sql::kTransactionRecordGcTask,
        {ParamText(kind), ParamNumber(table_id), ParamText(path), ParamNumber(dataset_version),
         ParamText(payload), ParamText(NowIso8601())});
  }

  void DeleteGcTask(int64_t task_id, const std::string& owner) override {
    const auto lease = backend().Acquire();
    (void)backend().ExecuteWrite("delete gc task", sql::kTransactionDeleteGcTask,
                                 {ParamNumber(task_id), ParamText(owner)});
  }

  void FailGcTask(int64_t task_id, const std::string& owner) override {
    const auto lease = backend().Acquire();
    (void)backend().ExecuteWrite("fail gc task", sql::kTransactionFailGcTask,
                                 {ParamText(NowIso8601()), ParamNumber(task_id), ParamText(owner)});
  }

  void DeleteVisibilityBefore(int64_t table_id, int64_t before_commit_tsn,
                              bool include_memwal) override {
    const auto lease = backend().Acquire();
    const char* const statement = include_memwal
                                      ? sql::kTransactionDeleteVisibilityBefore
                                      : sql::kTransactionDeleteEmptyMemWalVisibilityBefore;
    (void)backend().ExecuteWrite(
        include_memwal ? "delete visibility history" : "delete empty memwal visibility history",
        statement, {ParamNumber(table_id), ParamNumber(before_commit_tsn)});
  }

  void DeleteVisibilityThrough(int64_t table_id, int64_t through_commit_tsn,
                               bool include_memwal) override {
    const auto lease = backend().Acquire();
    const char* const statement = include_memwal
                                      ? sql::kTransactionDeleteVisibilityThrough
                                      : sql::kTransactionDeleteEmptyMemWalVisibilityThrough;
    (void)backend().ExecuteWrite(
        include_memwal ? "delete visibility history through cutoff"
                       : "delete empty memwal visibility history through cutoff",
        statement, {ParamNumber(table_id), ParamNumber(through_commit_tsn)});
  }

private:
  Derived& backend() {
    return static_cast<Derived&>(*this);
  }
};

}
