#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"

#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/values.hpp"
#include "statement_text.hpp"

namespace hyleon::pgwire {

using hyleon::common::FailureReport;

enum class TransactionState : uint8_t { Idle, InTransaction, Failed };

enum class SkippedCreation : uint8_t { NotSkipped, Skipped, Failed };

TransactionState NextTransactionState(TransactionState current, duckdb::StatementType type,
                                      const StatementText& text, bool succeeded);

struct SessionOptions {
  std::string catalog = "hyleon";
  std::string requested_catalog;
  std::string user = "hyleon";
  int64_t role_id = 0;
  bool superuser = false;
  std::string server_version = "16.0";
  std::string timezone = "UTC";
  std::vector<std::string> grammar_extensions;
  std::string max_streaming_buffer_size;
  std::vector<std::pair<std::string, std::string>> startup_options;
};

class ConnectionLost : public ProtocolError {
public:
  explicit ConnectionLost(const std::string& message) : ProtocolError(message) {}
};

class MessageSink {
public:
  MessageSink() = default;
  MessageSink(const MessageSink&) = delete;
  MessageSink(MessageSink&&) = delete;
  MessageSink& operator=(const MessageSink&) = delete;
  MessageSink& operator=(MessageSink&&) = delete;
  virtual ~MessageSink() = default;

  virtual void Send(Buffer& messages) = 0;
};

void SendReply(Buffer& reply, MessageSink& sink);

std::string CheckpointRefusalMessage();

bool PreparedStatementRunsCheckpoint(const duckdb::PreparedStatement& handle);

class Session {
public:
  Session(duckdb::shared_ptr<duckdb::DuckDB> database, SessionOptions options);
  ~Session();

  Session(const Session&) = delete;
  Session(Session&&) = delete;
  Session& operator=(const Session&) = delete;
  Session& operator=(Session&&) = delete;

  bool Start(const std::string& application_name, MessageSink& sink);

  void AppendStartupParameters(Buffer& out) const;

  void SimpleQuery(std::string_view sql, MessageSink& sink);

  void Parse(const ParseMessage& message, MessageSink& sink);
  void Bind(const BindMessage& message, MessageSink& sink);
  void Describe(const DescribeMessage& message, MessageSink& sink);
  void Execute(const ExecuteMessage& message, MessageSink& sink);
  void CloseObject(const CloseMessage& message, MessageSink& sink);

  enum class CopyOutcome : uint8_t {
    NotCopy,
    Handled,
    Failed,
  };
  CopyOutcome TryStartCopyIn(std::string_view sql, bool extended, MessageSink& sink);
  CopyOutcome CopyInFromFile(const CopyRequest& statement,
                             const std::vector<CopyTargetColumn>& columns, MessageSink& sink);
  [[nodiscard]] bool CopyInPending() const {
    return copy_in_ != nullptr;
  }
  bool AppendCopyData(std::string_view chunk);
  [[nodiscard]] bool CopyInFailed() const {
    return copy_in_ != nullptr && copy_in_->failed;
  }
  void ReportCopyInFailure(MessageSink& sink);
  void FinishCopyIn(MessageSink& sink);
  void FailCopyIn(std::string_view message, MessageSink& sink);
  void EndCopy(MessageSink& sink, bool extended, bool succeeded);

  CopyOutcome TryStartCopyOut(std::string_view sql, MessageSink& sink);
  CopyOutcome TryStartCopy(const CopyRequest& parsed, std::string_view sql, bool extended,
                           MessageSink& sink);

  void Sync(MessageSink& sink);

  void Flush(MessageSink& sink);
  void FlushPending(MessageSink& sink);
  void Interrupt();

