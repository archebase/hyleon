#include "hyleon/pgwire/copy.hpp"

#include <cstdio>
#include <duckdb/common/types/value.hpp>
#include <duckdb/main/connection.hpp>
#include <exception>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "hyleon/auth/access_control.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/transaction_failure.hpp"
#include "hyleon/pgwire/temp_file.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {

namespace {

constexpr std::string_view kBeginLoadStatement = "BEGIN TRANSACTION";

constexpr std::string_view kCommitLoadStatement = "COMMIT";

constexpr std::string_view kRollbackLoadStatement = "ROLLBACK";

constexpr std::string_view kCopyTransactionName = "COPY";

std::string_view LoadTransactionStatementText(LoadTransactionStatement statement) {
  switch (statement) {
    case LoadTransactionStatement::Begin:
      return kBeginLoadStatement;
    case LoadTransactionStatement::Commit:
      return kCommitLoadStatement;
    case LoadTransactionStatement::Rollback:
      return kRollbackLoadStatement;
  }
  return {};
}

}

bool HasActiveLoadTransaction(duckdb::Connection& connection) {
  return connection.context != nullptr && connection.context->HasActiveTransaction();
}

bool RunLoadTransactionStatement(duckdb::Connection& connection, LoadTransactionStatement statement,
                                 CopyError& error) {
  const std::string_view text = LoadTransactionStatementText(statement);
  auto result = connection.Query(std::string(text));
  if (Failed(result.get())) {
    ReportFailure(DescribeFailure(result.get()), error);
    error.message = TransactionStatementFailure(text, error.message);
    return false;
  }
  return true;
}

bool BeginLoadTransaction(duckdb::Connection& connection, CopyError& error) {
  return RunLoadTransactionStatement(connection, LoadTransactionStatement::Begin, error);
}

bool CommitLoadTransaction(duckdb::Connection& connection, CopyError& error) {
  return RunLoadTransactionStatement(connection, LoadTransactionStatement::Commit, error);
}

void RollbackLoadTransaction(duckdb::Connection& connection, CopyError& error) {
  CopyError failure;
  bool rolled_back = false;
  try {
    rolled_back =
        RunLoadTransactionStatement(connection, LoadTransactionStatement::Rollback, failure);
  } catch (const std::exception& thrown) {
    RethrowIfFatal(thrown, FailureGranularity::Row);
    ReportFailure(DescribeCaughtException("ROLLBACK failed"), failure);
  } catch (...) {
    ReportFailure(DescribeCaughtException("ROLLBACK failed"), failure);
  }
  if (rolled_back && HasActiveLoadTransaction(connection)) {
    RejectCopy(failure, hyleon::common::kInternalError,
               "the COPY transaction stayed open after ROLLBACK");
    rolled_back = false;
  }
  if (!rolled_back) {
    const FailureReport reported =
        TransactionFailure(kRollbackLoadStatement, failure.sqlstate, failure.message);
    failure.message = reported.message;
    failure.sqlstate = reported.sqlstate;
    if (!failure.message.empty()) {
      error.message =
          MergeTransactionFailure(error.message, kCopyTransactionName, failure.message,
                                  failure.sqlstate.empty() ? error.sqlstate : failure.sqlstate);
      error.sqlstate = failure.sqlstate;
    }
  }
}

bool CopyInWriter::Load(duckdb::Connection& connection, CopyError& error) {
  raw_.Close();
  if (statement_.options.format == CopyOptions::Format::Binary) {
    return LoadBinary(connection, error);
  }
  return LoadText(connection, error);
}

bool CopyInWriter::LoadText(duckdb::Connection& connection, CopyError& error) {
  if (!Rewrite(error)) {
    return false;
  }
  if (rows_ == 0) {
    return true;
  }
  return LoadRowsInTransaction(
      connection,
      [&]() -> bool {
        const hyleon::auth::AuthorizationBypass bypass(*connection.context);
        auto result = connection.Query(LoadStatement());
        if (Failed(result.get())) {
          ReportFailure(DescribeFailure(result.get()), error);
          return false;
        }
        return true;
      },
      error);
}

bool CopyInWriter::LoadRowsInTransaction(duckdb::Connection& connection,
                                         const std::function<bool()>& load_rows, CopyError& error) {
  const bool owns_transaction = !HasActiveLoadTransaction(connection);
  if (owns_transaction && !BeginLoadTransaction(connection, error)) {
    return false;
  }
  try {
    if (!load_rows()) {
      if (owns_transaction) {
        RollbackLoadTransaction(connection, error);
      }
      return false;
    }
    if (owns_transaction && !CommitLoadTransaction(connection, error)) {
      RollbackLoadTransaction(connection, error);
      return false;
    }
  } catch (const std::exception& thrown) {
    RethrowIfFatal(thrown, FailureGranularity::Row);
    ReportFailure(DescribeCaughtException("an error stopped the COPY"), error);
    if (owns_transaction) {
      RollbackLoadTransaction(connection, error);
    }
    return false;
  } catch (...) {
    ReportFailure(DescribeCaughtException("an error stopped the COPY"), error);
    if (owns_transaction) {
      RollbackLoadTransaction(connection, error);
    }
    return false;
  }
  return true;
}

std::string CopyInWriter::LoadStatement() const {
  std::string sql = "COPY " + statement_.source;
  if (!statement_.columns.empty()) {
    sql += " (" +
           duckdb::StringUtil::Join(statement_.columns, ", ",
                                    [](const std::string& column) { return column; }) +
           ")";
  }
  sql += " FROM " + duckdb::SQLString(rewritten_.Path()) +
         " (FORMAT CSV, HEADER false, DELIMITER ',',";
  sql += " QUOTE '\"', ESCAPE '\"', MAX_LINE_SIZE 1073741824, NULLSTR " +
         duckdb::SQLString(marker_) + ")";
  return sql;
}

}
