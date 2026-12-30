#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/transaction/insert.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "hyleon/metadata/metadata_store.hpp"

namespace duckdb::hyleon::storage::lance::transaction {

struct LancePendingAppend {
  string path;
  string metadata_path;
  vector<string> option_keys;
  vector<string> option_values;
  string cache_key;
  void* transaction = nullptr;
  int64_t table_id = 0;
  ::hyleon::metadata::MetadataStore* store = nullptr;
  string write_mode = "base_write";
};

struct LanceCommitProgress {
  idx_t committed_count = 0;
  optional_idx failed_index;

  [[nodiscard]] bool Failed() const {
    return failed_index.IsValid();
  }
};

LancePendingAppend MakeLancePendingAppend(string dataset_uri, vector<string> option_keys,
                                          vector<string> option_values, string cache_key,
                                          void* lance_transaction, int64_t table_id,
                                          ::hyleon::metadata::MetadataStore* store,
                                          const string& write_mode, const string& metadata_path);
string NewHyleonId(const char* prefix);
string DescribeLanceCommitFailure(const string& path);
string DescribeLancePartialCommit(const vector<LancePendingAppend>& appends,
                                  const LanceCommitProgress& progress);
void* TakeLanceTransaction(void*& transaction);
void ReleaseLanceTransaction(void*& transaction);
int32_t CommitLanceTransaction(ClientContext& context, LancePendingAppend& pending);
int32_t CommitLanceTransaction(ClientContext& context, const string& path,
                               const vector<string>& option_keys,
                               const vector<string>& option_values, void*& transaction,
                               const string& txid, string* out_ranges = nullptr);
[[noreturn]] void ThrowMemWalCommitError(const string& path);
void AppendArtifactRow(string& target, const string& row);
const string& ParticipantPath(const string& path, const string& metadata_path);
::hyleon::metadata::TransactionParticipant NewParticipant(int64_t table_id, int64_t base_version,
                                                          const string& path, bool memwal,
                                                          const string& write_mode);
::hyleon::metadata::TransactionParticipant PendingParticipant(int64_t table_id,
                                                              int64_t base_version, int64_t version,
                                                              const string& path, bool memwal,
                                                              const string& write_mode);
void RemoveLanceMemWalSstablesRaw(const string& path, const vector<string>& option_keys,
                                  const vector<string>& option_values, const string& artifacts);
void RemoveLanceMemWalSstables(ClientContext& context, const string& path, const string& artifacts);
void StoreMemWalStorageOptions(const vector<string>& keys, const vector<string>& values,
                               vector<string>& out_keys, vector<string>& out_values);
void RestoreLanceDatasetVersion(const string& path, const vector<string>& option_keys,
                                const vector<string>& option_values, int64_t target_version);
int64_t LanceDatasetLatestVersionRaw(const string& path, const vector<string>& option_keys,
                                     const vector<string>& option_values);

template <class MANAGER>
MANAGER* TryTransactionManager(Transaction& transaction) {
  return dynamic_cast<MANAGER*>(&transaction.manager);
}

template <class MANAGER>
MANAGER* TryTransactionManager(ClientContext& context, Catalog& catalog) {
  return TryTransactionManager<MANAGER>(Transaction::Get(context, catalog));
}

template <class MANAGER>
MANAGER& RequireTransactionManager(Transaction& transaction, const char* requirement) {
  auto* manager = TryTransactionManager<MANAGER>(transaction);
  if (manager == nullptr) {
    throw NotImplementedException("%s requires LanceTransactionManager", requirement);
  }
  return *manager;
}

template <class MANAGER>
MANAGER& RequireTransactionManager(ClientContext& context, Catalog& catalog,
                                   const char* requirement) {
  return RequireTransactionManager<MANAGER>(Transaction::Get(context, catalog), requirement);
}

class LanceTransactionManager final : public DuckTransactionManager {
public:
  explicit LanceTransactionManager(AttachedDatabase& db);

  ~LanceTransactionManager() override = default;