  [[nodiscard]] char StatusByte() const;
  [[nodiscard]] int ExtraFloatDigits() const;
  [[nodiscard]] bool ExtendedFailed() const {
    return extended_failed_;
  }
  void NoteProtocolError() {
    extended_failed_ = true;
  }

private:
  struct Statement {
    Statement() = default;
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    Statement(Statement&& other) noexcept
        : handle(std::move(other.handle)),
          sql(std::move(other.sql)),
          copy_syntax(std::move(other.copy_syntax)),
          param_oids(std::move(other.param_oids)),
          fields(std::move(other.fields)),
          field_types(std::move(other.field_types)),
          tables_at_commit(std::move(other.tables_at_commit)),
          domain_changes(std::move(other.domain_changes)),
          returns_rows(other.returns_rows),
          metadata_deferred(other.metadata_deferred),
          writes(other.writes),
          truncate_statement(other.truncate_statement),
          session_variable(other.session_variable),
          empty_query(other.empty_query),
          copy_out(other.copy_out),
          copy_in(other.copy_in) {
      text = StatementText(sql);
    }
    Statement& operator=(Statement&& other) noexcept {
      if (this != &other) {
        handle = std::move(other.handle);
        sql = std::move(other.sql);
        copy_syntax = std::move(other.copy_syntax);
        param_oids = std::move(other.param_oids);
        fields = std::move(other.fields);
        field_types = std::move(other.field_types);
        tables_at_commit = std::move(other.tables_at_commit);
        domain_changes = std::move(other.domain_changes);
        returns_rows = other.returns_rows;
        metadata_deferred = other.metadata_deferred;
        writes = other.writes;
        truncate_statement = other.truncate_statement;
        session_variable = other.session_variable;
        empty_query = other.empty_query;
        copy_out = other.copy_out;
        copy_in = other.copy_in;
        text = StatementText(sql);
      }
      return *this;
    }
    ~Statement() = default;

    duckdb::unique_ptr<duckdb::PreparedStatement> handle;
    std::string sql;
    StatementText text;
    CopySyntax copy_syntax;
    std::vector<uint32_t> param_oids;
    std::vector<FieldDescription> fields;
    std::vector<duckdb::LogicalType> field_types;
    std::vector<TempTableAtCommit> tables_at_commit;
    std::vector<DomainChange> domain_changes;
    bool returns_rows = false;
    bool metadata_deferred = false;
    bool writes = false;
    bool truncate_statement = false;
    bool session_variable = false;
    bool empty_query = false;
    bool copy_out = false;
    bool copy_in = false;
  };

  struct DomainUndo {
    DomainChange change;
    std::optional<std::string> previous;
  };

  using StatementPtr = std::shared_ptr<Statement>;

  struct Portal {
    std::string statement_name;
    StatementPtr statement;
    duckdb::vector<duckdb::Value> values;
    std::vector<int16_t> result_formats;
    std::unique_ptr<ResultStream> stream;
    std::vector<ColumnDescription> columns;
    duckdb::idx_t rows_sent_in_chunk = 0;
    std::vector<std::vector<std::string>> variable_rows;
    size_t variable_rows_sent = 0;
    bool started = false;
    bool exhausted = false;
    bool failed = false;
  };

  struct CopyIn {
    CopyRequest statement;
    std::vector<CopyTargetColumn> columns;
    std::unique_ptr<CopyInWriter> writer;
    CopyError error;
    bool failed = false;
    bool error_reported = false;
    bool extended = false;
  };

  using PortalPtr = std::shared_ptr<Portal>;
  using StatementMap = std::map<std::string, StatementPtr, std::less<>>;
  using PortalMap = std::map<std::string, PortalPtr, std::less<>>;

  StatementPtr FindStatement(std::string_view name, MessageSink& sink);
  PortalPtr FindPortal(std::string_view name, MessageSink& sink);
  void FailExtended(std::string_view sqlstate, std::string_view message, MessageSink& sink);
  bool RefuseInFailedTransaction(MessageSink& sink);

