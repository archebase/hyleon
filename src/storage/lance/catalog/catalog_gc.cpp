#include "../transaction/transaction_manager.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/copy_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_generator.hpp"
#include "duckdb/catalog/default/default_schemas.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/arrow/arrow_converter.hpp"
#include "duckdb/common/arrow/arrow_type_extension.hpp"
#include "duckdb/common/enums/access_mode.hpp"
#include "duckdb/common/enums/on_create_conflict.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/exception_format_value.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/operator/persistent/physical_batch_copy_to_file.hpp"
#include "duckdb/execution/operator/persistent/physical_copy_to_file.hpp"
#include "duckdb/execution/operator/scan/physical_empty_result.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/hyleon/auth/access_control.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/index/column_stats.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/sql/location_relative.hpp"
#include "duckdb/hyleon/storage/lance/sql/session_state.hpp"
#include "duckdb/hyleon/storage/lance/transaction/delete.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/hyleon/storage/lance/transaction/merge.hpp"
#include "duckdb/hyleon/storage/lance/transaction/pending_transaction_entries.hpp"
#include "duckdb/hyleon/storage/lance/transaction/update.hpp"
#include "duckdb/hyleon/storage/lance/transaction/write.hpp"
#include "duckdb/hyleon/storage/lance/transaction/writer_sink.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace duckdb::hyleon::storage::lance::catalog;
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance::ffi;
using namespace duckdb::hyleon::storage::lance::index;
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance::transaction;
using namespace duckdb::hyleon::auth;
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::json;
using namespace ::hyleon::metadata;

namespace duckdb::hyleon::storage::lance::catalog {

bool CleanupLanceVersions(ClientContext& context, const string& path,
                          const vector<uint64_t>& versions, int64_t* out_latest_version) {
  if (versions.empty()) {
    return true;
  }
  const LanceResolvedStorageOptions resolved(context, path);
  const string& open_path = resolved.OpenPath();
  const vector<string>& option_keys = resolved.Keys();
  const vector<string>& option_values = resolved.Values();
  auto dataset = LanceOpenResolvedDataset(context, open_path, option_keys, option_values);
  if (!dataset) {
    return false;
  }
  if (out_latest_version != nullptr) {
    *out_latest_version = lance_dataset_version(dataset.Handle());
  }
  string options = R"({"older_than_seconds":0,"delete_unverified":true,)"
                   R"("error_if_tagged_old_versions":false,"versions":[)";
  for (idx_t index = 0; index < versions.size(); index++) {
    if (index > 0) {
      options += ",";
    }
    options += to_string(versions[index]);
  }
  options += "]}";
  char* metrics = nullptr;
  auto rc =
      lance_dataset_cleanup_old_versions_with_options(dataset.Handle(), options.c_str(), &metrics);
  LanceFreeFfiString(metrics);
  return rc == 0;
}

int64_t TransactionOptionSeconds(ClientContext& context, const char* option) {
  return duckdb::hyleon::extension::ReadOptionInteger(context, HYLEON_METADATA_OPTIONS(), option);
}

bool HasUncompactedMemWal(const vector<::hyleon::metadata::VisibleVersionRow>& history) {
  bool uncompacted = false;
  for (const auto& row : history) {
    uncompacted = !row.memwal_ranges.empty();
  }
  return uncompacted;
}

int64_t OldestUncompactedMemWalCommit(
    const vector<::hyleon::metadata::VisibleVersionRow>& history) {
  int64_t oldest = 0;
  for (const auto& row : history) {
    if (row.memwal_ranges.empty()) {
      oldest = 0;
    } else if (oldest == 0) {
      oldest = row.commit_tsn;
    }
  }
  return oldest;
}

void RemoveCompactedMemWalSstables(ClientContext& context, const string& path,
                                   const string& artifacts) {
  if (path.empty() || artifacts.empty()) {
    return;
  }
  const LanceResolvedStorageOptions resolved(context, path);
  const string& open_path = resolved.OpenPath();
  const vector<string>& option_keys = resolved.Keys();
  const vector<string>& option_values = resolved.Values();
  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  const auto rc = lance_mem_wal_remove_compacted_sstables(
      open_path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count(),
      nullptr, artifacts.c_str());
  if (rc < 0) {
    throw IOException("Failed to clean up compacted MemWAL sstables for '" + path + "'" +
                      LanceFormatErrorSuffix());
  }
}

bool CompactMemWalForGc(ClientContext& context, ::hyleon::metadata::MetadataStore& store,
                        const ::hyleon::metadata::GcTask& task) {
  if (task.path.empty()) {
    return true;
  }
  const int64_t snapshot_tsn = store.CurrentCommitTsn();
  int64_t base_version = 0;
  if (!store.VisibleDatasetVersion(task.table_id, snapshot_tsn, base_version) ||
      base_version <= 0) {
    return true;
  }
  const string txid = NewHyleonId("gc-compact");
  ::hyleon::metadata::TransactionParticipant participant{
      task.table_id, base_version, base_version, task.path, false, "", "base_write"};
  store.PrepareTableWrite(txid, snapshot_tsn, participant);
  try {
    const LanceResolvedStorageOptions resolved(context, task.path);
    const string& open_path = resolved.OpenPath();
    vector<string> option_keys = resolved.Keys();
    vector<string> option_values = resolved.Values();
    vector<string> visible_txids;
    store.VisibleMemWalTransactions(task.table_id, snapshot_tsn, visible_txids);
    vector<string> visible_ranges;
    store.VisibleMemWalRanges(task.table_id, snapshot_tsn, visible_ranges);
    string visible_ranges_text;
    for (const auto& entry : visible_ranges) {
      if (entry.empty()) {
        continue;
      }
      if (!visible_ranges_text.empty()) {
        visible_ranges_text += "~";
      }
      visible_ranges_text += entry;
    }
    option_keys.push_back(kLanceInternalMemwalVisibleOption);
    option_values.push_back(::hyleon::common::json::JsonQuotedArray(visible_txids));
    option_keys.push_back(kLanceInternalMemwalVisibleRangesOption);
    option_values.push_back(std::move(visible_ranges_text));
    auto dataset = LanceOpenResolvedDatasetAtVersion(
        context, open_path, static_cast<uint64_t>(base_version), option_keys, option_values);
    if (!dataset) {
      throw IOException("Failed to open Lance dataset for MemWAL GC compaction: " + task.path +
                        LanceFormatErrorSuffix());
    }
    const string options =
        R"({"mem_wal_compaction":true,"index_maintenance":false,"retain_mem_wal_sstables":true,"require_full_mem_wal_visibility":true})";
    char* metrics = nullptr;
    const auto rc =
        lance_dataset_optimize_with_options(dataset.Handle(), options.c_str(), &metrics);
    LanceFreeFfiString(metrics);
    if (rc != 0) {
      throw IOException("Failed to compact MemWAL for GC: " + task.path + LanceFormatErrorSuffix());
    }
    const int64_t new_version = LanceDatasetLatestVersion(context, task.path);
    if (new_version <= base_version) {
      store.AbortPreparedTransaction(txid);
      return true;
    }
    store.UpdateTableWriteVersion(txid, task.table_id, new_version);
    participant.new_version = new_version;
    participant.maintenance_compaction = true;
    participant.maintenance_cutoff_tsn = snapshot_tsn;
    store.CommitPreparedTransaction(txid, {participant}, {});
    LanceInvalidateDatasetCacheForPath(context, task.path);
    return true;
  } catch (...) {
    HyleonRunIgnoringExceptions([&] { store.AbortPreparedTransaction(txid); });
    throw;
  }
}

}  // namespace duckdb::hyleon::storage::lance::catalog