  LanceTransactionManager(const LanceTransactionManager&) = delete;
  LanceTransactionManager& operator=(const LanceTransactionManager&) = delete;
  LanceTransactionManager(LanceTransactionManager&&) = delete;
  LanceTransactionManager& operator=(LanceTransactionManager&&) = delete;

  void RegisterPendingAppend(Transaction& transaction_p, LancePendingAppend pending);

  int64_t EnsureSnapshot(ClientContext& context, transaction_t txid,
                         ::hyleon::metadata::MetadataStore& store);

  void RefreshAutoCommitSnapshot(ClientContext& context, transaction_t txid,
                                 ::hyleon::metadata::MetadataStore& store);

  int64_t ResolveTableVersion(transaction_t txid, int64_t table_id,
                              ::hyleon::metadata::MetadataStore& store);

  bool HasOwnWrites(transaction_t txid);

  void AppendSnapshotOptions(transaction_t txid, int64_t table_id,
                             ::hyleon::metadata::MetadataStore& store, vector<string>& out_keys,
                             vector<string>& out_values);

  void PublishExplicitAppend(ClientContext& context, Transaction& transaction_p,
                             LancePendingAppend pending);

  ErrorData CommitTransaction(ClientContext& context, Transaction& transaction_p) override;

  void RollbackTransaction(Transaction& transaction_p) override;

  int64_t RecordDdlCreateTable(ClientContext& context, Catalog& catalog,
                               ::hyleon::metadata::MetadataStore& store, int64_t schema_id,
                               const string& name, const string& location, const string& path,
                               const string& metadata_path, int64_t dataset_version);

  void RecordDdlDropTable(ClientContext& context, Catalog& catalog,
                          ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                          int64_t schema_id, const string& name);

  int64_t BeginTableAlter(ClientContext& context, Catalog& catalog,
                          ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                          const string& path, const string& metadata_path, int64_t base_version);

  void FinishTableAlter(ClientContext& context, Catalog& catalog, int64_t table_id,
                        int64_t new_version);

  void MarkMaintenanceCompaction(ClientContext& context, transaction_t txid,
                                 ::hyleon::metadata::MetadataStore& store, int64_t table_id);

  void RecordDdlRenameTable(ClientContext& context, Catalog& catalog,
                            ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                            int64_t schema_id, const string& old_name, const string& new_name,
                            const string& path, const string& metadata_path, int64_t base_version);

  int64_t RecordDdlCreateSchema(ClientContext& context, Catalog& catalog,
                                ::hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                                const string& name, const string& location);

  void RecordDdlDropSchema(ClientContext& context, Catalog& catalog,
                           ::hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                           int64_t schema_id, const string& name);

  void RecordDdlCreateIndex(ClientContext& context, Catalog& catalog,
                            ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                            const string& name, const string& index_type,
                            const string& columns_json, const string& params_json,
                            const string& details_json, bool replace_existing);

  void RecordDdlDropIndex(ClientContext& context, Catalog& catalog,
                          ::hyleon::metadata::MetadataStore& store, int64_t table_id,
                          int64_t index_id, int64_t index_version);

  void MarkIndexMetadataChanged(ClientContext& context, Catalog& catalog);

private:
  struct TableWriteState {
    int64_t base_version = 0;
    int64_t version = 0;
    int64_t physical_version = 0;
    string path;
    string metadata_path;
    bool memwal = false;
    string write_mode = "base_write";
    bool metadata_prepared = false;
    string memwal_ranges;
    bool maintenance_compaction = false;
    int64_t maintenance_cutoff_tsn = 0;
    vector<string> option_keys;
    vector<string> option_values;
  };

  struct PendingTransactionState {
    mutex lock;
    int64_t snapshot_tsn = 0;
    bool snapshot_started = false;
    ::hyleon::metadata::MetadataStore* store = nullptr;
    string md_txid;
    atomic<bool> metadata_started{false};
    bool time_travel = false;
    bool index_changed = false;
    ClientContext* context = nullptr;
    unordered_map<int64_t, TableWriteState> tables;
    unordered_map<int64_t, vector<string>> visible_memwal;
    unordered_map<int64_t, vector<string>> visible_memwal_ranges;
    unordered_map<int64_t, int64_t> visible_versions;
    vector<::hyleon::metadata::DdlOperation> ddl_operations;
  };

