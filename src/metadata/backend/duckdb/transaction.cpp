#include "transaction.hpp"
#include "../../detail/metadata_duckdb_store.hpp"
#include "failure.hpp"
#include "format.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "metadata_shared.hpp"
#include "sql_transaction.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace ::hyleon::common::failure;
using namespace ::hyleon::metadata::detail;

namespace hyleon::metadata {

namespace {

duckdb::DBInstanceCache& MetadataInstanceCache() {
  static duckdb::DBInstanceCache cache;
  return cache;
}

std::mutex& MetadataOpenMutex() {
  static std::mutex mutex;
  return mutex;
}

duckdb::shared_ptr<duckdb::DuckDB> OpenMetadataDatabase(const std::string& path) {
  duckdb::DBConfig config;
  config.options.maximum_threads = 1;
  config.options.async_threads = 1;
  duckdb::shared_ptr<duckdb::DuckDB> database;
  try {
    std::lock_guard<std::mutex> const guard(MetadataOpenMutex());
    database = MetadataInstanceCache().GetOrCreateInstance(path, config);
  } catch (const std::exception& error) {
    throw MetadataError(OpenMetadataDatabaseFailure(path, error.what()));
  } catch (...) {
    throw MetadataError(OpenMetadataDatabaseFailure(
        path,
        ::hyleon::common::failure::DescribeCaughtException("the engine gave no reason").message));
  }
  if (database == nullptr) {
    throw MetadataError("metadata: cannot open the DuckDB metadata database '" + path + "'");
  }
  return database;
}

}
DuckStatement::DuckStatement(ConnectionSlot& owner, const char* statement_text)

