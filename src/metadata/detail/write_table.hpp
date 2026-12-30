#pragma once

#include "write_core.hpp"

namespace hyleon::metadata {

template <class Backend>
WriteResult MetadataWrites<Backend>::CreateTable(Backend& backend, int64_t schema_id,
                                                 const std::string& name,
                                                 const std::string& location,
                                                 const std::string& snapshot_id, TableInfo& table,
                                                 int64_t owner_id) {
  const auto now = NowIso8601();
  table = TableInfo();
  const MetadataParams params{ParamNumber(schema_id), ParamText(name), ParamText(location),
                              ParamText(snapshot_id), ParamText(now),  ParamNumber(owner_id)};
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("create table", detail::kInsertTable, params);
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

template <class Backend>
WriteResult MetadataWrites<Backend>::ReplaceTable(Backend& backend, int64_t schema_id,
                                                  const std::string& name,
                                                  const std::string& location,
                                                  const std::string& snapshot_id, TableInfo& table,
                                                  int64_t owner_id) {
  const auto now = NowIso8601();
  table = TableInfo();
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  try {
    RunMetadataTransaction(backend, [&]() {
      const auto close_tsn = backend.NextCommitTsn();
      CloseTableVersions(backend, schema_id, name, close_tsn);
      CloseIndexVersionsForTableName(backend, schema_id, name, close_tsn);
      backend.ExecuteWrite("remove replaced table statistics",
                           detail::kDeleteReplacedTableStatistics,
                           {ParamNumber(schema_id), ParamText(name)});
      backend.ExecuteWrite("remove replaced table indexes", detail::kDeleteReplacedTableIndexes,
                           {ParamNumber(schema_id), ParamText(name)});
      backend.ExecuteWrite("remove replaced table privileges",
                           detail::kDeleteReplacedTablePrivileges,
                           {ParamNumber(schema_id), ParamText(name)});
      backend.ExecuteWrite("remove replaced table row", detail::kDeleteReplacedTable,
                           {ParamNumber(schema_id), ParamText(name)});
      outcome =
          backend.ExecuteWrite("create table", detail::kInsertTable,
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

template <class Backend>
WriteResult MetadataWrites<Backend>::DropTable(Backend& backend, int64_t schema_id,
                                               const std::string& name) {
  const auto now = NowIso8601();
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("drop table", detail::kDeleteTable,
                                   {ParamText(now), ParamNumber(schema_id), ParamText(name)});
    backend.ExecuteWrite("drop table indexes", detail::kDeleteTableIndexes,
                         {ParamText(now), ParamNumber(schema_id), ParamText(name)});
    if (outcome == MetadataWriteOutcome::Changed) {
      const auto tsn = backend.NextCommitTsn();
      CloseTableVersions(backend, schema_id, name, tsn);
      CloseIndexVersionsForTableName(backend, schema_id, name, tsn);
    }
  });
  return ClassifyWriteOrAbsent(backend, outcome, "drop table '" + name + "'", detail::kProbeTable,
                               detail::kProbeTableDropped,
                               {ParamNumber(schema_id), ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::BeginPurgeTable(Backend& backend, int64_t schema_id,
                                                     const std::string& name) {
  const auto now = NowIso8601();
  return ClassifyWrite(backend,
                       backend.ExecuteWrite("begin purge table", detail::kBeginPurgeTable,
                                            {ParamText(now), ParamText(now), ParamNumber(schema_id),
                                             ParamText(name)}),
                       "begin purging table '" + name + "'", detail::kProbeTableDropped,
                       {ParamNumber(schema_id), ParamText(name)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::PurgeTable(Backend& backend, int64_t schema_id,
                                                const std::string& name) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    backend.ExecuteWrite("purge table privileges", detail::kPurgeTablePrivileges,
                         {ParamNumber(schema_id), ParamText(name)});
    backend.ExecuteWrite("remove dropped table statistics", detail::kDeleteDroppedTableStatistics,
                         {ParamNumber(schema_id), ParamText(name)});
    backend.ExecuteWrite("remove dropped table indexes", detail::kDeleteDroppedTableIndexes,
                         {ParamNumber(schema_id), ParamText(name)});
    outcome = backend.ExecuteWrite("remove dropped table row", detail::kDeleteDroppedTable,
                                   {ParamNumber(schema_id), ParamText(name)});
  });
  return ClassifyWrite(backend, outcome, "purge table '" + name + "'", detail::kProbeTableDropped,
                       {ParamNumber(schema_id), ParamText(name)});
}

template <class Backend>
TableUpdateResult MetadataWrites<Backend>::RestoreTable(Backend& backend, int64_t schema_id,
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
          "restore table", detail::kRestoreTable,
          {ParamText(restored), ParamText(now), ParamNumber(schema_id), ParamText(name)});
      if (outcome == MetadataWriteOutcome::Duplicate) {
        throw MetadataRestoreNameClash{};
      }
      if (outcome != MetadataWriteOutcome::Changed) {
        return;
      }
      if (backend.ExecuteWrite("restore table indexes", detail::kRestoreTableIndexes,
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
      if (backend.ReadExists(detail::kProbeTable, {ParamNumber(schema_id), ParamText(name)})) {
        return TableUpdateResult::NameTaken;
      }
      return backend.ReadExists(detail::kProbeTableDropped,
                                {ParamNumber(schema_id), ParamText(name)})
                 ? TableUpdateResult::VersionConflict
                 : TableUpdateResult::NotFound;
  }
  return backend.ReadTable(schema_id, restored, table) ? TableUpdateResult::Updated
                                                       : TableUpdateResult::VersionConflict;
}

template <class Backend>
TableUpdateResult MetadataWrites<Backend>::RenameTable(Backend& backend, int64_t table_id,
                                                       const std::string& new_name,
                                                       int64_t expected_version) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("rename table", detail::kRenameTable,
                                   {ParamText(new_name), ParamText(NowIso8601()),
                                    ParamNumber(table_id), ParamNumber(expected_version)});
    if (outcome == MetadataWriteOutcome::Changed) {
      const auto tsn = backend.NextCommitTsn();
      (void)backend.ExecuteWrite("close renamed table version",
                                 detail::kObjectVersionCloseTableById,
                                 {ParamNumber(tsn), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("record renamed table version",
                                 detail::kObjectVersionInsertTableById,
                                 {ParamNumber(tsn), ParamNumber(table_id)});
    }
  });
  return TableUpdateResultOf(outcome);
}

template <class Backend>
TableUpdateResult MetadataWrites<Backend>::MoveTable(Backend& backend, int64_t table_id,
                                                     int64_t new_schema_id,
                                                     const std::string& new_location,
                                                     int64_t expected_version) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite(
        "move table", detail::kMoveTable,
        {ParamNumber(new_schema_id), ParamText(new_location), ParamText(NowIso8601()),
         ParamNumber(table_id), ParamNumber(expected_version)});
    if (outcome == MetadataWriteOutcome::Changed) {
      const auto tsn = backend.NextCommitTsn();
      (void)backend.ExecuteWrite("close moved table version", detail::kObjectVersionCloseTableById,
                                 {ParamNumber(tsn), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("record moved table version",
                                 detail::kObjectVersionInsertTableById,
                                 {ParamNumber(tsn), ParamNumber(table_id)});
    }
  });
  return TableUpdateResultOf(outcome);
}

template <class Backend>
WriteResult MetadataWrites<Backend>::UpdateTableSnapshot(Backend& backend, int64_t table_id,
                                                         const std::string& snapshot_id,
                                                         int64_t expected_version) {
  return ClassifyWrite(backend,
                       backend.ExecuteWrite("update table snapshot", detail::kUpdateTableSnapshot,
                                            {ParamText(snapshot_id), ParamText(NowIso8601()),
                                             ParamNumber(table_id), ParamNumber(expected_version)}),
                       "update the snapshot of table " + std::to_string(table_id),
                       detail::kProbeTableById, {ParamNumber(table_id)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::UpdateTableFragments(Backend& backend, int64_t table_id,
                                                          int64_t dataset_version,
                                                          const std::string& fragments_json,
                                                          int64_t expected_version) {
  return ClassifyWrite(backend,
                       backend.ExecuteWrite("update table fragments", detail::kUpdateTableFragments,
                                            {ParamNumber(dataset_version),
                                             ParamText(fragments_json), ParamText(NowIso8601()),
                                             ParamNumber(table_id), ParamNumber(expected_version)}),
                       "update fragments of table " + std::to_string(table_id),
                       detail::kProbeTableById, {ParamNumber(table_id)});
}

template <class Backend>
WriteResult MetadataWrites<Backend>::UpdateTableCatalogFragments(
    Backend& backend, int64_t table_id, const std::string& fragments_json,
    int64_t fragments_version, int64_t expected_fragments_version) {
  return ClassifyWrite(
      backend,
      backend.ExecuteWrite(
          "update table catalog fragments", detail::kUpdateTableCatalogFragments,
          {ParamText(fragments_json), ParamNumber(fragments_version), ParamText(NowIso8601()),
           ParamNumber(table_id), ParamNumber(expected_fragments_version)}),
      "update the catalog fragments of table " + std::to_string(table_id), detail::kProbeTableById,
      {ParamNumber(table_id)});
}

template <class Backend>
TableUpdateResult MetadataWrites<Backend>::SetStatisticsRetention(Backend& backend,
                                                                  int64_t table_id,
                                                                  int64_t retention,
                                                                  int64_t expected_version) {
  ValidateStatisticsRetention(retention, kStatisticsRetentionInherit);
  return TableUpdateResultOf(
      backend.ExecuteWrite("set statistics retention", detail::kSetStatisticsRetention,
                           {ParamNumber(retention), ParamText(NowIso8601()), ParamNumber(table_id),
                            ParamNumber(expected_version)}));
}

template <class Backend>
void MetadataWrites<Backend>::UpsertStatistics(Backend& backend, const StatisticsInfo& statistics,
                                               int64_t retention) {
  ValidateStatisticsRetention(retention, kMinimumStatisticsRetention);
  RunMetadataTransaction(backend, [&]() {
    backend.ExecuteWrite("write statistics", detail::kUpsertStatistics,
                         {ParamNumber(statistics.table_id), ParamText(statistics.snapshot_id),
                          ParamNumber(statistics.row_count), ParamText(statistics.columns_json),
                          ParamText(StatisticsCollectedAt(statistics))});
    backend.ExecuteWrite("evict statistics", detail::kEvictStatistics,
                         {ParamNumber(statistics.table_id), ParamNumber(retention)});
  });
}

}
