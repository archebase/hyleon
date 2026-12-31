#pragma once

#include "failure.hpp"
#include "hyleon/metadata/metadata_store.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <iomanip>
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
}
