#include "../catalog/catalog_helpers.hpp"
#include "../catalog/catalog_state.hpp"
#include "hyleon/auth/access_control.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/ffi/exception_runner.hpp"
#include "hyleon/storage/index/index_incremental.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
#include "transaction_manager.hpp"

#include "hyleon/common/json/json_support.hpp"
#include "hyleon/storage/transaction/pending_transaction_entries.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <string>
#include <utility>
#include <vector>
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"

using namespace hyleon::storage;
using namespace ::hyleon::metadata;
using namespace ::duckdb;

namespace hyleon::storage {

LanceTransactionManager::LanceTransactionManager(AttachedDatabase& db)
    : DuckTransactionManager(db) {}

void LanceTransactionManager::RegisterPendingAppend(Transaction& transaction_p,
                                                    LancePendingAppend pending) {
  const auto txid = TransactionId(transaction_p);
  lock_guard<mutex> const guard(pending_lock);
  pending_appends[txid].push_back(std::move(pending));
}

int64_t LanceTransactionManager::EnsureSnapshot(ClientContext& context, transaction_t txid,
                                                ::hyleon::metadata::MetadataStore& store) {
  auto state = EnsureState(txid, store);
  state->context = &context;
  lock_guard<mutex> const guard(state->lock);
  return EnsureReadSnapshotLocked(*state, context, store);
}

void LanceTransactionManager::RefreshAutoCommitSnapshot(ClientContext& context, transaction_t txid,
                                                        ::hyleon::metadata::MetadataStore& store) {
  auto state = EnsureState(txid, store);
  state->context = &context;
  lock_guard<mutex> const guard(state->lock);
  if (state->time_travel) {
    return;
  }
  state->snapshot_tsn = store.CurrentCommitTsn();
  state->snapshot_started = true;
  ClearReadCaches(*state);
}

int64_t LanceTransactionManager::ResolveTableVersion(transaction_t txid, int64_t table_id,
                                                     ::hyleon::metadata::MetadataStore& store) {
  auto state = EnsureState(txid, store);
  lock_guard<mutex> const guard(state->lock);
  return ResolveTableVersionLocked(*state, table_id);
}

string LanceTransactionManager::MetadataTxid(transaction_t txid,
                                             ::hyleon::metadata::MetadataStore& store) {
  auto state = EnsureState(txid, store);
  lock_guard<mutex> const guard(state->lock);
  return state->md_txid;
}

bool LanceTransactionManager::HasOwnWrites(transaction_t txid) {
  auto state = FindState(txid);
  if (state == nullptr) {
    return false;
  }
  lock_guard<mutex> const guard(state->lock);
  return state->metadata_started || !state->tables.empty();
}

void LanceTransactionManager::AppendSnapshotOptions(transaction_t txid, int64_t table_id,
                                                    ::hyleon::metadata::MetadataStore& store,
                                                    vector<string>& out_keys,
                                                    vector<string>& out_values) {
  auto state = EnsureState(txid, store);
  lock_guard<mutex> const guard(state->lock);
  const int64_t version = ResolveTableVersionLocked(*state, table_id);
  if (version > 0) {
    out_keys.push_back(hyleon::storage::kLanceInternalDatasetVersionOption);
    out_values.push_back(to_string(version));
  }
  auto cached = state->visible_memwal.find(table_id);
  if (cached == state->visible_memwal.end()) {
    vector<string> visible;
    store.VisibleMemWalTransactions(table_id, state->snapshot_tsn, visible);
    cached = state->visible_memwal.emplace(table_id, std::move(visible)).first;
  }
  out_keys.push_back(hyleon::storage::kLanceInternalMemwalVisibleOption);
  out_values.push_back(::hyleon::common::JsonQuotedArray(cached->second));
  string ranges;
  auto cached_ranges = state->visible_memwal_ranges.find(table_id);
  if (cached_ranges == state->visible_memwal_ranges.end()) {
    vector<string> committed_ranges;
    store.VisibleMemWalRanges(table_id, state->snapshot_tsn, committed_ranges);
    cached_ranges =
        state->visible_memwal_ranges.emplace(table_id, std::move(committed_ranges)).first;
  }
  for (const auto& entry : cached_ranges->second) {
    if (entry.empty()) {
      continue;
    }
    if (!ranges.empty()) {
      ranges += "~";
    }
    ranges += entry;
  }
  auto own_table = state->tables.find(table_id);
  if (own_table != state->tables.end() && !own_table->second.memwal_ranges.empty()) {
    if (!ranges.empty()) {
      ranges += "~";
    }
    ranges += own_table->second.memwal_ranges;
  }
  out_keys.push_back(hyleon::storage::kLanceInternalMemwalVisibleRangesOption);
  out_values.push_back(std::move(ranges));
  if (state->metadata_started && !state->md_txid.empty()) {
    out_keys.push_back(hyleon::storage::kLanceInternalMemwalOwnTxidOption);
    out_values.push_back(state->md_txid);
  }
}

void LanceTransactionManager::PublishExplicitAppend(ClientContext& context,
                                                    Transaction& transaction_p,
                                                    LancePendingAppend pending) {
  RequireWritableSnapshot(context);
  const auto txid = TransactionId(transaction_p);
  auto write = BeginWriteState(context, txid, *pending.store);
  auto& state = write.state;
  const bool memwal = pending.transaction != nullptr &&
                      lance_transaction_is_mem_wal_pending(pending.transaction) != 0;
  const string write_mode = memwal ? pending.write_mode : "base_write";
  auto found = state->tables.find(pending.table_id);
  if (found == state->tables.end()) {
    int64_t base_version = 0;
    if (!pending.store->VisibleDatasetVersion(pending.table_id, state->snapshot_tsn,
                                              base_version)) {
      base_version = 0;
    }
    const auto participant =
        NewParticipant(pending.table_id, base_version,
                       ParticipantPath(pending.path, pending.metadata_path), memwal, write_mode);
    try {
      MetadataPrepareTableWrite(*pending.store, state->md_txid, state->snapshot_tsn, participant);
    } catch (...) {
      ReleaseLanceTransaction(pending.transaction);
      throw;
    }
    MarkMetadataStarted(*state);
    found = state->tables.emplace(pending.table_id, NewTableWriteState(participant, pending.path))
                .first;
  } else if (!found->second.metadata_prepared) {
    UpgradeWriteMode(found->second.write_mode, write_mode);
    const auto participant =
        PendingParticipant(pending.table_id, found->second.base_version, found->second.version,
                           ParticipantPath(found->second.path, found->second.metadata_path),
                           found->second.memwal || memwal, found->second.write_mode);
    try {
      MetadataPrepareTableWrite(*pending.store, state->md_txid, state->snapshot_tsn, participant);
    } catch (...) {
      ReleaseLanceTransaction(pending.transaction);
      throw;
    }
    MarkMetadataStarted(*state);
    found->second.metadata_prepared = true;
  } else {
    const string previous_mode = found->second.write_mode;
    UpgradeWriteMode(found->second.write_mode, write_mode);
    if (found->second.write_mode != previous_mode) {
      try {
        MetadataSetWriteMode(*pending.store, state->md_txid, pending.table_id,
                             found->second.write_mode);
      } catch (...) {
        ReleaseLanceTransaction(pending.transaction);
        throw;
      }
    }
  }
  if (memwal) {
    found->second.memwal = true;
  }
  StoreMemWalStorageOptions(pending.option_keys, pending.option_values, found->second.option_keys,
                            found->second.option_values);
  if (memwal) {
    string ranges;
    if (CommitLanceTransaction(context, pending.path, pending.option_keys, pending.option_values,
                               pending.transaction, state->md_txid, &ranges) != 0) {
      ThrowMemWalCommitError(pending.path);
    }
    AppendArtifactRow(found->second.memwal_ranges, ranges);
    pending.store->UpdateParticipantMemWalArtifacts(state->md_txid, pending.table_id,
                                                    found->second.memwal_ranges);
    found->second.physical_version =
        std::max(found->second.physical_version,
                 LanceDatasetLatestVersionRaw(found->second.path, found->second.option_keys,
                                              found->second.option_values));
  } else {
    const int64_t read_version = lance_transaction_read_version(pending.transaction);
    if (CommitLanceTransaction(context, pending.path, pending.option_keys, pending.option_values,
                               pending.transaction, "") != 0) {
      throw TransactionException("Failed to publish Lance dataset version for '" + pending.path +
                                 "'" + hyleon::storage::LanceFormatErrorSuffix());
    }
    const int64_t new_version = read_version + 1;
    if (new_version <= found->second.version) {
      throw TransactionException("Lance dataset version did not advance for '" + pending.path +
                                 "'" + hyleon::storage::LanceFormatErrorSuffix());
    }
    pending.store->UpdateTableWriteVersion(state->md_txid, pending.table_id, new_version);
    found->second.version = new_version;
    found->second.physical_version = std::max(found->second.physical_version, new_version);
  }
  LanceInvalidateDatasetCache(context, pending.cache_key);
}

ErrorData LanceTransactionManager::CommitTransaction(ClientContext& context,
                                                     Transaction& transaction_p) {
  const auto txid = TransactionId(transaction_p);
  auto appends = TakePendingAppends(txid);
  auto state = FindState(txid);
  bool all_tracked = true;
  ::hyleon::metadata::MetadataStore* store = state ? state->store : nullptr;
  for (const auto& pending : appends) {
    if (pending.table_id <= 0 || pending.store == nullptr) {
      all_tracked = false;
      break;
    }
    if (store == nullptr) {
      store = pending.store;
    }
  }
  if (!all_tracked) {
    if (state != nullptr) {
      HyleonRunIgnoringExceptions([&] { AbortStateMetadata(*state); });
      ReleaseState(txid);
    }
    return CommitUntracked(context, transaction_p, txid, appends);
  }
  if (appends.empty() && (state == nullptr || !state->metadata_started)) {
    auto result = DuckTransactionManager::CommitTransaction(context, transaction_p);
    ReleaseState(txid);
    return result;
  }
  if (store == nullptr) {
    auto result = DuckTransactionManager::CommitTransaction(context, transaction_p);
    ReleaseState(txid);
    return result;
  }
  if (!appends.empty() || (state != nullptr && state->metadata_started)) {
    RequireWritableSnapshot(context);
    if (state != nullptr && state->time_travel) {
      throw InvalidInputException("time travel snapshots are read-only");
    }
  }
  vector<string> cache_keys;
  cache_keys.reserve(appends.size());
  ErrorData failure;
  const bool implicit_transaction_commit =
      context.transaction.IsAutoCommit() && !appends.empty() &&
      (state == nullptr || state->ddl_operations.empty()) &&
      std::ranges::all_of(appends, [](const LancePendingAppend& pending) {
        return pending.transaction != nullptr &&
               lance_transaction_is_mem_wal_pending(pending.transaction) != 0;
      });
  try {
    {
      auto write = BeginWriteState(context, txid, *store);
      state = write.state;
      for (auto& pending : appends) {
        const bool memwal = pending.transaction != nullptr &&
                            lance_transaction_is_mem_wal_pending(pending.transaction) != 0;
        const string write_mode = memwal ? pending.write_mode : "base_write";
        auto found = state->tables.find(pending.table_id);
        if (found == state->tables.end()) {
          int64_t base_version = 0;
          if (!store->VisibleDatasetVersion(pending.table_id, state->snapshot_tsn, base_version)) {
            base_version = 0;
          }
          const auto participant = NewParticipant(
              pending.table_id, base_version, ParticipantPath(pending.path, pending.metadata_path),
              memwal, write_mode);
          if (!implicit_transaction_commit) {
            MetadataPrepareTableWrite(*store, state->md_txid, state->snapshot_tsn, participant);
            MarkMetadataStarted(*state);
          }
          found =
              state->tables.emplace(pending.table_id, NewTableWriteState(participant, pending.path))
                  .first;
        } else if (!found->second.metadata_prepared) {
          UpgradeWriteMode(found->second.write_mode, write_mode);
          const auto participant = PendingParticipant(
              pending.table_id, found->second.base_version, found->second.version,
              ParticipantPath(found->second.path, found->second.metadata_path),
              found->second.memwal || memwal, found->second.write_mode);
          if (!implicit_transaction_commit) {
            MetadataPrepareTableWrite(*store, state->md_txid, state->snapshot_tsn, participant);
            MarkMetadataStarted(*state);
          }
          found->second.metadata_prepared = true;
        } else {
          const string previous_mode = found->second.write_mode;
          UpgradeWriteMode(found->second.write_mode, write_mode);
          if (!implicit_transaction_commit && found->second.write_mode != previous_mode) {
            MetadataSetWriteMode(*store, state->md_txid, pending.table_id,
                                 found->second.write_mode);
          }
        }
        StoreMemWalStorageOptions(pending.option_keys, pending.option_values,
                                  found->second.option_keys, found->second.option_values);
        if (memwal) {
          string ranges;
          if (CommitLanceTransaction(context, pending.path, pending.option_keys,
                                     pending.option_values, pending.transaction, state->md_txid,
                                     &ranges) != 0) {
            ThrowMemWalCommitError(pending.path);
          }
          AppendArtifactRow(found->second.memwal_ranges, ranges);
          found->second.physical_version =
              std::max(found->second.physical_version,
                       LanceDatasetLatestVersionRaw(found->second.path, found->second.option_keys,
                                                    found->second.option_values));
        } else {
          const int64_t read_version = lance_transaction_read_version(pending.transaction);
          if (CommitLanceTransaction(context, pending.path, pending.option_keys,
                                     pending.option_values, pending.transaction, "") != 0) {
            throw TransactionException("Failed to publish Lance dataset version for '" +
                                       pending.path + "'" +
                                       hyleon::storage::LanceFormatErrorSuffix());
          }
          const int64_t new_version = read_version + 1;
          if (new_version <= found->second.version) {
            throw TransactionException("Lance dataset version did not advance for '" +
                                       pending.path + "'" +
                                       hyleon::storage::LanceFormatErrorSuffix());
          }
          store->UpdateTableWriteVersion(state->md_txid, pending.table_id, new_version);
          found->second.version = new_version;
          found->second.physical_version = std::max(found->second.physical_version, new_version);
        }
        cache_keys.push_back(pending.cache_key);
      }
      auto participants = BuildParticipants(*state);
      if (implicit_transaction_commit) {
        (void)store->CommitImplicitTransaction(state->md_txid, state->snapshot_tsn, participants,
                                               state->ddl_operations);
      } else {
        (void)store->CommitPreparedTransaction(state->md_txid, participants, state->ddl_operations);
      }
      state->metadata_started = false;
      for (auto& entry : state->tables) {
        if (entry.second.path.empty()) {
          continue;
        }
        if (entry.second.memwal && entry.second.version == entry.second.base_version &&
            entry.second.physical_version <= entry.second.version) {
          const auto indexes = store->ListIndexes(entry.first);
          if (indexes.empty()) {
            continue;
          }
        }
        try {
          ::hyleon::metadata::TableInfo row;
          if (!store->GetTableById(entry.first, row)) {
            continue;
          }
          auto handle = hyleon::storage::LanceOpenResolvedDataset(
              context, entry.second.path, entry.second.option_keys, entry.second.option_values);
          if (!handle) {
            continue;
          }
          LanceSyncTableIndexMetadataRow(context, row, handle.Handle());
        } catch (...) {
          continue;
        }
      }
    }
  } catch (const std::exception& ex) {
    const string message =
        "Failed to commit the cross-dataset transaction: " + std::string(ex.what());
    const auto* metadata_error = dynamic_cast<const ::hyleon::metadata::MetadataError*>(&ex);
    if (metadata_error != nullptr && hyleon::storage::LanceIsMetadataConflict(*metadata_error)) {
      failure = ErrorData(
          SerializationException("%s", hyleon::storage::LanceCrossDatasetConflictMessage()));
    } else if (message.find("non-null") != string::npos ||
               message.find("not-null") != string::npos) {
      failure = ErrorData(IOException(message));
    } else {
      failure = ErrorData(TransactionException(message));
    }
    ClearAllPendingCatalogEntries(txid);
    state = FindState(txid);
    if (state != nullptr) {
      CleanupStateMemWalSstables(*state, failure);
      HyleonRunIgnoringExceptions([&] { AbortStateMetadata(*state); });
    }
    ReleaseAllLanceTransactions(appends);
    for (const auto& key : cache_keys) {
      LanceInvalidateDatasetCache(context, key);
    }
    ReleaseState(txid);
    try {
      RollbackTransaction(transaction_p);
    } catch (std::exception& rollback_error) {
      failure.Merge(ErrorData(rollback_error));
    }
    return failure;
  }
  ApplyPendingCatalogDrops(context, txid);
  ApplyPendingCatalogAlters(context, txid);
  ApplyPendingCatalogRenames(context, txid);
  ApplyPendingSchemaDrops(context, txid);
  auto result = DuckTransactionManager::CommitTransaction(context, transaction_p);
  if (result.HasError()) {
    lance_commit_failure = CreateLanceCommittedFailure(appends);
  }
  for (const auto& key : cache_keys) {
    LanceInvalidateDatasetCache(context, key);
  }
  ReleaseState(txid);
  return result;
}

void LanceTransactionManager::RollbackTransaction(Transaction& transaction_p) {
  const auto txid = TransactionId(transaction_p);
  auto appends = TakePendingAppends(txid);
  auto failure = TakeLanceCommitFailure(appends);
  auto state = FindState(txid);
  if (state != nullptr) {
    CleanupStateMemWalSstables(*state, failure);
    try {
      AbortStateMetadata(*state);
    } catch (std::exception& ex) {
      failure.Merge(ErrorData(ex));
    }
  }
  try {
    DuckTransactionManager::RollbackTransaction(transaction_p);
  } catch (...) {
    ReleaseAllLanceTransactions(appends);
    ReleaseState(txid);
    throw;
  }
  ReleaseAllLanceTransactions(appends);
  ReleaseState(txid);
  if (failure.HasError()) {
    throw TransactionException("%s", failure.Message());
  }
}

int64_t LanceTransactionManager::RecordDdlCreateTable(
    ClientContext& context, duckdb::Catalog& catalog, ::hyleon::metadata::MetadataStore& store,
    int64_t schema_id, const string& name, const string& location, const string& path,
    const string& metadata_path, int64_t dataset_version) {
  RequireWritableSnapshot(context);
  const auto txid = TransactionId(context, catalog);
  auto write = BeginWriteState(context, txid, store);
  auto& state = write.state;
  const int64_t table_id = store.AllocateTableId();
  const auto participant = NewParticipant(
      table_id, dataset_version, ParticipantPath(path, metadata_path), false, "base_write");
  MetadataPrepareTableWrite(store, state->md_txid, state->snapshot_tsn, participant);
  MarkMetadataStarted(*state);
  AppendDdlOperation(*state, "CREATE_TABLE", [&](::hyleon::metadata::DdlOperation& operation) {
    operation.table_id = table_id;
    operation.schema_id = schema_id;
    operation.name = name;
    operation.location = location;
    operation.path = participant.path;
    operation.dataset_version = dataset_version;
    operation.owner_id = hyleon::auth::CurrentRoleId(context).value_or(0);
  });
  state->tables.emplace(table_id, NewTableWriteState(participant, path));
  return table_id;
}

void LanceTransactionManager::RecordDdlDropTable(ClientContext& context, duckdb::Catalog& catalog,
                                                 ::hyleon::metadata::MetadataStore& store,
                                                 int64_t table_id, int64_t schema_id,
                                                 const string& name) {
  auto write = BeginDdlOperation(context, catalog, store);
  AppendDdlOperation(*write.state, "DROP_TABLE", [&](::hyleon::metadata::DdlOperation& operation) {
    operation.table_id = table_id;
    operation.schema_id = schema_id;
    operation.name = name;
  });
}

int64_t LanceTransactionManager::BeginTableAlter(ClientContext& context, duckdb::Catalog& catalog,
                                                 ::hyleon::metadata::MetadataStore& store,
                                                 int64_t table_id, const string& path,
                                                 const string& metadata_path,
                                                 int64_t base_version) {
  RequireWritableSnapshot(context);
  const auto txid = TransactionId(context, catalog);
  auto write = BeginWriteState(context, txid, store);
  auto& state = write.state;
  auto found = state->tables.find(table_id);
  if (found != state->tables.end()) {
    if (found->second.metadata_path.empty()) {
      found->second.metadata_path = metadata_path;
    }
    if (!found->second.metadata_prepared) {
      const auto participant =
          PendingParticipant(table_id, found->second.base_version, found->second.version,
                             ParticipantPath(found->second.path, found->second.metadata_path),
                             found->second.memwal, "base_write");
      MetadataPrepareTableWrite(store, state->md_txid, state->snapshot_tsn, participant);
      MarkMetadataStarted(*state);
      found->second.metadata_prepared = true;
      found->second.write_mode = "base_write";
    } else if (found->second.write_mode != "base_write") {
      MetadataSetWriteMode(store, state->md_txid, table_id, "base_write");
      found->second.write_mode = "base_write";
    }
    const hyleon::storage::LanceResolvedStorageOptions resolved(context, path);
    const vector<string>& raw_keys = resolved.Keys();
    const vector<string>& raw_values = resolved.Values();
    StoreMemWalStorageOptions(raw_keys, raw_values, found->second.option_keys,
                              found->second.option_values);
    return found->second.version;
  }
  if (base_version <= 0 &&
      !store.VisibleDatasetVersion(table_id, state->snapshot_tsn, base_version)) {
    base_version = 0;
  }
  const auto participant = NewParticipant(
      table_id, base_version, ParticipantPath(path, metadata_path), false, "base_write");
  MetadataPrepareTableWrite(store, state->md_txid, state->snapshot_tsn, participant);
  MarkMetadataStarted(*state);
  TableWriteState table = NewTableWriteState(participant, path);
  const hyleon::storage::LanceResolvedStorageOptions resolved(context, path);
  const vector<string>& raw_keys = resolved.Keys();
  const vector<string>& raw_values = resolved.Values();
  StoreMemWalStorageOptions(raw_keys, raw_values, table.option_keys, table.option_values);
  state->tables.emplace(table_id, std::move(table));
  return base_version;
}

void LanceTransactionManager::FinishTableAlter(ClientContext& context, duckdb::Catalog& catalog,
                                               int64_t table_id, int64_t new_version) {
  auto state = FindState(TransactionId(context, catalog));
  if (state == nullptr || state->store == nullptr) {
    return;
  }
  lock_guard<mutex> const guard(state->lock);
  auto found = state->tables.find(table_id);
  if (found == state->tables.end() || !found->second.metadata_prepared) {
    return;
  }
  if (new_version > found->second.version) {
    state->store->UpdateTableWriteVersion(state->md_txid, table_id, new_version);
    found->second.version = new_version;
    found->second.physical_version = std::max(found->second.physical_version, new_version);
  }
  found->second.memwal = !found->second.memwal_ranges.empty();
}

void LanceTransactionManager::MarkMaintenanceCompaction(ClientContext& context, transaction_t txid,
                                                        ::hyleon::metadata::MetadataStore& store,
                                                        int64_t table_id) {
  auto state = EnsureState(txid, store);
  state->context = &context;
  lock_guard<mutex> const guard(state->lock);
  auto found = state->tables.find(table_id);
  if (found == state->tables.end() || !found->second.metadata_prepared) {
    return;
  }
  found->second.maintenance_compaction = true;
  found->second.maintenance_cutoff_tsn = state->snapshot_tsn;
}

void LanceTransactionManager::RecordDdlRenameTable(ClientContext& context, duckdb::Catalog& catalog,
                                                   ::hyleon::metadata::MetadataStore& store,
                                                   int64_t table_id, int64_t schema_id,
                                                   const string& old_name, const string& new_name,
                                                   const string& path, const string& metadata_path,
                                                   int64_t base_version) {
  RequireWritableSnapshot(context);
  const auto txid = TransactionId(context, catalog);
  auto write = BeginWriteState(context, txid, store);
  auto& state = write.state;
  if (state->tables.find(table_id) == state->tables.end()) {
    if (base_version <= 0 &&
        !store.VisibleDatasetVersion(table_id, state->snapshot_tsn, base_version)) {
      base_version = 0;
    }
    const auto participant = NewParticipant(
        table_id, base_version, ParticipantPath(path, metadata_path), false, "base_write");
    MetadataPrepareTableWrite(store, state->md_txid, state->snapshot_tsn, participant);
    TableWriteState table = NewTableWriteState(participant, path);
    const hyleon::storage::LanceResolvedStorageOptions resolved(context, path);
    const vector<string>& raw_keys = resolved.Keys();
    const vector<string>& raw_values = resolved.Values();
    StoreMemWalStorageOptions(raw_keys, raw_values, table.option_keys, table.option_values);
    state->tables.emplace(table_id, std::move(table));
  } else {
    auto found = state->tables.find(table_id);
    if (found != state->tables.end() && found->second.metadata_path.empty()) {
      found->second.metadata_path = metadata_path;
    }
    store.EnsureTransaction(state->md_txid, state->snapshot_tsn);
  }
  MarkMetadataStarted(*state);
  AppendDdlOperation(*state, "RENAME_TABLE", [&](::hyleon::metadata::DdlOperation& operation) {
    operation.table_id = table_id;
    operation.schema_id = schema_id;
    operation.name = old_name;
    operation.new_name = new_name;
  });
}

int64_t LanceTransactionManager::RecordDdlCreateSchema(ClientContext& context,
                                                       duckdb::Catalog& catalog,
                                                       ::hyleon::metadata::MetadataStore& store,
                                                       int64_t catalog_id, const string& name,
                                                       const string& location) {
  auto write = BeginDdlOperation(context, catalog, store);
  const auto schema_id = store.AllocateSchemaId();
  AppendDdlOperation(*write.state, "CREATE_SCHEMA",
                     [&](::hyleon::metadata::DdlOperation& operation) {
                       operation.schema_id = schema_id;
                       operation.catalog_id = catalog_id;
                       operation.name = name;
                       operation.location = location;
                       operation.owner_id = hyleon::auth::CurrentRoleId(context).value_or(0);
                     });
  return schema_id;
}

void LanceTransactionManager::RecordDdlDropSchema(ClientContext& context, duckdb::Catalog& catalog,
                                                  ::hyleon::metadata::MetadataStore& store,
                                                  int64_t catalog_id, int64_t schema_id,
                                                  const string& name) {
  auto write = BeginDdlOperation(context, catalog, store);
  AppendDdlOperation(*write.state, "DROP_SCHEMA", [&](::hyleon::metadata::DdlOperation& operation) {
    operation.catalog_id = catalog_id;
    operation.schema_id = schema_id;
    operation.name = name;
  });
}

void LanceTransactionManager::RecordDdlCreateIndex(
    ClientContext& context, duckdb::Catalog& catalog, ::hyleon::metadata::MetadataStore& store,
    int64_t table_id, const string& name, const string& index_type, const string& columns_json,
    const string& params_json, const string& details_json, bool replace_existing) {
  auto write = BeginDdlOperation(context, catalog, store);
  AppendDdlOperation(*write.state, "CREATE_INDEX",
                     [&](::hyleon::metadata::DdlOperation& operation) {
                       operation.table_id = table_id;
                       operation.name = name;
                       operation.index_type = index_type;
                       operation.columns_json = columns_json;
                       operation.params_json = params_json;
                       operation.details_json = details_json;
                       operation.replace_existing = replace_existing;
                     });
  write.state->index_changed = true;
}

void LanceTransactionManager::RecordDdlDropIndex(ClientContext& context, duckdb::Catalog& catalog,
                                                 ::hyleon::metadata::MetadataStore& store,
                                                 int64_t table_id, int64_t index_id,
                                                 int64_t index_version) {
  auto write = BeginDdlOperation(context, catalog, store);
  AppendDdlOperation(*write.state, "DROP_INDEX", [&](::hyleon::metadata::DdlOperation& operation) {
    operation.table_id = table_id;
    operation.index_id = index_id;
    operation.index_version = index_version;
  });
  write.state->index_changed = true;
}

void LanceTransactionManager::MarkIndexMetadataChanged(ClientContext& context,
                                                       duckdb::Catalog& catalog) {
  auto state = FindState(TransactionId(context, catalog));
  if (state == nullptr) {
    return;
  }
  lock_guard<mutex> const guard(state->lock);
  state->index_changed = true;
}

void RegisterLancePendingAppend(ClientContext& context, duckdb::Catalog& catalog,
                                string dataset_uri, vector<string> option_keys,
                                vector<string> option_values, string cache_key,
                                void* lance_transaction, int64_t table_id,
                                ::hyleon::metadata::MetadataStore* store, const string& write_mode,
                                const string& metadata_path) {
  auto& txn = Transaction::Get(context, catalog);
  auto* tm = TryLanceManager(txn);
  if (tm == nullptr) {
    ReleaseLanceTransaction(lance_transaction);
    throw duckdb::InternalException("RegisterLancePendingAppend requires LanceTransactionManager");
  }
  tm->RegisterPendingAppend(
      txn, MakeLancePendingAppend(std::move(dataset_uri), std::move(option_keys),
                                  std::move(option_values), std::move(cache_key), lance_transaction,
                                  table_id, store, write_mode, metadata_path));
}

unique_ptr<TransactionManager> LanceStorageTransactionManager(
    [[maybe_unused]] duckdb::optional_ptr<StorageExtensionInfo> info, AttachedDatabase& db,
    [[maybe_unused]] duckdb::Catalog& catalog) {
  return make_uniq<LanceTransactionManager>(db);
}

LanceTransactionManager* TryLanceManager(Transaction& transaction) {
  return TryTransactionManager<LanceTransactionManager>(transaction);
}

LanceTransactionManager& RequireLanceManager(ClientContext& context, duckdb::Catalog& catalog,
                                             const char* requirement) {
  return RequireTransactionManager<LanceTransactionManager>(context, catalog, requirement);
}

}