    : owner_(&owner.Get()), statement_text_(statement_text) {
  Prepare();
}

DuckStatement::~DuckStatement() = default;

void DuckStatement::Prepare() {
  auto& handle = owner_->PreparedFor(statement_text_);

  if (::hyleon::common::failure::Failed(handle.get())) {
    throw MetadataError("metadata: cannot prepare statement: " + Error());
  }
}

void DuckStatement::BindText(int64_t index, const std::string& value) {
  Bind(index, duckdb::Value(value));
}

void DuckStatement::BindInt64(int64_t index, int64_t value) {
  Bind(index, duckdb::Value::BIGINT(value));
}

void DuckStatement::BindBoolean(int64_t index, bool value) {
  Bind(index, duckdb::Value::BOOLEAN(value));
}

void DuckStatement::BindInt64List(int64_t index, const std::vector<int64_t>& values) {
  duckdb::vector<duckdb::Value> items;

  items.reserve(values.size());

  for (const int64_t value : values) {
    items.push_back(duckdb::Value::BIGINT(value));
  }

  Bind(index, duckdb::Value::LIST(duckdb::LogicalType::BIGINT, std::move(items)));
}

bool DuckStatement::Run() {
  auto& handle = owner_->PreparedFor(statement_text_);

  NoteStatementExecuted(owner_->Executed(statement_text_));

  if (handle->HasError()) {
    return false;
  }

  owner_->Executed(statement_text_) = true;

  result_ = handle->Execute(values_);

  return result_ != nullptr && !result_->HasError();
}

int64_t DuckStatement::Rows() const {
  return result_ == nullptr ? 0 : static_cast<int64_t>(result_->RowCount());
}

std::string DuckStatement::TextAt(int64_t row, int64_t column) {
  const duckdb::Value value = ValueAt(row, column);

  return value.IsNull() ? std::string() : value.ToString();
}

int64_t DuckStatement::Int64At(int64_t row, int64_t column, std::string_view where) {
  try {
    return ValueAt(row, column).GetValue<int64_t>();

  } catch (const std::exception& error) {
    throw MetadataError("metadata: " + std::string(where) +

                        " holds a value that is not an integer: " + error.what());
  }
}

bool DuckStatement::BooleanAt(int64_t row, int64_t column, std::string_view where) {
  try {
    return ValueAt(row, column).GetValue<bool>();

  } catch (const std::exception& error) {
    throw MetadataError("metadata: " + std::string(where) +

                        " holds a value that is not a boolean: " + error.what());
  }
}

bool DuckStatement::ChangedRow(std::string_view statement) {
  if (result_ == nullptr ||

      result_->GetStatementProperties().return_type != duckdb::StatementReturnType::CHANGED_ROWS ||

      result_->ColumnCount() == 0 || result_->RowCount() == 0) {
    return false;
  }

  return Int64At(0, 0, "the changed row count of " + std::string(statement)) > 0;
}

bool DuckStatement::IsDuplicate() {
  if (result_ == nullptr || result_->GetErrorType() != duckdb::ExceptionType::CONSTRAINT) {
    return false;
  }

  return IsUniqueConstraintViolation(Error());
}

std::string DuckStatement::Error() {
  return ErrorReport().message;
}

::hyleon::common::failure::FailureReport DuckStatement::ErrorReport() {
  auto& handle = owner_->PreparedFor(statement_text_);

  if (::hyleon::common::failure::Failed(handle.get())) {
    return ::hyleon::common::failure::DescribeFailure(handle.get());
  }

  if (::hyleon::common::failure::Failed(result_.get())) {
    return ::hyleon::common::failure::DescribeFailure(result_.get());
  }

  return ::hyleon::common::failure::DescribeFailure("the engine reported no error detail");
}

void DuckStatement::Bind(int64_t index, duckdb::Value value) {
  const auto position = static_cast<std::size_t>(index - 1);

  if (values_.size() <= position) {
    values_.resize(position + 1);
  }

  values_[position] = std::move(value);
}

duckdb::Value DuckStatement::ValueAt(int64_t row, int64_t column) {
  return result_->Collection<duckdb::ChunkFormat>().GetValue(column, row);
}
DuckdbMetadataStore::DuckdbMetadataStore(const MetadataConfig& config) {
  if (config.path.empty()) {
    throw MetadataError(
        "metadata: the duckdb backend needs an absolute path to its registry file; there is "
        "no default, because a default would land in the working directory of whichever "
        "process opened it first");
  }
  if (!std::filesystem::path(config.path).is_absolute()) {
    throw MetadataError("metadata: the duckdb registry path '" + config.path +
                        "' is not absolute; a relative path resolves against the working "
                        "directory of the process");
  }
  database_ = OpenMetadataDatabase(config.path);
  slot_.handle = std::make_unique<DuckConnection>(*database_);
}
void DuckdbMetadataStore::BeginSessionTransaction() {
  if (session_transaction_) {
    throw MetadataError("metadata: a session transaction is already active");
  }
  const auto lease = Acquire();
  Execute(TransactionBeginStatement());
  session_transaction_ = true;
}
void DuckdbMetadataStore::CommitSessionTransaction() {
  if (!session_transaction_) {
    return;
  }
  const auto lease = Acquire();
  std::string failure;
  if (!TryExecuteCommit(failure)) {
    session_transaction_ = false;
    const ::hyleon::common::failure::FailureReport cleanup = CleanupTransaction();
    const ::hyleon::common::failure::FailureReport merged = MergeTransactionFailure(
        ::hyleon::common::failure::FailureReport{
            "metadata: cannot commit the session transaction: " + failure,
            std::string(TransactionFailureSqlstate(failure))},
        kDuckdbTransactionName, cleanup, cleanup.sqlstate);
    throw MetadataError(merged.message, merged.sqlstate);
  }
  session_transaction_ = false;
}
void DuckdbMetadataStore::RollbackSessionTransaction() {
  if (!session_transaction_) {
    return;
  }
  const auto lease = Acquire();
  session_transaction_ = false;
  const ::hyleon::common::failure::FailureReport cleanup = CleanupTransaction();
  if (!cleanup.message.empty()) {
    throw MetadataError(cleanup.message, cleanup.sqlstate);
  }
}
bool DuckdbMetadataStore::InSessionTransaction() const {
  return session_transaction_;
}
int64_t DuckdbMetadataStore::NextCommitTsn() {
  (void)ExecuteWrite("ensure timestamp oracle", detail::kTimestampOracleEnsure, {});
  (void)ExecuteWrite("increment timestamp oracle", detail::kTimestampOracleIncrement, {});
  DuckStatement latest(Slot(), detail::kTimestampOracleSelect);
  Require(latest, "read the allocated commit tsn");
  if (latest.Rows() == 0) {
    throw MetadataError("metadata: timestamp oracle row is missing");
  }
  const auto value = latest.Int64At(0, 0, "the allocated commit tsn");
  (void)ExecuteWrite("record commit timestamp", detail::kTransactionInsertCommit,
                     {ParamNumber(value), ParamNumber(NowUnixSeconds())});
  return value;
}
void DuckdbMetadataStore::PrepareTableWrite(const std::string& txid, int64_t snapshot_tsn,
                                            const TransactionParticipant& participant) {
  const auto lease = Acquire();
  RunMetadataTransaction(*this, [&]() {
    const auto now = NowIso8601();
    (void)ExecuteWrite("ensure transaction", detail::kTransactionEnsureTx,
                       {ParamText(txid), ParamNumber(snapshot_tsn), ParamText(now)});
    if (participant.write_mode == "base_write") {
      MetadataWrites<DuckdbMetadataStore>::RequireNoRow(
          *this, detail::kTransactionActiveBaseParticipant,
          {ParamNumber(participant.table_id), ParamText(txid)}, "check active base participant");
    }
    if (!participant.memwal) {
      MetadataWrites<DuckdbMetadataStore>::InsertBaselineVisibility(
          *this, "insert baseline visibility", participant.table_id, participant.base_version,
          participant.path, txid);
    }
    MetadataWrites<DuckdbMetadataStore>::InsertTransactionParticipant(*this, txid, participant);
    (void)ExecuteWrite("touch transaction", detail::kTransactionTouch,
                       {ParamText(now), ParamText(txid)});
  });
}
void DuckdbMetadataStore::SetParticipantWriteMode(const std::string& txid, int64_t table_id,
                                                  const std::string& write_mode) {
  const auto lease = Acquire();
  RunMetadataTransaction(*this, [&]() {
    if (write_mode == "base_write") {
      MetadataWrites<DuckdbMetadataStore>::RequireNoRow(
          *this, detail::kTransactionActiveBaseParticipant,
          {ParamNumber(table_id), ParamText(txid)}, "check active base participant");
    }
    (void)ExecuteWrite("set participant conflict mode",
                       detail::kTransactionUpdateParticipantWriteMode,
                       {ParamText(write_mode), ParamText(txid), ParamNumber(table_id)});
    (void)ExecuteWrite("touch transaction", detail::kTransactionTouch,
                       {ParamText(NowIso8601()), ParamText(txid)});
  });
}
int64_t DuckdbMetadataStore::AllocateTableId() {
  const auto lease = Acquire();
  DuckStatement rows(Slot(), detail::kTransactionAllocateTableId);
  Require(rows, "allocate table id");
  const auto id = rows.Rows() > 0 ? rows.Int64At(0, 0, "allocated table id") : 0;
  return id;
}
int64_t DuckdbMetadataStore::AllocateSchemaId() {
  const auto lease = Acquire();
  DuckStatement rows(Slot(), detail::kTransactionAllocateSchemaId);
  Require(rows, "allocate schema id");
  const auto id = rows.Rows() > 0 ? rows.Int64At(0, 0, "allocated schema id") : 0;
  return id;
}
void DuckdbMetadataStore::ClaimGcTasks(const std::string& owner, int64_t limit, int64_t ttl_seconds,
                                       std::vector<GcTask>& out) {
  const auto lease = Acquire();
  RunMetadataTransaction(*this, [&]() {
    const auto now = NowUnixSeconds();
    DuckStatement statement(Slot(), detail::kTransactionSelectClaimableGcTasks);
    statement.BindInt64(1, now);
    statement.BindInt64(2, limit);
    Require(statement, "list claimable gc tasks");
    std::vector<GcTask> claimed = ReadGcTaskRows(statement);
    for (auto& task : claimed) {
      task.claimed_by = owner;
      task.claim_expires_at_unix_seconds = now + ttl_seconds;
    }
    for (const auto& task : claimed) {
      (void)ExecuteWrite("claim gc task", detail::kTransactionClaimGcTask,
                         {ParamText(owner), ParamNumber(task.claim_expires_at_unix_seconds),
                          ParamText(NowIso8601()), ParamNumber(task.task_id)});
    }
    out.insert(out.end(), claimed.begin(), claimed.end());
  });
}
const char* DuckdbMetadataStore::TransactionBeginStatement() {
  return "BEGIN TRANSACTION";
}
bool DuckdbMetadataStore::TransactionOpen() const {
  const ConnectionSlot* const slot = Binding::Slot(this);
  return slot != nullptr && slot->Get().Raw().context != nullptr &&
         slot->Get().Raw().context->HasActiveTransaction();
}
duckdb::Connection& DuckdbMetadataStore::Conn() {
  if (!broken_reason_.empty()) {
    throw MetadataError(broken_reason_);
  }
  return Slot().Get().Raw();
}
bool DuckdbMetadataStore::RebuildConnection(std::string& failure) {
  try {
    auto rebuilt = std::make_unique<duckdb::Connection>(*database_);
    if (rebuilt->context != nullptr && rebuilt->context->HasActiveTransaction()) {
      failure = "a rebuilt duckdb connection still reports an open transaction";
      broken_reason_ =
          "metadata: the duckdb metadata connection cannot be restored after a failed "
          "transaction: " +
          failure;
      return false;
    }
    Slot().Get().Replace(std::move(rebuilt));
    broken_reason_.clear();
    return true;
  } catch (const std::exception& error) {
    ::hyleon::common::failure::RethrowIfFatal(error,
                                              ::hyleon::common::failure::FailureGranularity::Row);
    failure =
        ::hyleon::common::failure::DescribeFailure(error, "the engine gave no reason").message;
  } catch (...) {
    failure =
        ::hyleon::common::failure::DescribeCaughtException("the engine gave no reason").message;
  }
  broken_reason_ =
      "metadata: the duckdb metadata connection cannot be restored after a failed transaction: " +
      failure;
  return false;
}
::hyleon::common::failure::FailureReport DuckdbMetadataStore::CleanupTransaction() {
  return CleanupTransactionFailure([this] { return RollbackTransaction(); }, kDuckdbTransactionName,
                                   "the engine gave no reason", broken_reason_);
}
::hyleon::common::failure::FailureReport DuckdbMetadataStore::RollbackTransaction() {
  if (!TransactionOpen()) {
    return {};
  }
  ::hyleon::common::failure::FailureReport failure;
  auto result = Slot().Get().Raw().Query(std::string(kRollbackStatement));
  if (result == nullptr) {
    failure = TransactionFailure(kRollbackStatement, "",
                                 "the duckdb backend returned no result for ROLLBACK");
  } else if (result->HasError()) {
    const duckdb::ErrorData& error = result->GetErrorObject();
    failure = TransactionFailure(kRollbackStatement, error.Type(), error.Message());
  }
  if (!TransactionOpen()) {
    return failure;
  }
  std::string rebuild_failure;
  if (!RebuildConnection(rebuild_failure)) {
    ::hyleon::common::failure::FailureReport rebuild;
    rebuild.message = rebuild_failure;
    return MergeTransactionFailure(failure, kDuckdbTransactionName, rebuild, failure.sqlstate);
  }
  if (failure.message.empty()) {
    failure = TransactionFailure(
        kRollbackStatement, "",
        "the duckdb transaction stayed open after ROLLBACK, so the connection was rebuilt");
  }
  return failure;
}
bool DuckdbMetadataStore::TryExecute(const std::string& statement_text, std::string& failure) {
  auto result = Conn().Query(statement_text);
  const bool rollback = statement_text == kRollbackStatement;
  if (result == nullptr) {
    failure = rollback ? TransactionStatementFailure(
                             kRollbackStatement,
                             "the duckdb backend returned no result for " + statement_text)
                       : "the duckdb backend returned no result for " + statement_text;
    return false;
  }
  if (result->HasError()) {
    failure = rollback
                  ? TransactionStatementFailure(kRollbackStatement, result->GetErrorObject().Type(),
                                                result->GetErrorObject().Message())
                  : result->GetErrorObject().Message();
    return false;
  }
  return true;
}
bool DuckdbMetadataStore::TryExecuteCommit(std::string& failure) {
  const std::string_view statement(kCommitStatement);
  auto result = Conn().Query(std::string(statement));
  if (result != nullptr && !result->HasError()) {
    return true;
  }
  const ::hyleon::common::failure::FailureReport reported =
      result == nullptr ? ::hyleon::common::failure::DescribeFailure(
                              "the duckdb backend returned no result for " + std::string(statement))
                        : ::hyleon::common::failure::DescribeFailure(result->GetErrorObject(),
                                                                     std::string(statement));
  failure = TransactionFailure(statement, reported.sqlstate, reported.message).message;
  return false;
}

std::unique_ptr<MetadataStore> CreateDuckdbMetadataStore(const MetadataConfig& config) {
  return std::make_unique<DuckdbMetadataStore>(config);
}

}