  bool RejectRewrite(const SqlRewriteFailure& failure, MessageSink& sink);
  bool RejectRewriteFailure(const std::optional<FailureReport>& table_columns_failure,
                            const std::string& scope_error, MessageSink& sink);
  bool PrepareStatement(const StatementText& text, Statement& statement, MessageSink& sink);
  bool RunStatement(Statement& statement, duckdb::vector<duckdb::Value>& values,
                    const std::vector<int16_t>& result_formats, MessageSink& sink);
  bool ValidateBind(const Statement& statement, const BindMessage& message, MessageSink& sink);
  bool DecodeBindParameters(const Statement& statement, const std::vector<ParamValue>& params,
                            duckdb::vector<duckdb::Value>& values, MessageSink& sink);
  bool CheckBinaryResults(const Statement& statement, const std::vector<ColumnDescription>& columns,
                          const std::vector<int16_t>& result_formats, MessageSink& sink);
  SkippedCreation RunNonRowStatement(Statement& statement, duckdb::vector<duckdb::Value>& values,
                                     MessageSink& sink);
  bool SkipRedundantTransactionControl(const StatementText& text);
  bool RunPortal(Portal& portal, Statement& statement, int32_t max_rows, MessageSink& sink);
  bool StartPortal(Portal& portal, Statement& statement, duckdb::StatementType statement_type,
                   MessageSink& sink);
  bool FillPortalRows(Portal& portal, Statement& statement, duckdb::StatementType statement_type,
                      int32_t max_rows, MessageSink& sink, duckdb::idx_t& fetched, bool& suspended);
  bool AppendResultRow(Buffer& out, ResultStream& stream,
                       const std::vector<ColumnDescription>& columns,
                       const std::vector<int16_t>& result_formats, duckdb::idx_t row,
                       std::string& error) const;
  static std::string StatementTag(const Statement& statement, duckdb::idx_t rows_changed,
                                  duckdb::idx_t rows_returned);
  enum class SessionStatementOutcome : uint8_t {
    NotHandled,
    Handled,
    Failed,
  };
  enum class SessionStatementKind : uint8_t {
    NotHandled,
    InvalidLiteral,
    AllSettings,
    ShowSetting,
    RefusedSetting,
    SetSetting,
    UnknownSetting,
  };
  struct SessionStatementAnalysis {
    SessionStatementKind kind = SessionStatementKind::NotHandled;
    std::string_view keyword;
    std::string normalized;
    bool rewritten = false;
    bool local_scope = false;
    std::vector<FieldDescription> fields;
    std::unique_ptr<duckdb::SQLStatement> statement;
    std::string setting_name;
    std::string_view canonical;
  };
  struct SessionOptionPlan {
    bool handled = false;
    bool returns_rows = false;
    std::vector<FieldDescription> fields;
  };

