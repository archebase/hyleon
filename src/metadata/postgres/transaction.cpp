#include "transaction.hpp"
#include "../detail/metadata_postgres_store.hpp"
#include "failure.hpp"
#include "format.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "sql_transaction.hpp"

#include <libpq-fe.h>
#include <postgres_ext.h>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace ::hyleon::common;
using namespace ::hyleon::metadata;

namespace hyleon::metadata {

PostgresMetadataStore::PostgresMetadataStore(const MetadataConfig& config) : dsn_(config.dsn) {
  if (config.dsn.empty()) {
    throw MetadataError("metadata: the postgres backend needs a connection string");
  }
  const int64_t pool_size = std::clamp<int64_t>(config.pool_size, 1, 255);
  for (int64_t index = 0; index < pool_size; index++) {
    connections_.push_back(std::make_unique<ConnectionSlot>());
  }
  connections_.front()->handle = ConnectFirst(config.dsn);
}

PostgresMetadataStore::~PostgresMetadataStore() {
  for (auto& slot : connections_) {
    if (slot->handle != nullptr) {
      PQfinish(slot->handle);
      slot->handle = nullptr;
    }
  }
}

void PostgresMetadataStore::BeginSessionTransaction() {
  {
    std::lock_guard<std::mutex> const guard(pool_mutex_);
    if (session_transaction_) {
      throw MetadataError("metadata: a session transaction is already active");
    }
  }
  const auto lease = Acquire();
  Execute(TransactionBeginStatement());
  transaction_poisoned_ = false;
  transaction_written_ = false;
  {
    std::lock_guard<std::mutex> const guard(pool_mutex_);
    session_slot_ = lease.Slot();
    session_transaction_ = true;
  }
}

void PostgresMetadataStore::CommitSessionTransaction() {
  if (!session_transaction_) {
    return;
  }
  const auto lease = Acquire();
  CommitMetadataSessionTransaction(
      [this](std::string& failure) { return TryExecuteCommit(failure); },
      [this] { return CleanupTransaction(); }, [this] { FinishSessionTransaction(); },
      kPostgresTransactionName);
}

void PostgresMetadataStore::RollbackSessionTransaction() {
  if (!session_transaction_) {
    return;
  }
  const auto lease = Acquire();
  RollbackMetadataSessionTransaction([this] { return CleanupTransaction(); },
                                     [this] { FinishSessionTransaction(); });
}

bool PostgresMetadataStore::InSessionTransaction() const {
  return session_transaction_;
}

int64_t PostgresMetadataStore::NextCommitTsn() {
  (void)ExecuteWrite("ensure timestamp oracle", kTimestampOracleEnsure, {});
  (void)ExecuteWrite("increment timestamp oracle", kTimestampOracleIncrement, {});
  auto latest = Query(kTimestampOracleSelect, {});
  if (latest.Rows() == 0) {
    throw MetadataError("metadata: timestamp oracle row is missing");
  }
  const auto tsn = latest.Int64At(0, 0, "the allocated commit tsn");
  (void)ExecuteWrite("record commit timestamp", kTransactionInsertCommit,
                     MetadataParams{ParamNumber(tsn), ParamNumber(NowUnixSeconds())});
  return tsn;
}

void PostgresMetadataStore::PrepareTableWrite(const std::string& txid, int64_t snapshot_tsn,
                                              const TransactionParticipant& participant) {
  const auto lease = Acquire();
  RunMetadataTransaction(*this, [&]() {
    const auto now = NowIso8601();
    (void)ExecuteWrite("ensure transaction", kTransactionEnsureTx,
                       MetadataParams{ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
    if (participant.write_mode == "base_write") {
      MetadataWrites<PostgresMetadataStore>::AdmitBaseWrite(*this, participant.table_id, txid);
    }
    if (!participant.memwal) {
      MetadataWrites<PostgresMetadataStore>::InsertBaselineVisibility(
          *this, "insert baseline visibility", participant.table_id, participant.base_version,
          participant.path, txid);
    }
    MetadataWrites<PostgresMetadataStore>::InsertTransactionParticipant(*this, txid, participant);
    (void)ExecuteWrite("touch transaction", kTransactionTouch,
                       MetadataParams{ParamText(now), ParamText(txid)});
  });
}

void PostgresMetadataStore::SetParticipantWriteMode(const std::string& txid, int64_t table_id,
                                                    const std::string& write_mode) {
  const auto lease = Acquire();
  RunMetadataTransaction(*this, [&]() {
    const auto now = NowIso8601();
    if (write_mode == "base_write") {
      MetadataWrites<PostgresMetadataStore>::AdmitBaseWrite(*this, table_id, txid);
    }
    (void)ExecuteWrite(
        "set participant conflict mode", kTransactionUpdateParticipantWriteMode,
        MetadataParams{ParamText(write_mode), ParamText(txid), ParamNumber(table_id)});
    (void)ExecuteWrite("touch transaction", kTransactionTouch,
                       MetadataParams{ParamText(now), ParamText(txid)});
  });
}

void PostgresMetadataStore::LockTableForBaseWrite(int64_t table_id) {
  (void)Query(kTransactionLockTableForBase, {Number(table_id)});
}

void PostgresMetadataStore::LockCommitSequence() {
  (void)ExecuteWrite("ensure timestamp oracle", kTimestampOracleEnsure, {});
  auto locked = Query(kTimestampOracleLock, {});
  if (locked.Rows() == 0) {
    throw MetadataError("metadata: timestamp oracle row is missing");
  }
}

int64_t PostgresMetadataStore::AllocateTableId() {
  const auto lease = Acquire();
  auto rows = Query(kTransactionAllocateTableId, {});
  return rows.Rows() > 0 ? rows.Int64At(0, 0, "allocated table id") : 0;
}

int64_t PostgresMetadataStore::AllocateSchemaId() {
  const auto lease = Acquire();
  auto rows = Query(kTransactionAllocateSchemaId, {});
  return rows.Rows() > 0 ? rows.Int64At(0, 0, "allocated schema id") : 0;
}

void PostgresMetadataStore::ClaimGcTasks(const std::string& owner, int64_t limit,
                                         int64_t ttl_seconds, std::vector<GcTask>& out) {
  const auto lease = Acquire();
  RunMetadataTransaction(*this, [&]() {
    const auto now = NowUnixSeconds();
    auto rows = Query(kTransactionSelectClaimableGcTasksForUpdate, {Number(now), Number(limit)});
    std::vector<GcTask> claimed = ReadGcTaskRows(rows);
    for (auto& task : claimed) {
      task.claimed_by = owner;
      task.claim_expires_at_unix_seconds = now + ttl_seconds;
    }
    for (const auto& task : claimed) {
      (void)ExecuteWrite(
          "claim gc task", kTransactionClaimGcTask,
          MetadataParams{ParamText(owner), ParamNumber(task.claim_expires_at_unix_seconds),
                         ParamText(NowIso8601()), ParamNumber(task.task_id)});
    }
    out.insert(out.end(), claimed.begin(), claimed.end());
  });
}

PGconn* PostgresMetadataStore::Conn() {
  const auto broken = BrokenReason();
  if (!broken.empty()) {
    throw MetadataError(broken);
  }
  auto& active = Active();
  if (active.store != this || active.slot == nullptr || active.slot->handle == nullptr) {
    throw MetadataError("metadata: the postgres metadata connection was not acquired");
  }
  return active.slot->handle;
}

MetadataTransactionState PostgresMetadataStore::TransactionState() {
  switch (PQtransactionStatus(Conn())) {
    case PQTRANS_IDLE:
      return MetadataTransactionState::Idle;
    case PQTRANS_ACTIVE:
    case PQTRANS_INTRANS:
      return MetadataTransactionState::Active;
    case PQTRANS_INERROR:
      return MetadataTransactionState::Failed;
    case PQTRANS_UNKNOWN:
      return MetadataTransactionState::Unknown;
  }
  return MetadataTransactionState::Unknown;
}

std::string PostgresMetadataStore::PgErrorMessage() {
  const std::string text = PgErrorText(PQerrorMessage(Conn()));
  return text.empty() ? "the connection reports no error detail" : text;
}

std::string PostgresMetadataStore::PgSqlState(PGresult* result) {
  const char* const code = PQresultErrorField(result, PG_DIAG_SQLSTATE);
  return code == nullptr ? std::string() : std::string(code);
}

::hyleon::common::FailureReport PostgresMetadataStore::PgFailure(std::string_view sqlstate,
                                                                 const std::string& detail) {
  return TransactionFailure(kRollbackStatement, sqlstate, detail);
}

::hyleon::common::FailureReport PostgresMetadataStore::CleanupTransaction() {
  std::string broken = BrokenReason();
  auto report =
      CleanupTransactionFailure([this] { return RollbackTransaction(); }, kPostgresTransactionName,
                                "the driver gave no reason", broken);
  if (!broken.empty()) {
    SetBrokenReason(broken);
  }
  return report;
}

::hyleon::common::FailureReport PostgresMetadataStore::RollbackTransaction() {
  transaction_poisoned_ = false;
  transaction_written_ = false;
  const auto state = TransactionState();
  if (state == MetadataTransactionState::Idle) {
    return {};
  }
  ::hyleon::common::FailureReport failure;
  const std::string rollback(kRollbackStatement);
  PGresult* const result = PQexec(Conn(), rollback.c_str());
  if (result == nullptr) {
    failure = PgFailure("", PgErrorMessage());
  } else {
    if (PQresultStatus(result) != PGRES_COMMAND_OK) {
      const std::string detail = PgErrorText(PQresultErrorMessage(result));
      failure =
          PgFailure(PgSqlState(result),
                    detail.empty() ? "ROLLBACK returned an unexpected result status" : detail);
    }
    PQclear(result);
  }
  if (!MetadataTransactionNeedsRecovery(TransactionState())) {
    return failure;
  }
  PQreset(Conn());
  const bool restored = Conn() != nullptr && PQstatus(Conn()) == CONNECTION_OK &&
                        !MetadataTransactionNeedsRecovery(TransactionState());
  if (!restored) {
    ::hyleon::common::FailureReport rebuild;
    rebuild.message =
        "metadata: the postgres metadata connection cannot be restored after a "
        "failed transaction: " +
        PgErrorMessage();
    rebuild.sqlstate = std::string(TransactionFailureSqlstate(""));
    SetBrokenReason(rebuild.message);
    return MergeTransactionFailure(failure, kPostgresTransactionName, rebuild, failure.sqlstate);
  }
  if (failure.message.empty()) {
    failure.message =
        "the postgres transaction stayed open after ROLLBACK, so the connection was reset";
    failure.sqlstate = std::string(TransactionFailureSqlstate(""));
  }
  return failure;
}

bool PostgresMetadataStore::TryExecute(const std::string& sql, std::string& failure) {
  const auto broken = BrokenReason();
  if (!broken.empty()) {
    throw MetadataError(broken);
  }
  PGresult* const result = PQexec(Conn(), sql.c_str());
  if (result == nullptr) {
    failure =
        sql == kRollbackStatement ? PgFailure("", PgErrorMessage()).message : PgErrorMessage();
    return false;
  }
  const PgResult wrapped(result);
  const auto status = PQresultStatus(result);
  if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
    failure = wrapped.Error();
    return false;
  }
  return true;
}

bool PostgresMetadataStore::TryExecuteCommit(std::string& failure) {
  const auto broken = BrokenReason();
  if (!broken.empty()) {
    throw MetadataError(broken);
  }
  if (transaction_poisoned_ && !transaction_written_ && !session_transaction_) {
    const auto cleanup = RollbackTransaction();
    transaction_poisoned_ = false;
    transaction_written_ = false;
    if (!cleanup.message.empty()) {
      failure = cleanup.message;
      return false;
    }
    return true;
  }
  if (transaction_poisoned_) {
    failure = TransactionFailure(kCommitStatement, "",
                                 "an earlier metadata statement aborted the transaction")
                  .message;
    return false;
  }
  const std::string_view statement(kCommitStatement);
  PGresult* const result = PQexec(Conn(), statement.data());
  if (result == nullptr) {
    failure = TransactionStatementFailure(statement, "the postgres backend returned no result");
    return false;
  }
  const PgResult wrapped(result);
  const char* const command = PQcmdStatus(result);
  if (PQresultStatus(result) != PGRES_COMMAND_OK || command == nullptr ||
      std::string_view(command) != "COMMIT") {
    const std::string code = PgSqlState(result);
    const std::string detail =
        PQresultStatus(result) == PGRES_COMMAND_OK
            ? "PostgreSQL ended the transaction with " +
                  std::string(command == nullptr ? "an unknown command" : command) +
                  " instead of COMMIT"
            : wrapped.Error();
    failure = TransactionFailure(statement, code, detail).message;
    return false;
  }
  if (PQtransactionStatus(Conn()) != PQTRANS_IDLE) {
    failure =
        TransactionFailure(statement, "", "PostgreSQL did not return to idle after COMMIT").message;
    return false;
  }
  transaction_poisoned_ = false;
  transaction_written_ = false;
  return true;
}

PGconn* PostgresMetadataStore::ConnectFirst(const std::string& dsn) {
  PGconn* const handle = PQconnectdb(dsn.c_str());
  PQsetNoticeProcessor(handle, [](void*, const char*) {}, nullptr);
  if (handle == nullptr || PQstatus(handle) != CONNECTION_OK) {
    const std::string message =
        handle != nullptr ? PgErrorText(PQerrorMessage(handle)) : "out of memory";
    if (handle != nullptr) {
      PQfinish(handle);
    }
    throw MetadataError("metadata: cannot connect to PostgreSQL: " + message);
  }
  PGresult* const setup =
      PQexec(handle, "SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL READ COMMITTED");
  const bool setup_ok = setup != nullptr && PQresultStatus(setup) == PGRES_COMMAND_OK;
  std::string setup_error;
  if (!setup_ok) {
    setup_error = setup != nullptr ? PgErrorText(PQresultErrorMessage(setup))
                                   : PgErrorText(PQerrorMessage(handle));
  }
  if (setup != nullptr) {
    PQclear(setup);
  }
  if (!setup_ok) {
    PQfinish(handle);
    throw MetadataError("metadata: cannot set the PostgreSQL transaction isolation level: " +
                        setup_error);
  }
  return handle;
}

PostgresMetadataStore::ScopedConnection PostgresMetadataStore::Acquire() {
  ConnectionSlot* selected = nullptr;
  {
    std::unique_lock<std::mutex> lock(pool_mutex_);
    if (session_transaction_ && session_slot_ != nullptr) {
      selected = session_slot_;
    } else {
      while (selected == nullptr) {
        const auto broken = BrokenReason();
        if (!broken.empty()) {
          throw MetadataError(broken);
        }
        for (auto& slot : connections_) {
          if (!slot->leased) {
            slot->leased = true;
            selected = slot.get();
            break;
          }
        }
        if (selected == nullptr) {
          pool_available_.wait(lock);
        }
      }
    }
  }
  if (selected == nullptr) {
    throw MetadataError("metadata: connection pool yielded no connection slot");
  }
  if (selected->handle == nullptr) {
    try {
      selected->handle = ConnectFirst(dsn_);
    } catch (...) {
      {
        std::lock_guard<std::mutex> const guard(pool_mutex_);
        selected->leased = false;
        pool_available_.notify_all();
      }
      throw;
    }
  }
  return {this, selected};
}

void PostgresMetadataStore::Return(ConnectionSlot* slot) {
  std::lock_guard<std::mutex> const guard(pool_mutex_);
  if (session_transaction_ && slot == session_slot_) {
    return;
  }
  slot->leased = false;
  pool_available_.notify_all();
}

void PostgresMetadataStore::FinishSessionTransaction() {
  std::lock_guard<std::mutex> const guard(pool_mutex_);
  session_transaction_ = false;
  session_slot_ = nullptr;
}

std::string PostgresMetadataStore::BrokenReason() const {
  std::lock_guard<std::mutex> const guard(broken_mutex_);
  return broken_reason_;
}

void PostgresMetadataStore::SetBrokenReason(const std::string& reason) {
  std::lock_guard<std::mutex> const guard(broken_mutex_);
  broken_reason_ = reason;
}

std::unique_ptr<MetadataStore> CreatePostgresMetadataStore(const MetadataConfig& config) {
  return std::make_unique<PostgresMetadataStore>(config);
}

}