  static int WriteModeRank(const string& mode);

  static void UpgradeWriteMode(string& current, const string& incoming);

  static TableWriteState NewTableWriteState(
      const ::hyleon::metadata::TransactionParticipant& participant, const string& path);

  static void MetadataPrepareTableWrite(
      ::hyleon::metadata::MetadataStore& store, const string& txid, int64_t snapshot_tsn,
      const ::hyleon::metadata::TransactionParticipant& participant);

  static void MetadataSetWriteMode(::hyleon::metadata::MetadataStore& store, const string& txid,
                                   int64_t table_id, const string& write_mode);

  static int64_t ResolveTableVersionLocked(PendingTransactionState& state, int64_t table_id);

  static void ClearReadCaches(PendingTransactionState& state);

  static int64_t EnsureReadSnapshotLocked(PendingTransactionState& state, ClientContext& context,
                                          ::hyleon::metadata::MetadataStore& store);

  static int64_t EnsureWriteSnapshotLocked(PendingTransactionState& state,
                                           ::hyleon::metadata::MetadataStore& store);

  static void MarkMetadataStarted(PendingTransactionState& state);

  struct LockedWriteState {
    shared_ptr<PendingTransactionState> state;
    unique_lock<mutex> guard;
  };

  LockedWriteState BeginWriteState(ClientContext& context, transaction_t txid,
                                   ::hyleon::metadata::MetadataStore& store);

  LockedWriteState BeginDdlOperation(ClientContext& context, Catalog& catalog,
                                     ::hyleon::metadata::MetadataStore& store);

  static void AppendDdlOperation(
      PendingTransactionState& state, const char* action,
      const std::function<void(::hyleon::metadata::DdlOperation&)>& fill);

  shared_ptr<PendingTransactionState> FindState(transaction_t txid);

  shared_ptr<PendingTransactionState> EnsureState(transaction_t txid,
                                                  ::hyleon::metadata::MetadataStore& store);

  static vector<::hyleon::metadata::TransactionParticipant> BuildParticipants(
      PendingTransactionState& state);

  static void AbortStateMetadata(PendingTransactionState& state);

  void ReleaseState(transaction_t txid);

  static void CleanupStateMemWalSstables(PendingTransactionState& state, ErrorData& failure);

  ErrorData CommitUntracked(ClientContext& context, Transaction& transaction_p, transaction_t txid,
                            vector<LancePendingAppend>& appends);

  static LanceCommitProgress CommitLanceAppends(ClientContext& context,
                                                vector<LancePendingAppend>& appends);

  static ErrorData LanceCommitFailure(const vector<LancePendingAppend>& appends,
                                      const LanceCommitProgress& progress);

  ErrorData TakeLanceCommitFailure(const vector<LancePendingAppend>& appends);

  static ErrorData CreateLanceCommittedFailure(const vector<LancePendingAppend>& appends);

  vector<LancePendingAppend> TakePendingAppends(transaction_t txid);

  static void ReleaseUncommittedLanceTransactions(vector<LancePendingAppend>& appends,
                                                  idx_t failed_index);

  static void ReleaseAllLanceTransactions(vector<LancePendingAppend>& appends);

  static void InvalidateLanceCaches(ClientContext& context,
                                    const vector<LancePendingAppend>& appends);

  mutex pending_lock;
  unordered_map<transaction_t, vector<LancePendingAppend>> pending_appends;
  mutex states_lock;
  unordered_map<transaction_t, shared_ptr<PendingTransactionState>> states;
  ErrorData lance_commit_failure;
};

unique_ptr<TransactionManager> LanceStorageTransactionManager(
    [[maybe_unused]] optional_ptr<StorageExtensionInfo> info, AttachedDatabase& db,
    [[maybe_unused]] Catalog& catalog);
LanceTransactionManager* TryLanceManager(Transaction& transaction);
LanceTransactionManager& RequireLanceManager(ClientContext& context, Catalog& catalog,
                                             const char* requirement);

}  // namespace duckdb::hyleon::storage::lance::transaction