  [[nodiscard]] SessionStatementAnalysis AnalyzeSessionStatement(std::string_view sql) const;
  [[nodiscard]] SessionOptionPlan PlanSessionOption(std::string_view sql) const;
  SessionStatementOutcome TrySessionOption(std::string_view sql, MessageSink& sink,
                                           std::vector<std::vector<std::string>>* rows = nullptr);
  bool ApplySessionSetting(std::string_view setting, const std::string& value, MessageSink& sink);
  bool ApplySessionSettingValue(std::string_view setting, const std::string& value, bool is_local,
                                std::string& failure_sqlstate, std::string& failure_message);
  bool ValidateAndStoreSessionSetting(std::string_view setting, const std::string& value,
                                      std::string& failure_sqlstate, std::string& failure_message);
  void SyncEngineSessionSetting(std::string_view name, const std::string& value) const;
  void SyncStartupSessionSettings();
  [[nodiscard]] std::string DisplayedSessionSetting(std::string_view name) const;
  [[nodiscard]] bool SessionIsSuperuser() const;
  bool TrySetConfig(std::string_view name, std::string_view value, bool is_local,
                    std::string& result, std::string& sqlstate, std::string& message);
  void RememberTransactionSetting(std::string_view setting, std::string previous,
                                  std::optional<std::string> session_value);
  void RememberEngineTransactionSetting(std::string_view setting, std::string previous,
                                        bool previous_is_null, bool local,
                                        const std::string& session_value, bool has_session_value);
  void RememberSessionLayerTransactionSetting(std::string_view setting, bool had_session_value,
                                              std::string session_value, bool local);
  void RestoreTransactionSettings(bool rollback);
  void ApplyRestoredTransactionSetting(std::string_view setting, const std::string& value,
                                       bool previous_is_null = false, bool engine_owned = false);
  std::optional<FailureReport> ApplyRestoredSessionSetting(std::string_view setting,
                                                           const std::string& value);
  SessionStatementOutcome ApplyAllSessionSettings(std::string_view keyword, MessageSink& sink,
                                                  std::vector<std::vector<std::string>>* rows);
  SessionStatementOutcome ApplyParsedSessionStatement(
      const SessionStatementAnalysis& analysis, MessageSink& sink,
      std::vector<std::vector<std::string>>* rows = nullptr);
  void RestoreDefaultSetting(std::string_view setting, MessageSink& sink);
  void RestoreDefaultSettings(MessageSink& sink);
  void ShowAllSettings(std::vector<std::vector<std::string>>* rows = nullptr);
  bool DrainVariableRows(Portal& portal, int32_t max_rows, MessageSink& sink);
  [[nodiscard]] uint32_t ServerVersionNum() const;
  void ReportError(std::string_view message, duckdb::ExceptionType type, MessageSink& sink);
  void ReportError(std::string_view sqlstate, std::string_view message, MessageSink& sink);
  void ReportError(const FailureReport& report, MessageSink& sink);
  void ReportFatal(std::string_view message, duckdb::ExceptionType type, MessageSink& sink);
  void ReportFatal(std::string_view sqlstate, std::string_view message, MessageSink& sink);
  void ReportFatal(const FailureReport& report, MessageSink& sink);
  bool RunStartupSql(const std::string& sql, MessageSink& sink);
  bool ApplyStartupMacros(MessageSink& sink);
  bool SelectStartupCatalog(MessageSink& sink);
  bool ApplyStartupOptions(MessageSink& sink);
  void NoteStatement(duckdb::StatementType type, const StatementText& text, bool succeeded);
  bool RejectIfFailedTransaction(const StatementText& text, MessageSink& sink);
  [[nodiscard]] bool ReadOnlyTransaction() const;
  bool RefuseWriteInReadOnlyTransaction(duckdb::StatementType type, bool writes,
                                        std::string_view sql, MessageSink& sink);
  bool TrySkippedDdl(const StatementText& text);
  CopyOutcome StartCopyIn(const CopyRequest& parsed, bool extended, MessageSink& sink);
  CopyOutcome StartCopyOut(const CopyRequest& parsed, MessageSink& sink);
  bool ExecuteStatementSql(std::string_view sql, MessageSink& sink);
  bool ResolveCopyColumns(const CopyRequest& statement, std::vector<CopyTargetColumn>& columns,
                          MessageSink& sink);
  void EndCopyInBatch(MessageSink& sink, bool succeeded);

  [[nodiscard]] std::string SessionSetting(std::string_view name) const;
  void DropTempTablesAtCommit();
  void DiscardSessionState();
  void ApplyDomainChanges(Statement& statement);
  void RevertDomainChanges();
  void CommitDomainChanges();

  struct TransactionSettingUndo {
    std::string previous;
    std::string session_value;
    bool previous_is_null = false;
    bool has_session_value = false;
    bool local = false;
    bool engine_owned = false;
    bool session_layer = false;
    bool had_session_layer_value = false;
    std::string session_layer_value;
    bool session_layer_updated = false;
    bool session_layer_updated_is_set = false;
    std::string session_layer_updated_value;
  };
  using TransactionSettingUndoMap = std::map<std::string, TransactionSettingUndo, std::less<>>;

  duckdb::shared_ptr<duckdb::DuckDB> database_;
  duckdb::Connection connection_;
  SessionOptions options_;
  StatementMap statements_;
  PortalMap portals_;
  std::map<std::string, std::string, std::less<>> settings_;
  std::map<std::string, std::string, std::less<>> defaults_;
  TransactionSettingUndoMap transaction_settings_;
  std::vector<TempTableAtCommit> temp_tables_at_commit_;
  std::vector<DomainUndo> domain_undo_;
  DomainRegistry domains_;
  TransactionState state_ = TransactionState::Idle;
  bool transaction_read_only_ = false;
  bool extended_failed_ = false;
  std::unique_ptr<CopyIn> copy_in_;
  std::deque<std::string> pending_statements_;
  Buffer out_;
};

}
