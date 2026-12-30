#pragma once

#include "format.hpp"
#include "transaction.hpp"
#include "write_catalog.hpp"
#include "write_core.hpp"
#include "write_index.hpp"
#include "write_privileges.hpp"
#include "write_roles.hpp"
#include "write_table.hpp"
#include "write_transaction.hpp"
namespace hyleon::metadata {
template <class Backend>
struct TransactionLifecycle {
  using Writes = MetadataWrites<Backend>;

  static void Prepare(Backend& backend, const std::string& txid, int64_t snapshot_tsn,
                      const std::vector<TransactionParticipant>& participants) {
    RunMetadataTransaction(backend, [&]() {
      const auto now = NowIso8601();
      const auto inserted =
          backend.ExecuteWrite("insert transaction", detail::kTransactionInsertTx,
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
          backend.ExecuteWrite("mark transaction aborted", detail::kTransactionMarkAborted,
                               {ParamText(now), ParamText(txid)});
      if (aborted != MetadataWriteOutcome::Changed) {
        return;
      }
      {
        auto participants = backend.Read(detail::kTransactionListParticipants, {ParamText(txid)},
                                         "list transaction participants");
        for (decltype(participants.Rows()) row = 0; row < participants.Rows(); row++) {
          const auto base_version = participants.Int64At(row, 3, "participant base version");
          const auto new_version = participants.Int64At(row, 1, "participant new version");
          if (new_version > base_version) {
            (void)backend.ExecuteWrite(
                "record hidden version gc task", detail::kTransactionRecordGcTask,
                {ParamText("version"),
                 ParamNumber(participants.Int64At(row, 0, "participant table id")),
                 ParamText(participants.TextAt(row, 2)), ParamNumber(new_version), ParamText(""),
                 ParamText(now)});
          }
        }
      }
      {
        auto memwal = backend.Read(detail::kTransactionListMemWalParticipants, {ParamText(txid)},
                                   "list memwal participants");
        for (decltype(memwal.Rows()) row = 0; row < memwal.Rows(); row++) {
          (void)backend.ExecuteWrite(
              "record memwal gc task", detail::kTransactionRecordGcTask,
              {ParamText("memwal_tx:" + txid),
               ParamNumber(memwal.Int64At(row, 0, "memwal table id")),
               ParamText(memwal.TextAt(row, 1)), ParamNumber(0), ParamText(""), ParamText(now)});
        }
      }
      {
        auto created = backend.Read(detail::kTransactionSelectTxBaselineVisibility,
                                    {ParamText(txid)}, "list created table artifacts");
        for (decltype(created.Rows()) row = 0; row < created.Rows(); row++) {
          const auto table_id = created.Int64At(row, 0, "created table id");
          auto live =
              backend.Read(detail::kProbeTableById, {ParamNumber(table_id)}, "check live table");
          if (live.Rows() > 0) {
            continue;
          }
          const auto path = created.TextAt(row, 1);
          if (!path.empty()) {
            (void)backend.ExecuteWrite(
                "record orphan dataset gc task", detail::kTransactionRecordGcTask,
                {ParamText("dataset_path"), ParamNumber(table_id), ParamText(path), ParamNumber(0),
                 ParamText(""), ParamText(now)});
          }
          (void)backend.ExecuteWrite("delete orphan visibility",
                                     detail::kTransactionDeleteOrphanVisibility,
                                     {ParamNumber(table_id)});
        }
      }
    });
  }

  static void Ensure(Backend& backend, const std::string& txid, int64_t snapshot_tsn) {
    RunMetadataTransaction(backend, [&]() {
      const auto now = NowIso8601();
      (void)backend.ExecuteWrite("ensure transaction", detail::kTransactionEnsureTx,
                                 {ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
      (void)backend.ExecuteWrite("touch transaction", detail::kTransactionTouch,
                                 {ParamText(now), ParamText(txid)});
    });
  }

  static int64_t GcWatermark(Backend& backend, int64_t retention_seconds) {
    int64_t watermark = 0;
    if (retention_seconds > 0) {
      auto retained = backend.Read(detail::kTransactionRetentionFloor,
                                   {ParamNumber(NowUnixSeconds() - retention_seconds)},
                                   "read the retention watermark");
      if (retained.Rows() > 0) {
        watermark = retained.Int64At(0, 0, "the retention watermark");
      }
    }
    auto active = backend.Read(detail::kTransactionMinActiveWriteSnapshot, {},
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
    auto latest = backend.Read(detail::kTransactionLatestVisibleCommit, {ParamNumber(table_id)},
                               "read the latest visible commit tsn");
    if (latest.Rows() == 0) {
      return false;
    }
    commit_tsn = latest.Int64At(0, 0, "the latest visible commit tsn");
    return true;
  }

  static int64_t CurrentCommitTsn(Backend& backend) {
    auto latest = backend.Read(detail::kTimestampOracleSelect, {}, "read the current commit tsn");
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
        (void)backend.ExecuteWrite("ensure transaction", detail::kTransactionEnsureTx,
                                   {ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
        for (const auto& participant : participants) {
          if (participant.write_mode == "base_write") {
            throw MetadataError(
                "metadata: implicit transaction commit does not support base writes");
          }
          if (!participant.memwal) {
            (void)backend.ExecuteWrite(
                "insert baseline visibility", detail::kTransactionInsertVisibleBaseline,
                {ParamNumber(participant.table_id), ParamNumber(participant.base_version),
                 ParamText(participant.path), ParamText(txid)});
          }
        }
      } else {
        {
          auto state = backend.Read(detail::kTransactionReadState, {ParamText(txid)},
                                    "read the transaction state");
          const bool prepared = state.Rows() > 0 && state.TextAt(0, 0) == "PREPARED";
          if (!prepared) {
            throw MetadataError("metadata: transaction is not prepared");
          }
        }
        {
          auto snapshot = backend.Read(detail::kTransactionReadSnapshot, {ParamText(txid)},
                                       "read the transaction snapshot tsn");
          if (snapshot.Rows() > 0) {
            snapshot_tsn = snapshot.Int64At(0, 0, "the transaction snapshot tsn");
          }
        }
      }
      auto require_table_unchanged = [&](int64_t table_id) {
        auto latest = backend.Read(detail::kTransactionLatestVisibleCommit, {ParamNumber(table_id)},
                                   "read the latest visible commit tsn");
        if (latest.Rows() > 0 &&
            latest.Int64At(0, 0, "the latest visible commit tsn") > snapshot_tsn) {
          conflict();
        }
      };
      std::vector<PlannedVisibility> planned_visibility;
      for (const auto& participant : participants) {
        auto latest =
            backend.Read(detail::kTransactionLatestVersion, {ParamNumber(participant.table_id)},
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
          Writes::RequireNoRow(backend, detail::kTransactionNonAppendWriteAfterSnapshot,
                               {ParamNumber(participant.table_id), ParamNumber(snapshot_tsn)},
                               "check non-append commits after snapshot");
        } else if (append_only || concurrent_memwal_write) {
          if (version_changed) {
            Writes::RequireNoRow(backend, detail::kTransactionLogicalBasePublicationAfter,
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
            backend.Read(detail::kTimestampOracleIncrementReturning, {}, "allocate the commit tsn");
        if (allocated.Rows() == 0) {
          throw MetadataError("metadata: commit sequence row is missing");
        }
        commit_tsn = allocated.Int64At(0, 0, "the allocated commit tsn");
      } else {
        (void)backend.ExecuteWrite("increment timestamp oracle", detail::kTimestampOracleIncrement,
                                   {});
        auto sequence =
            backend.Read(detail::kTimestampOracleSelect, {}, "read the allocated commit tsn");
        if (sequence.Rows() == 0) {
          throw MetadataError("metadata: commit sequence row is missing");
        }
        commit_tsn = sequence.Int64At(0, 0, "the allocated commit tsn");
      }
      (void)backend.ExecuteWrite("record commit timestamp", detail::kTransactionInsertCommit,
                                 {ParamNumber(commit_tsn), ParamNumber(NowUnixSeconds())});
      for (const auto& operation : ddl_operations) {
        CommitDdlOperation(backend, txid, now, commit_tsn, snapshot_tsn, operation,
                           require_table_unchanged);
      }
      for (const auto& planned : planned_visibility) {
        (void)backend.ExecuteWrite(
            "record visible dataset version", detail::kTransactionInsertVisible,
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
              "insert transaction participant", detail::kTransactionInsertParticipantWithRanges,
              {ParamText(txid), ParamNumber(participant.table_id),
               ParamNumber(participant.base_version), ParamNumber(participant.new_version),
               ParamText(participant.path), ParamText(participant.memwal ? "true" : "false"),
               ParamText(participant.write_mode), ParamText(memwal_ranges)});
        }
      } else {
        for (const auto& participant : participants) {
          if (participant.memwal && !participant.memwal_ranges.empty()) {
            (void)backend.ExecuteWrite("update participant memwal ranges",
                                       detail::kTransactionUpdateParticipantMemWalRanges,
                                       {ParamText(participant.memwal_ranges), ParamText(txid),
                                        ParamNumber(participant.table_id)});
          }
          (void)backend.ExecuteWrite("mark transaction participant",
                                     detail::kTransactionMarkParticipant,
                                     {ParamNumber(participant.new_version), ParamText(txid),
                                      ParamNumber(participant.table_id)});
        }
      }
      const auto committed =
          backend.ExecuteWrite("mark transaction committed", detail::kTransactionMarkCommitted,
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
      Writes::RequireRow(backend, detail::kTransactionLiveSchemaById, {ParamNumber(schema_id)},
                         "check schema");
      Writes::RequireNoRow(backend, detail::kProbeTable, {ParamNumber(schema_id), ParamText(name)},
                           "check table name");
      (void)backend.ExecuteWrite(
          "commit pending create table", detail::kTransactionCommitCreateTable,
          {ParamNumber(table_id), ParamNumber(schema_id), ParamText(name), ParamText(location),
           ParamText(now), ParamNumber(dataset_version), ParamNumber(operation.owner_id)});
      Writes::InsertBaselineVisibility(backend, "insert pending table baseline", table_id,
                                       dataset_version, path, txid);
      (void)backend.ExecuteWrite("record pending table version",
                                 detail::kObjectVersionInsertTableById,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
    } else if (action == "RENAME_TABLE") {
      Writes::RequireRow(backend, detail::kTransactionLiveTableByIdentity,
                         {ParamNumber(table_id), ParamNumber(schema_id), ParamText(name)},
                         "check live table");
      if (name != new_name) {
        Writes::RequireNoRow(backend, detail::kProbeTable,
                             {ParamNumber(schema_id), ParamText(new_name)},
                             "check target table name");
      }
      require_table_unchanged(table_id);
      (void)backend.ExecuteWrite("close renamed table version",
                                 detail::kObjectVersionCloseTableById,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("commit pending rename table",
                                 detail::kTransactionCommitRenameTable,
                                 {ParamText(new_name), ParamText(now), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("record renamed table version",
                                 detail::kObjectVersionInsertTableById,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
    } else if (action == "CREATE_SCHEMA") {
      Writes::RequireNoRow(backend, detail::kTransactionLiveSchemaByName,
                           {ParamNumber(catalog_id), ParamText(name)}, "check schema name");
      (void)backend.ExecuteWrite(
          "commit pending create schema", detail::kTransactionCommitCreateSchema,
          {ParamNumber(schema_id), ParamNumber(catalog_id), ParamText(name), ParamText(location),
           ParamText(now), ParamNumber(operation.owner_id)});
      (void)backend.ExecuteWrite("record pending schema version",
                                 detail::kObjectVersionInsertSchemaById,
                                 {ParamNumber(commit_tsn), ParamNumber(schema_id)});
    } else if (action == "DROP_SCHEMA") {
      {
        auto live = backend.Read(detail::kTransactionLiveSchemaByName,
                                 {ParamNumber(catalog_id), ParamText(name)}, "check live schema");
        const bool missing =
            live.Rows() == 0 || live.Int64At(0, 0, "the live schema id") != schema_id;
        if (missing) {
          throw MetadataTransactionConflict();
        }
      }
      Writes::RequireNoRow(
          backend, detail::kTransactionObjectVersionChangedAfterSnapshot,
          {ParamNumber(schema_id), ParamNumber(catalog_id), ParamNumber(snapshot_tsn)},
          "check schema changes");
      {
        auto tables = backend.Read(detail::kTransactionSelectSchemaTableIds,
                                   {ParamNumber(schema_id)}, "list schema tables");
        const std::vector<int64_t> table_ids = ReadIdColumn(tables, "schema table id");
        for (const auto id : table_ids) {
          require_table_unchanged(id);
          Writes::RequireNoRow(backend, detail::kTransactionActiveBaseParticipant,
                               {ParamNumber(id), ParamText(txid)}, "check active base participant");
        }
      }
      (void)backend.ExecuteWrite("close dropped schema version",
                                 detail::kObjectVersionCloseSchemaById,
                                 {ParamNumber(commit_tsn), ParamNumber(schema_id)});
      (void)backend.ExecuteWrite("close dropped schema table versions",
                                 detail::kObjectVersionCloseSchemaTablesById,
                                 {ParamNumber(commit_tsn), ParamNumber(schema_id)});
      (void)backend.ExecuteWrite(
          "close dropped schema index versions", detail::kCloseIndexVersionsForSchema,
          {ParamNumber(commit_tsn), ParamNumber(catalog_id), ParamText(name)});
      (void)backend.ExecuteWrite("drop schema indexes", detail::kDeleteSchemaIndexes,
                                 {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      (void)backend.ExecuteWrite("drop schema tables", detail::kDeleteSchemaTables,
                                 {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
      (void)backend.ExecuteWrite("drop schema", detail::kDeleteSchema,
                                 {ParamText(now), ParamNumber(catalog_id), ParamText(name)});
    } else if (action == "CREATE_INDEX") {
      Writes::RequireRow(backend, detail::kProbeTableById, {ParamNumber(table_id)}, "check table");
      require_table_unchanged(table_id);
      Writes::RequireNoRow(backend, detail::kTransactionActiveBaseParticipant,
                           {ParamNumber(table_id), ParamText(txid)},
                           "check active base participant");
      if (!replace_existing) {
        Writes::RequireNoRow(backend, detail::kTransactionLiveIndexIdByName, {ParamText(name)},
                             "check index name");
      }
      (void)backend.ExecuteWrite("close replaced index versions", detail::kCloseIndexVersionByName,
                                 {ParamNumber(commit_tsn), ParamText(name)});
      (void)backend.ExecuteWrite("delete pending index by name",
                                 detail::kTransactionCommitDeleteIndexByName, {ParamText(name)});
      (void)backend.ExecuteWrite(
          "commit pending create index", detail::kTransactionCommitInsertIndex,
          {ParamNumber(table_id), ParamText(name), ParamText(index_type), ParamText(columns_json),
           ParamText(params_json), ParamText(details_json), ParamText(now)});
      IndexInfo created_index;
      if (backend.ReadIndex(name, created_index)) {
        (void)backend.ExecuteWrite("record pending index version", detail::kInsertIndexVersionById,
                                   {ParamNumber(commit_tsn), ParamNumber(created_index.id)});
      }
    } else if (action == "DROP_INDEX") {
      {
        auto live_index = backend.Read(detail::kTransactionLiveIndexVersion,
                                       {ParamNumber(index_id)}, "check live index");
        const bool missing = live_index.Rows() == 0 ||
                             live_index.Int64At(0, 0, "the live index version") != index_version;
        if (missing) {
          throw MetadataTransactionConflict();
        }
      }
      require_table_unchanged(table_id);
      Writes::RequireNoRow(backend, detail::kTransactionActiveBaseParticipant,
                           {ParamNumber(table_id), ParamText(txid)},
                           "check active base participant");
      (void)backend.ExecuteWrite("close dropped index version", detail::kCloseIndexVersionById,
                                 {ParamNumber(commit_tsn), ParamNumber(index_id)});
      const auto dropped =
          backend.ExecuteWrite("commit pending drop index", detail::kDeleteIndex,
                               {ParamNumber(index_id), ParamNumber(index_version)});
      if (dropped != MetadataWriteOutcome::Changed) {
        throw MetadataTransactionConflict();
      }
    } else if (action == "DROP_TABLE") {
      Writes::RequireRow(backend, detail::kTransactionLiveTableByIdentity,
                         {ParamNumber(table_id), ParamNumber(schema_id), ParamText(name)},
                         "check live table");
      require_table_unchanged(table_id);
      Writes::RequireNoRow(backend, detail::kTransactionActiveBaseParticipant,
                           {ParamNumber(table_id), ParamText(txid)},
                           "check active base participant");
      (void)backend.ExecuteWrite("close dropped table version",
                                 detail::kObjectVersionCloseTableById,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("close dropped table index versions",
                                 detail::kCloseIndexVersionsForTable,
                                 {ParamNumber(commit_tsn), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("commit pending drop table", detail::kTransactionCommitDropTable,
                                 {ParamText(now), ParamNumber(table_id)});
      (void)backend.ExecuteWrite("tombstone pending drop table indexes",
                                 detail::kTransactionCommitDropTableIndexes,
                                 {ParamText(now), ParamNumber(table_id)});
    }
  }
};

}
