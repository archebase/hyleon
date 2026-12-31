#include "../catalog/catalog_helpers.hpp"
#include "../catalog/catalog_state.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/index/index_incremental.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
#include "transaction_manager.hpp"

#include "hyleon/storage/sql/session_state.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <utility>
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"

using namespace hyleon::storage;
using namespace ::hyleon::metadata;

using namespace ::duckdb;
namespace hyleon::storage {

LancePendingAppend MakeLancePendingAppend(string dataset_uri, duckdb::vector<string> option_keys,
                                          duckdb::vector<string> option_values, string cache_key,
                                          void* lance_transaction, int64_t table_id,
                                          ::hyleon::metadata::MetadataStore* store,
                                          const string& write_mode, const string& metadata_path) {
  LancePendingAppend pending;
  pending.path = std::move(dataset_uri);
  pending.option_keys = std::move(option_keys);
  pending.option_values = std::move(option_values);
  pending.cache_key = std::move(cache_key);
  pending.transaction = lance_transaction;
  pending.table_id = table_id;
  pending.store = store;
  pending.write_mode = write_mode;
  pending.metadata_path = metadata_path;
  return pending;
}

string NewHyleonId(const char* prefix) {
  static atomic<uint64_t> counter{0};
  static thread_local std::random_device random;
  const uint64_t noise = (static_cast<uint64_t>(random()) << 32U) ^ static_cast<uint64_t>(random());
  const auto now = std::chrono::high_resolution_clock::now().time_since_epoch().count();
  return string(prefix) + "-" + to_string(now) + "-" + to_string(noise) + "-" +
         to_string(counter.fetch_add(1));
}

string DescribeLanceCommitFailure(const string& path) {
  return "Failed to commit Lance append transaction for '" + path + "'" +
         hyleon::storage::LanceFormatErrorSuffix();
}

string DescribeLancePartialCommit(const duckdb::vector<LancePendingAppend>& appends,
                                  const LanceCommitProgress& progress) {
  string message =
      "This transaction commits one Lance dataset per commit and "
      "cannot roll back a commit that "
      "already went through.";
  if (progress.committed_count == 0) {
    message += " No dataset was committed.";
  } else {
    duckdb::vector<string> committed;
    committed.reserve(progress.committed_count);
    for (idx_t idx = 0; idx < progress.committed_count && idx < appends.size(); idx++) {
      committed.push_back(appends[idx].path);
    }
    message += " Committed: " + StringUtil::Join(committed, ", ") + ".";
  }
  duckdb::vector<string> not_committed;
  for (idx_t idx = progress.failed_index.GetIndex(); idx < appends.size(); idx++) {
    not_committed.push_back(appends[idx].path);
  }
  return message + " Not committed: " + StringUtil::Join(not_committed, ", ") + ".";
}

void* TakeLanceTransaction(void*& transaction) {
  auto* taken = transaction;
  transaction = nullptr;
  return taken;
}

void ReleaseLanceTransaction(void*& transaction) {
  lance_free_transaction(TakeLanceTransaction(transaction));
}

int32_t CommitLanceTransaction(ClientContext& context, LancePendingAppend& pending) {
  auto* transaction = TakeLanceTransaction(pending.transaction);
  if (transaction == nullptr) {
    return 0;
  }
  hyleon::storage::LanceStorageOptionPointers option_pointers(pending.option_keys,
                                                              pending.option_values);
  return lance_commit_transaction_with_storage_options(
      pending.path.c_str(), option_pointers.Keys(), option_pointers.Values(),
      option_pointers.Count(), LanceGetSessionHandle(context), transaction);
}

int32_t CommitLanceTransaction(ClientContext& context, const string& path,
                               const duckdb::vector<string>& option_keys,
                               const duckdb::vector<string>& option_values, void*& transaction,
                               const string& txid, string* out_ranges) {
  auto* taken = TakeLanceTransaction(transaction);
  if (taken == nullptr) {
    return 0;
  }
  hyleon::storage::LanceStorageOptionPointers option_pointers(option_keys, option_values);
  if (!txid.empty()) {
    char* ranges = nullptr;
    const auto rc = lance_commit_transaction_with_storage_options_txid(
        path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count(),
        LanceGetSessionHandle(context), taken, txid.c_str(),
        out_ranges == nullptr ? nullptr : &ranges);
    if (ranges != nullptr) {
      if (out_ranges != nullptr && rc == 0) {
        *out_ranges = ranges;
        lance_free_string(ranges);
      } else {
        lance_free_string(ranges);
      }
    }
    return rc;
  }
  return lance_commit_transaction_with_storage_options(
      path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count(),
      LanceGetSessionHandle(context), taken);
}

[[noreturn]] void ThrowMemWalCommitError(const string& path) {
  const string detail = hyleon::storage::LanceFormatErrorSuffix();
  if (detail.find("non-null") != string::npos || detail.find("not-null") != string::npos ||
      detail.find("Invalid argument") != string::npos) {
    throw IOException("Failed to publish MemWAL transaction for '" + path + "'" + detail);
  }
  throw TransactionException("Failed to publish MemWAL transaction for '" + path + "'" + detail);
}

void AppendArtifactRow(string& target, const string& row) {
  if (row.empty()) {
    return;
  }
  if (!target.empty()) {
    target += "~";
  }
  target += row;
}

const string& ParticipantPath(const string& path, const string& metadata_path) {
  return metadata_path.empty() ? path : metadata_path;
}

::hyleon::metadata::TransactionParticipant NewParticipant(int64_t table_id, int64_t base_version,
                                                          const string& path, bool memwal,
                                                          const string& write_mode) {
  ::hyleon::metadata::TransactionParticipant participant;
  participant.table_id = table_id;
  participant.base_version = base_version;
  participant.new_version = base_version;
  participant.path = path;
  participant.memwal = memwal;
  participant.write_mode = write_mode;
  return participant;
}

::hyleon::metadata::TransactionParticipant PendingParticipant(int64_t table_id,
                                                              int64_t base_version, int64_t version,
                                                              const string& path, bool memwal,
                                                              const string& write_mode) {
  ::hyleon::metadata::TransactionParticipant participant =
      NewParticipant(table_id, base_version, path, memwal, write_mode);
  participant.new_version = version;
  return participant;
}

void RemoveLanceMemWalSstablesRaw(const string& path, const duckdb::vector<string>& option_keys,
                                  const duckdb::vector<string>& option_values,
                                  const string& artifacts) {
  if (artifacts.empty()) {
    return;
  }
  hyleon::storage::LanceStorageOptionPointers option_pointers(option_keys, option_values);
  const auto rc =
      lance_mem_wal_remove_sstables(path.c_str(), option_pointers.Keys(), option_pointers.Values(),
                                    option_pointers.Count(), nullptr, artifacts.c_str());
  if (rc < 0) {
    throw IOException("Failed to clean up MemWAL sstable generations for '" + path + "'" +
                      hyleon::storage::LanceFormatErrorSuffix());
  }
}

void RemoveLanceMemWalSstables(ClientContext& context, const string& path,
                               const string& artifacts) {
  if (artifacts.empty()) {
    return;
  }
  const hyleon::storage::LanceResolvedStorageOptions resolved(context, path);
  const string& open_path = resolved.OpenPath();
  const duckdb::vector<string>& option_keys = resolved.Keys();
  const duckdb::vector<string>& option_values = resolved.Values();
  RemoveLanceMemWalSstablesRaw(open_path, option_keys, option_values, artifacts);
}

void StoreMemWalStorageOptions(const duckdb::vector<string>& keys,
                               const duckdb::vector<string>& values,
                               duckdb::vector<string>& out_keys,
                               duckdb::vector<string>& out_values) {
  if (!out_keys.empty() || keys.size() != values.size()) {
    return;
  }
  for (idx_t index = 0; index < keys.size(); index++) {
    if (keys[index].starts_with("__hyleon_")) {
      continue;
    }
    out_keys.push_back(keys[index]);
    out_values.push_back(values[index]);
  }
}

void RestoreLanceDatasetVersion(const string& path, const duckdb::vector<string>& option_keys,
                                const duckdb::vector<string>& option_values,
                                int64_t target_version) {
  if (path.empty() || target_version <= 0) {
    return;
  }
  hyleon::storage::LanceStorageOptionPointers option_pointers(option_keys, option_values);
  if (lance_dataset_restore_version(path.c_str(), option_pointers.Keys(), option_pointers.Values(),
                                    option_pointers.Count(), nullptr,
                                    static_cast<uint64_t>(target_version)) < 0) {
    throw IOException("Failed to roll back the Lance dataset version for '" + path + "'" +
                      hyleon::storage::LanceFormatErrorSuffix());
  }
}

int64_t LanceDatasetLatestVersionRaw(const string& path, const duckdb::vector<string>& option_keys,
                                     const duckdb::vector<string>& option_values) {
  hyleon::storage::LanceStorageOptionPointers option_pointers(option_keys, option_values);
  return lance_dataset_latest_version_with_storage_options(
      path.c_str(), option_pointers.Keys(), option_pointers.Values(), option_pointers.Count());
}

int LanceTransactionManager::WriteModeRank(const string& mode) {
  if (mode == "append_only") {
    return 0;
  }
  if (mode == "modify_existing") {
    return 1;
  }
  return 2;
}

void LanceTransactionManager::UpgradeWriteMode(string& current, const string& incoming) {
  if (WriteModeRank(incoming) > WriteModeRank(current)) {
    current = incoming;
  }
}

LanceTransactionManager::TableWriteState LanceTransactionManager::NewTableWriteState(
    const ::hyleon::metadata::TransactionParticipant& participant, const string& path) {
  TableWriteState table;
  table.base_version = participant.base_version;
  table.version = participant.new_version;
  table.physical_version = participant.new_version;
  table.path = path;
  table.metadata_path = participant.path;
  table.memwal = participant.memwal;
  table.write_mode = participant.write_mode;
  table.metadata_prepared = true;
  return table;
}

void LanceTransactionManager::MetadataPrepareTableWrite(
    ::hyleon::metadata::MetadataStore& store, const string& txid, int64_t snapshot_tsn,
    const ::hyleon::metadata::TransactionParticipant& participant) {
  try {
    store.PrepareTableWrite(txid, snapshot_tsn, participant);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    if (hyleon::storage::LanceIsMetadataConflict(error)) {
      hyleon::storage::ThrowLanceCrossDatasetConflict();
    }
    throw;
  }
}

void LanceTransactionManager::MetadataSetWriteMode(::hyleon::metadata::MetadataStore& store,
                                                   const string& txid, int64_t table_id,
                                                   const string& write_mode) {
  try {
    store.SetParticipantWriteMode(txid, table_id, write_mode);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    if (hyleon::storage::LanceIsMetadataConflict(error)) {
      hyleon::storage::ThrowLanceCrossDatasetConflict();
    }
    throw;
  }
}

int64_t LanceTransactionManager::ResolveTableVersionLocked(
    LanceTransactionManager::PendingTransactionState& state, int64_t table_id) {
  auto found = state.tables.find(table_id);
  if (found != state.tables.end()) {
    return found->second.version;
  }
  int64_t version = 0;
  auto cached = state.visible_versions.find(table_id);
  if (cached != state.visible_versions.end()) {
    return cached->second;
  }
  if (state.store != nullptr &&
      state.store->VisibleDatasetVersion(table_id, state.snapshot_tsn, version)) {
    state.visible_versions.emplace(table_id, version);
    return version;
  }
  return 0;
}

void LanceTransactionManager::ClearReadCaches(
    LanceTransactionManager::PendingTransactionState& state) {
  state.visible_versions.clear();
  state.visible_memwal.clear();
  state.visible_memwal_ranges.clear();
}

int64_t LanceTransactionManager::EnsureReadSnapshotLocked(
    LanceTransactionManager::PendingTransactionState& state, ClientContext& context,
    ::hyleon::metadata::MetadataStore& store) {
  const auto override_tsn = ResolveSnapshotOverride(context, store);
  if (override_tsn.has_value()) {
    if (state.snapshot_started) {
      if (!state.time_travel || state.snapshot_tsn != *override_tsn) {
        throw InvalidInputException("snapshot options cannot change inside a transaction");
      }
      return state.snapshot_tsn;
    }
    state.time_travel = true;
    state.snapshot_tsn = *override_tsn;
    state.snapshot_started = true;
    ClearReadCaches(state);
    return state.snapshot_tsn;
  }
  if (state.snapshot_started) {
    return state.snapshot_tsn;
  }
  state.snapshot_tsn = store.CurrentCommitTsn();
  state.snapshot_started = true;
  ClearReadCaches(state);
  return state.snapshot_tsn;
}

int64_t LanceTransactionManager::EnsureWriteSnapshotLocked(
    LanceTransactionManager::PendingTransactionState& state,
    ::hyleon::metadata::MetadataStore& store) {
  if (state.time_travel) {
    throw InvalidInputException("time travel snapshots are read-only");
  }
  if (!state.snapshot_started) {
    state.snapshot_tsn = store.CurrentCommitTsn();
    state.snapshot_started = true;
    ClearReadCaches(state);
  }
  return state.snapshot_tsn;
}

void LanceTransactionManager::MarkMetadataStarted(
    LanceTransactionManager::PendingTransactionState& state) {
  state.metadata_started = true;
}

LanceTransactionManager::LockedWriteState LanceTransactionManager::BeginWriteState(
    ClientContext& context, duckdb::transaction_t txid, ::hyleon::metadata::MetadataStore& store) {
  auto state = EnsureState(txid, store);
  state->context = &context;
  unique_lock<std::mutex> guard(state->lock);
  (void)EnsureWriteSnapshotLocked(*state, store);
  return {std::move(state), std::move(guard)};
}

LanceTransactionManager::LockedWriteState LanceTransactionManager::BeginDdlOperation(
    ClientContext& context, duckdb::Catalog& catalog, ::hyleon::metadata::MetadataStore& store) {
  RequireWritableSnapshot(context);
  const auto txid = TransactionId(context, catalog);
  auto write = BeginWriteState(context, txid, store);
  store.EnsureTransaction(write.state->md_txid, write.state->snapshot_tsn);
  MarkMetadataStarted(*write.state);
  return write;
}

void LanceTransactionManager::AppendDdlOperation(
    LanceTransactionManager::PendingTransactionState& state, const char* action,
    const std::function<void(::hyleon::metadata::DdlOperation&)>& fill) {
  ::hyleon::metadata::DdlOperation operation;
  operation.action = action;
  fill(operation);
  state.ddl_operations.push_back(std::move(operation));
}

shared_ptr<LanceTransactionManager::PendingTransactionState> LanceTransactionManager::FindState(
    duckdb::transaction_t txid) {
  std::lock_guard<std::mutex> const guard(states_lock);
  auto found = states.find(txid);
  return found == states.end() ? nullptr : found->second;
}

shared_ptr<LanceTransactionManager::PendingTransactionState> LanceTransactionManager::EnsureState(
    duckdb::transaction_t txid, ::hyleon::metadata::MetadataStore& store) {
  shared_ptr<PendingTransactionState> state;
  {
    std::lock_guard<std::mutex> const guard(states_lock);
    auto& slot = states[txid];
    if (slot == nullptr) {
      slot = make_shared_ptr<PendingTransactionState>();
    }
    state = slot;
  }
  std::lock_guard<std::mutex> const guard(state->lock);
  if (state->md_txid.empty()) {
    auto md_txid = NewHyleonId("tx");
    state->store = &store;
    state->md_txid = std::move(md_txid);
  } else if (state->store == nullptr) {
    state->store = &store;
  }
  return state;
}

duckdb::vector<::hyleon::metadata::TransactionParticipant>
LanceTransactionManager::BuildParticipants(
    LanceTransactionManager::PendingTransactionState& state) {
  duckdb::vector<::hyleon::metadata::TransactionParticipant> participants;
  participants.reserve(state.tables.size());
  for (const auto& entry : state.tables) {
    if (!entry.second.metadata_prepared) {
      continue;
    }
    ::hyleon::metadata::TransactionParticipant participant =
        PendingParticipant(entry.first, entry.second.base_version, entry.second.version,
                           ParticipantPath(entry.second.path, entry.second.metadata_path),
                           entry.second.memwal, entry.second.write_mode);
    participant.memwal_ranges = entry.second.memwal_ranges;
    participant.maintenance_compaction = entry.second.maintenance_compaction;
    participant.maintenance_cutoff_tsn = entry.second.maintenance_cutoff_tsn;
    participants.push_back(std::move(participant));
  }
  sort(participants.begin(), participants.end(),
       [](const auto& left, const auto& right) { return left.table_id < right.table_id; });
  return participants;
}

void LanceTransactionManager::AbortStateMetadata(
    LanceTransactionManager::PendingTransactionState& state) {
  if (!state.metadata_started || state.store == nullptr || state.md_txid.empty()) {
    return;
  }
  state.store->AbortPreparedTransaction(state.md_txid);
  state.metadata_started = false;
}

void LanceTransactionManager::ReleaseState(duckdb::transaction_t txid) {
  ClearAllPendingCatalogEntries(txid);
  shared_ptr<PendingTransactionState> state;
  {
    std::lock_guard<std::mutex> const guard(states_lock);
    auto found = states.find(txid);
    if (found != states.end()) {
      state = std::move(found->second);
      states.erase(found);
    }
  }
}

void LanceTransactionManager::CleanupStateMemWalSstables(
    LanceTransactionManager::PendingTransactionState& state, ErrorData& failure) {
  for (auto& entry : state.tables) {
    try {
      if (!entry.second.memwal_ranges.empty()) {
        RemoveLanceMemWalSstablesRaw(entry.second.path, entry.second.option_keys,
                                     entry.second.option_values, entry.second.memwal_ranges);
      }
      const int64_t expected_latest = std::max(entry.second.version, entry.second.physical_version);
      int64_t restore_version = entry.second.base_version;
      if (state.store != nullptr) {
        int64_t visible_version = 0;
        if (state.store->VisibleDatasetVersion(entry.first, state.store->CurrentCommitTsn(),
                                               visible_version) &&
            visible_version > restore_version) {
          restore_version = visible_version;
        }
      }
      if (restore_version > 0 && restore_version < expected_latest && !entry.second.path.empty() &&
          LanceDatasetLatestVersionRaw(entry.second.path, entry.second.option_keys,
                                       entry.second.option_values) == expected_latest) {
        RestoreLanceDatasetVersion(entry.second.path, entry.second.option_keys,
                                   entry.second.option_values, restore_version);
      }
      if (state.context != nullptr && !entry.second.path.empty()) {
        LanceInvalidateDatasetCacheForPath(*state.context, entry.second.path);
      }
    } catch (std::exception& ex) {
      failure.Merge(ErrorData(ex));
    }
  }
}

ErrorData LanceTransactionManager::CommitUntracked(ClientContext& context,
                                                   Transaction& transaction_p,
                                                   duckdb::transaction_t txid,
                                                   duckdb::vector<LancePendingAppend>& appends) {
  auto progress = CommitLanceAppends(context, appends);
  if (progress.Failed()) {
    lance_commit_failure = LanceCommitFailure(appends, progress);
    try {
      RollbackTransaction(transaction_p);
    } catch (std::exception& ex) {
      lance_commit_failure.Merge(ErrorData(ex));
    }
    InvalidateLanceCaches(context, appends);
    ReleaseState(txid);
    return lance_commit_failure;
  }
  auto result = DuckTransactionManager::CommitTransaction(context, transaction_p);
  if (result.HasError()) {
    lance_commit_failure = CreateLanceCommittedFailure(appends);
  }
  InvalidateLanceCaches(context, appends);
  ReleaseState(txid);
  return result;
}

LanceCommitProgress LanceTransactionManager::CommitLanceAppends(
    ClientContext& context, duckdb::vector<LancePendingAppend>& appends) {
  LanceCommitProgress progress;
  while (progress.committed_count < appends.size()) {
    auto& pending = appends[progress.committed_count];
    if (CommitLanceTransaction(context, pending) != 0) {
      progress.failed_index = progress.committed_count;
      break;
    }
    LanceSyncIndexMetadataAfterCommit(context, pending.path, pending.option_keys,
                                      pending.option_values);
    progress.committed_count++;
  }
  if (progress.Failed()) {
    ReleaseUncommittedLanceTransactions(appends, progress.failed_index.GetIndex());
  }
  return progress;
}

ErrorData LanceTransactionManager::LanceCommitFailure(
    const duckdb::vector<LancePendingAppend>& appends, const LanceCommitProgress& progress) {
  return {TransactionException(StringUtil::Format(
      "%s %s", DescribeLanceCommitFailure(appends[progress.failed_index.GetIndex()].path),
      DescribeLancePartialCommit(appends, progress)))};
}

ErrorData LanceTransactionManager::TakeLanceCommitFailure(
    const duckdb::vector<LancePendingAppend>& appends) {
  auto failure = std::move(lance_commit_failure);
  lance_commit_failure = ErrorData();
  if (!failure.HasError()) {
    return failure;
  }
  duckdb::vector<string> committed;
  duckdb::vector<string> not_committed;
  for (const auto& pending : appends) {
    (pending.transaction == nullptr ? committed : not_committed).push_back(pending.path);
  }
  if (committed.empty()) {
    return failure;
  }
  failure.Merge(ErrorData(
      TransactionException("Rolled back without reverting the Lance commit that already went "
                           "through. Committed: " +
                           StringUtil::Join(committed, ", ") +
                           ". Not committed: " + StringUtil::Join(not_committed, ", ") + ".")));
  return failure;
}

ErrorData LanceTransactionManager::CreateLanceCommittedFailure(
    const duckdb::vector<LancePendingAppend>& appends) {
  if (appends.empty()) {
    return {};
  }
  duckdb::vector<string> paths;
  paths.reserve(appends.size());
  for (const auto& pending : appends) {
    paths.push_back(pending.path);
  }
  return {
      TransactionException("The Lance commit went through, but the "
                           "surrounding database transaction did not. "
                           "Committed: " +
                           StringUtil::Join(paths, ", ") + ".")};
}

duckdb::vector<LancePendingAppend> LanceTransactionManager::TakePendingAppends(
    duckdb::transaction_t txid) {
  std::lock_guard<std::mutex> const guard(pending_lock);
  auto it = pending_appends.find(txid);
  if (it == pending_appends.end()) {
    return {};
  }
  auto appends = std::move(it->second);
  pending_appends.erase(it);
  return appends;
}

void LanceTransactionManager::ReleaseUncommittedLanceTransactions(
    duckdb::vector<LancePendingAppend>& appends, idx_t failed_index) {
  for (idx_t idx = failed_index; idx < appends.size(); idx++) {
    ReleaseLanceTransaction(appends[idx].transaction);
  }
}

void LanceTransactionManager::ReleaseAllLanceTransactions(
    duckdb::vector<LancePendingAppend>& appends) {
  for (auto& pending : appends) {
    ReleaseLanceTransaction(pending.transaction);
  }
}

void LanceTransactionManager::InvalidateLanceCaches(
    ClientContext& context, const duckdb::vector<LancePendingAppend>& appends) {
  for (const auto& pending : appends) {
    LanceInvalidateDatasetCache(context, pending.cache_key);
  }
}

}  // namespace hyleon::storage