namespace duckdb::hyleon::storage::lance {

using namespace ::duckdb::hyleon::storage::lance::catalog;
using namespace ::duckdb::hyleon::storage::lance::transaction;

void LanceRunTransactionGc(ClientContext& context, ::hyleon::metadata::MetadataStore& store) {
  const auto now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
  const string owner_id = NewHyleonId("maintenance");
  const int64_t retention_seconds = std::max<int64_t>(
      0, TransactionOptionSeconds(context, kHyleonTransactionOptionSnapshotRetentionSeconds));
  const int64_t claim_seconds = std::max<int64_t>(
      1, TransactionOptionSeconds(context, kHyleonTransactionOptionGcTaskClaimSeconds));
  const int64_t transaction_timeout = std::max<int64_t>(
      1, TransactionOptionSeconds(context, kHyleonTransactionOptionTimeoutSeconds));
  try {
    vector<string> stale_transactions;
    store.ListStaleTransactions(now_epoch - transaction_timeout, stale_transactions);
    for (const auto& txid : stale_transactions) {
      try {
        store.AbortPreparedTransaction(txid);
      } catch (...) {
        continue;
      }
    }
    const int64_t watermark = store.GcWatermark(retention_seconds);
    vector<pair<int64_t, string>> ledger_tables;
    store.ListLedgerTablePaths(ledger_tables);
    for (const auto& entry : ledger_tables) {
      vector<::hyleon::metadata::VisibleVersionRow> history;
      store.ListVisibleVersionHistory(entry.first, history);
      int64_t floor_version = 0;
      for (const auto& row : history) {
        if (row.commit_tsn <= watermark && row.dataset_version > floor_version) {
          floor_version = row.dataset_version;
        }
      }
      set<int64_t> seen_versions;
      for (const auto& row : history) {
        if (row.commit_tsn > 0 && row.dataset_version > 0 && row.dataset_version < floor_version &&
            seen_versions.insert(row.dataset_version).second) {
          store.RecordGcTask("version", entry.first, row.path.empty() ? entry.second : row.path,
                             row.dataset_version, "");
        }
      }
      const int64_t oldest_uncompacted = OldestUncompactedMemWalCommit(history);
      if (oldest_uncompacted > 0 && retention_seconds > 0) {
        const int64_t horizon_seconds =
            std::max<int64_t>(1, std::min<int64_t>(300, retention_seconds / 4));
        int64_t horizon_tsn = 0;
        store.SnapshotAtTime(now_epoch - horizon_seconds, horizon_tsn);
        if (oldest_uncompacted <= horizon_tsn) {
          store.RecordGcTask("memwal_compact", entry.first, entry.second, 0, "");
        }
      }
      int64_t compaction_commit = 0;
      int64_t compaction_cutoff = 0;
      for (const auto& row : history) {
        if (row.commit_tsn <= watermark && row.base_publication_kind == "maintenance" &&
            row.commit_tsn > compaction_commit) {
          compaction_commit = row.commit_tsn;
          compaction_cutoff = row.maintenance_cutoff_tsn;
        }
      }
      if (compaction_commit > 0) {
        const int64_t cutoff = compaction_cutoff > 0 ? compaction_cutoff : compaction_commit - 1;
        for (const auto& row : history) {
          if (row.commit_tsn <= cutoff && !row.memwal_ranges.empty()) {
            store.RecordGcTask("memwal_sstable", entry.first,
                               row.path.empty() ? entry.second : row.path, row.commit_tsn,
                               row.memwal_ranges);
          }
        }
        store.DeleteVisibilityThrough(entry.first, cutoff, true);
      } else {
        int64_t floor_commit = 0;
        for (const auto& row : history) {
          if (row.commit_tsn <= watermark && row.commit_tsn > floor_commit) {
            floor_commit = row.commit_tsn;
          }
        }
        if (floor_commit > 0) {
          store.DeleteVisibilityBefore(entry.first, floor_commit, false);
        }
      }
    }
    for (int processed = 0; processed < 64; processed++) {
      vector<::hyleon::metadata::GcTask> tasks;
      store.ClaimGcTasks(owner_id, 1, claim_seconds, tasks);
      if (tasks.empty()) {
        break;
      }
      const auto& task = tasks.front();
      bool task_failed = false;
      auto fail_task = [&]() {
        store.FailGcTask(task.task_id, owner_id);
        task_failed = true;
      };
      try {
        if (task.kind == "version") {
          int64_t latest_version = 0;
          const int64_t current_version = LanceDatasetLatestVersion(context, task.path);
          int64_t visible_version = 0;
          const bool has_visible =
              store.VisibleDatasetVersion(task.table_id, store.CurrentCommitTsn(), visible_version);
          if (current_version > 0 && has_visible && visible_version > 0 &&
              visible_version < current_version && task.dataset_version >= current_version) {
            const LanceResolvedStorageOptions resolved(context, task.path);
            const string& open_path = resolved.OpenPath();
            const vector<string>& option_keys = resolved.Keys();
            const vector<string>& option_values = resolved.Values();
            RestoreLanceDatasetVersion(open_path, option_keys, option_values, visible_version);
            store.DeleteGcTask(task.task_id, owner_id);
            continue;
          }
          if (current_version > 0 && task.dataset_version >= current_version) {
            store.DeleteGcTask(task.task_id, owner_id);
            continue;
          }
          if (!CleanupLanceVersions(context, task.path,
                                    {static_cast<uint64_t>(task.dataset_version)},
                                    &latest_version)) {
            fail_task();
          } else {
            store.DeleteGcTask(task.task_id, owner_id);
          }
        } else if (task.kind == "dataset_path") {
          RemoveLanceDatasetAt(context, task.path);
          store.DeleteGcTask(task.task_id, owner_id);
        } else if (task.kind.starts_with("memwal_tx:")) {
          const auto txid = task.kind.substr(string("memwal_tx:").size());
          vector<pair<string, string>> artifacts;
          store.ListTransactionMemWalArtifacts(txid, artifacts);
          for (const auto& artifact : artifacts) {
            RemoveLanceMemWalSstables(context, artifact.first, artifact.second);
          }
          store.DeleteGcTask(task.task_id, owner_id);
        } else if (task.kind == "memwal_compact") {
          vector<::hyleon::metadata::VisibleVersionRow> history;
          store.ListVisibleVersionHistory(task.table_id, history);
          if (!HasUncompactedMemWal(history) || CompactMemWalForGc(context, store, task)) {
            store.DeleteGcTask(task.task_id, owner_id);
          } else {
            fail_task();
          }
        } else if (task.kind == "memwal_sstable") {
          RemoveCompactedMemWalSstables(context, task.path, task.payload);
          store.DeleteGcTask(task.task_id, owner_id);
        } else {
          fail_task();
        }
      } catch (...) {
        HyleonRunIgnoringExceptions([&] { fail_task(); });
      }
      if (task_failed) {
        break;
      }
    }
  } catch (...) {
    return;
  }
}
}  // namespace duckdb::hyleon::storage::lance
