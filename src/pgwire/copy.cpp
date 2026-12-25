#include "pgwire/copy.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <duckdb/common/types/value.hpp>
#include <duckdb/main/connection.hpp>
#include <exception>
#include <fstream>
#include <functional>
#include <ios>
#include <istream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <unistd.h>

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "pgwire/binary.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/hex.hpp"
#include "pgwire/temp_file.hpp"
#include "pgwire/transaction_failure.hpp"
#include "pgwire/types.hpp"
#include "sql_escapes.hpp"

namespace hyleon::pgwire {

namespace internal {

bool CurrentTempDirectory(duckdb::Connection& connection, std::string& directory,
                          CopyError& error) {
  if (connection.context == nullptr) {
    directory.clear();
    return true;
  }
  const auto& configured =
      duckdb::BufferManager::GetBufferManager(*connection.context).GetTemporaryDirectory();
  ConfiguredTempDirectory(connection, directory);
  if (directory.empty() && !configured.empty()) {
    return RejectCopy(error, sqlstate::IO_ERROR,
                      "the COPY temporary directory \"" + configured +
                          "\" is not an absolute path to a directory this server can write to");
  }
  return true;
}

bool CopyDataTooLarge(std::string& message, std::string_view what) {
  message = CopyDataTooLargeMessage(what);
  return false;
}

bool FailRead(std::string& message) {
  message = kCopyReadFailedMessage;
  return false;
}

bool ReadTextRecord(std::istream& in, bool& done, std::string& record, bool& complete,
                    std::string& message) {
  record.clear();
  complete = false;
  if (done) {
    return true;
  }
  bool saw_anything = false;
  for (;;) {
    if (record.size() > kCopyMaxDataSize) {
      return CopyDataTooLarge(message, "record");
    }
    const int next = in.get();
    if (next == EOF) {
      done = true;
      if (in.bad()) {
        return FailRead(message);
      }
      if (!saw_anything) {
        return true;
      }
      break;
    }
    const char c = static_cast<char>(next);
    saw_anything = true;
    if (c == '\\') {
      const int escaped = in.get();
      if (escaped == EOF) {
        done = true;
        if (in.bad()) {
          return FailRead(message);
        }
        record.push_back(c);
        break;
      }
      const char e = static_cast<char>(escaped);
      if (e == '\n') {
        record.push_back('\n');
        continue;
      }
      if (e == '\r') {
        if (in.peek() == '\n') {
          in.get();
          record.push_back('\n');
          continue;
        }
        record.push_back(c);
        record.push_back(e);
        continue;
      }
      record.push_back(c);
      record.push_back(e);
      continue;
    }
    if (c == '\n') {
      break;
    }
    record.push_back(c);
  }
  if (!record.empty() && record.back() == '\r') {
    record.pop_back();
  }
  if (record.size() > kCopyMaxDataSize) {
    return CopyDataTooLarge(message, "record");
  }
  if (record == "\\.") {
    done = true;
    return true;
  }
  complete = true;
  return true;
}

}

namespace {

using Record = std::vector<std::optional<std::string>>;

class RecordReader {
public:
  RecordReader(std::istream& in, const CopyOptions& options)
      : in_(&in), options_(options), csv_(options.format == CopyOptions::Format::Csv) {}

  enum class Status : uint8_t { Row, End, Error };

  Status Next(Record& record, CopyError& error) {
    std::string data;
    std::string message;
    bool complete = false;
    if (ReadRecord(data, complete, message)) {
      if (!complete) {
        return Status::End;
      }
      if (csv_ ? SplitCsv(data, record, message) : SplitText(data, record, message)) {
        return Status::Row;
      }
    }
    if (message.empty()) {
      internal::FailRead(message);
    }
    RejectCopy(error, sqlstate::BAD_COPY_FILE_FORMAT, std::move(message));
    return Status::Error;
  }

private:
  bool ReadRecord(std::string& record, bool& complete, std::string& message) {
    if (!csv_) {
      return internal::ReadTextRecord(*in_, done_, record, complete, message);
    }
    record.clear();
    complete = false;
    if (done_) {
      return true;
    }
    bool quoted = false;
    bool at_field_start = true;
    bool saw_anything = false;
    for (;;) {
      if (record.size() > kCopyMaxDataSize) {
        return internal::CopyDataTooLarge(message, "record");
      }
      const int next = in_->get();
      if (next == EOF) {
        done_ = true;
        if (in_->bad()) {
          return internal::FailRead(message);
        }
        if (!saw_anything) {
          return true;
        }
        break;
      }
      const char c = static_cast<char>(next);
      saw_anything = true;
      if (quoted) {
        if (options_.has_escape && c == options_.escape &&
            (in_->peek() == static_cast<int>(options_.quote) ||
             in_->peek() == static_cast<int>(options_.escape))) {
          record.push_back(c);
          record.push_back(static_cast<char>(in_->get()));
          continue;
        }
        if (c == options_.quote) {
          if (in_->peek() == static_cast<int>(options_.quote)) {
            record.push_back(c);
            record.push_back(static_cast<char>(in_->get()));
            continue;
          }
          quoted = false;
        }
        record.push_back(c);
        continue;
      }
      if (c == options_.quote && at_field_start) {
        quoted = true;
        at_field_start = false;
        record.push_back(c);
        continue;
      }
      if (c == '\n') {
        break;
      }
      at_field_start = c == options_.delimiter;
      record.push_back(c);
    }
    if (!record.empty() && record.back() == '\r') {
      record.pop_back();
    }
    if (record.size() > kCopyMaxDataSize) {
      return internal::CopyDataTooLarge(message, "record");
    }
    if (record == "\\.") {
      done_ = true;
      return true;
    }
    complete = true;
    return true;
  }

  bool SplitText(const std::string& record, Record& out, std::string& message) const {
    size_t pos = 0;
    for (;;) {
      std::string raw;
      std::string value;
      bool ended_by_delimiter = false;
      while (pos < record.size()) {
        const char c = record[pos];
        if (c == options_.delimiter) {
          pos++;
          ended_by_delimiter = true;
          break;
        }
        if (c != '\\') {
          raw.push_back(c);
          value.push_back(c);
          pos++;
          continue;
        }
        raw.push_back(c);
        pos++;
        if (pos >= record.size()) {
          value.push_back('\n');
          break;
        }
        const char escaped = record[pos];
        raw.push_back(escaped);
        pos++;
        if (!DecodeBackslashEscape(record, pos, escaped, BackslashEscapeSyntax::kCopyData, value)) {
          message = "invalid hexadecimal escape in the COPY data";
          return false;
        }
      }
      if (raw == options_.null_string) {
        out.emplace_back(std::nullopt);
      } else {
        out.emplace_back(std::move(value));
      }
      if (!ended_by_delimiter) {
        return true;
      }
    }
  }

  enum class QuotedFieldStatus : uint8_t { Ok, Unterminated, ExtraData };

  QuotedFieldStatus ReadQuotedCsvField(const std::string& record, size_t& pos,
                                       std::string& value) const {
    if (pos >= record.size() || record[pos] != options_.quote) {
      return QuotedFieldStatus::Ok;
    }
    pos++;
    bool closed = false;
    while (pos < record.size()) {
      const char c = record[pos];
      if (c == options_.quote) {
        if (pos + 1 < record.size() && record[pos + 1] == options_.quote) {
          value.push_back(options_.quote);
          pos += 2;
          continue;
        }
        pos++;
        closed = true;
        break;
      }
      if (options_.has_escape && c == options_.escape && pos + 1 < record.size()) {
        const char escaped = record[pos + 1];
        if (escaped == options_.quote) {
          value.push_back(options_.quote);
          pos += 2;
          continue;
        }
        if (escaped == options_.escape) {
          value.push_back(options_.escape);
          pos += 2;
          continue;
        }
      }
      value.push_back(c);
      pos++;
    }
    if (!closed) {
      return QuotedFieldStatus::Unterminated;
    }
    if (pos < record.size() && record[pos] != options_.delimiter) {
      return QuotedFieldStatus::ExtraData;
    }
    return QuotedFieldStatus::Ok;
  }

  bool SplitCsv(const std::string& record, Record& out, std::string& message) const {
    size_t pos = 0;
    for (;;) {
      std::string value;
      const bool was_quoted = pos < record.size() && record[pos] == options_.quote;
      const QuotedFieldStatus quoted = ReadQuotedCsvField(record, pos, value);
      if (quoted == QuotedFieldStatus::Unterminated) {
        message = "unterminated CSV quoted field";
        return false;
      }
      if (quoted == QuotedFieldStatus::ExtraData) {
        message = "extra data after quoted field";
        return false;
      }
      while (pos < record.size() && record[pos] != options_.delimiter) {
        value.push_back(record[pos]);
        pos++;
      }
      const bool ended_by_delimiter = pos < record.size();
      if (ended_by_delimiter) {
        pos++;
      }
      if (!was_quoted && value == options_.null_string) {
        out.emplace_back(std::nullopt);
      } else {
        out.emplace_back(std::move(value));
      }
      if (!ended_by_delimiter) {
        return true;
      }
    }
  }

  std::istream* in_;
  CopyOptions options_;
  bool csv_ = false;
  bool done_ = false;
};

bool RejectNoCopyDataFile(CopyError& error) {
  return RejectCopy(error, sqlstate::IO_ERROR, "there is no file for the COPY data");
}

bool RejectWriteFailure(CopyError& error) {
  return RejectCopy(error, sqlstate::IO_ERROR, "could not write the COPY data");
}

bool RejectRewriteFailure(CopyError& error) {
  return RejectCopy(error, sqlstate::IO_ERROR, "could not rewrite the COPY data");
}

bool RejectMissingColumn(const std::vector<CopyTargetColumn>& columns, CopyError& error) {
  return RejectCopy(error, sqlstate::BAD_COPY_FILE_FORMAT,
                    "missing data for column \"" +
                        (columns.empty() ? std::string() : columns.back().name) + "\"");
}

bool RejectExtraColumn(CopyError& error) {
  return RejectCopy(error, sqlstate::BAD_COPY_FILE_FORMAT, "extra data after last expected column");
}

bool RejectCopyNullMarker(CopyError& error) {
  return RejectCopy(error, sqlstate::BAD_COPY_FILE_FORMAT,
                    "the COPY data contains the marker this server uses for NULL");
}

bool RejectByteaText(CopyError& error, std::string message) {
  return RejectCopy(error, sqlstate::INVALID_TEXT_REPRESENTATION, std::move(message));
}

bool InvalidByteaSyntax(CopyError& error) {
  return RejectByteaText(error, "invalid input syntax for type bytea");
}

bool ParseByteaText(std::string_view text, std::string& bytes, CopyError& error) {
  bytes.clear();
  if (text.size() >= 2 && text[0] == '\\' && (text[1] == 'x' || text[1] == 'X')) {
    const std::string_view digits = text.substr(2);
    if (digits.size() % 2 != 0) {
      return RejectByteaText(error, "invalid hexadecimal data: odd number of digits");
    }
    if (!DecodeHex(digits, bytes)) {
      return RejectByteaText(error, "invalid hexadecimal digit");
    }
    return true;
  }
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] != '\\') {
      bytes.push_back(text[i]);
      continue;
    }
    i++;
    if (i >= text.size()) {
      return InvalidByteaSyntax(error);
    }
    if (text[i] == '\\') {
      bytes.push_back('\\');
      continue;
    }
    if (i + 2 >= text.size()) {
      return InvalidByteaSyntax(error);
    }
    int value = 0;
    for (size_t digit = 0; digit < 3; digit++) {
      if (text[i + digit] < '0' || text[i + digit] > '7') {
        return InvalidByteaSyntax(error);
      }
      value = value * 8 + (text[i + digit] - '0');
    }
    if (value > 255) {
      return InvalidByteaSyntax(error);
    }
    bytes.push_back(static_cast<char>(value));
    i += 2;
  }
  return true;
}

bool RenderBytea(std::string_view text, std::string& rendered, CopyError& error) {
  std::string bytes;
  if (!ParseByteaText(text, bytes, error)) {
    return false;
  }
  rendered.clear();
  rendered.reserve(bytes.size() * 4);
  for (const char byte : bytes) {
    AppendHexEscapedByte(rendered, static_cast<uint8_t>(byte));
  }
  return true;
}

}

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
    RejectCopy(failure, sqlstate::INTERNAL_ERROR,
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

CopyInWriter::CopyInWriter(CopyRequest statement, std::vector<CopyTargetColumn> columns,
                           CopyTempFiles files)
    : statement_(std::move(statement)), columns_(std::move(columns)), files_(std::move(files)) {
  if (files_.directory.empty()) {
    const std::error_code error = StandardTempDirectory(files_.directory);
    if (error) {
      creation_error_ =
          "could not create a file for the COPY data: the standard temporary "
          "directory is unavailable: " +
          error.message();
      return;
    }
  }
  if (files_.prefix.empty()) {
    files_.prefix = DefaultTempFilePrefix("hyleon-copy-");
  }
  raw_ = OpenStagedFile(".copy");
  if (!raw_.OwnsFile()) {
    return;
  }
  rewritten_ = OpenStagedFile(".csv");
  valid_ = rewritten_.OwnsFile();
}

CopyInWriter::~CopyInWriter() = default;

TempFile CopyInWriter::OpenStagedFile(std::string_view suffix) {
  int descriptor = -1;
  std::string path;
  const std::error_code error =
      CreateTempFile(files_.directory, files_.prefix, suffix, descriptor, path);
  if (error) {
    creation_error_ =
        "could not create a file for the COPY data in " + files_.directory + ": " + error.message();
    return {};
  }
  return {path, descriptor};
}

std::string CopyInWriter::Marker(int attempt) {
  std::string marker =
      "\x01"
      "hyleon-copy-null"
      "\x01";
  if (attempt > 0) {
    marker += std::to_string(attempt);
  }
  return marker;
}

void CopyInWriter::WriteRecord(std::string& out, const std::vector<std::string>& fields,
                               bool first) {
  if (!first) {
    out.push_back('\n');
  }
  for (size_t i = 0; i < fields.size(); i++) {
    if (i > 0) {
      out.push_back(',');
    }
    out += fields[i];
  }
}

bool CopyInWriter::Write(std::string_view chunk, CopyError& error) const {
  if (!valid_ || raw_.Descriptor() < 0) {
    return RejectNoCopyDataFile(error);
  }
  if (!WriteAllToDescriptor(raw_.Descriptor(), chunk)) {
    return RejectWriteFailure(error);
  }
  return true;
}

namespace {

bool BuildRewrittenFields(const Record& record, const std::vector<CopyTargetColumn>& columns,
                          const std::string& marker, std::vector<std::string>& fields,
                          bool& marker_seen, CopyError& error) {
  fields.clear();
  fields.reserve(record.size());
  std::string rendered;
  for (size_t i = 0; i < record.size(); i++) {
    const std::optional<std::string>& field = record[i];
    if (!field.has_value()) {
      fields.emplace_back(marker);
      continue;
    }
    std::string_view value = *field;
    if (columns[i].type_oid == pg_oid::BYTEA) {
      if (!RenderBytea(*field, rendered, error)) {
        return false;
      }
      value = rendered;
    }
    if (value == marker) {
      marker_seen = true;
    }
    std::string& quoted = fields.emplace_back();
    AppendCopyQuotedField(value, quoted);
  }
  return true;
}

}

bool CopyInWriter::Rewrite(CopyError& error) {
  if (!valid_) {
    return RejectNoCopyDataFile(error);
  }
  raw_.Close();
  for (int attempt = 0; attempt < 4; attempt++) {
    marker_ = Marker(attempt);
    std::ifstream source(raw_.Path(), std::ios::binary);
    if (!source.is_open()) {
      return RejectCopyReadBack(error);
    }
    if (::ftruncate(rewritten_.Descriptor(), 0) != 0 ||
        ::lseek(rewritten_.Descriptor(), 0, SEEK_SET) < 0) {
      return RejectRewriteFailure(error);
    }
    RecordReader reader(source, statement_.options);
    std::vector<std::string> fields;
    std::string line;
    uint64_t rows = 0;
    bool marker_seen = false;
    bool first = true;
    bool header_skipped = false;
    for (;;) {
      Record record;
      CopyError read_error;
      const RecordReader::Status status = reader.Next(record, read_error);
      if (status == RecordReader::Status::Error) {
        error = std::move(read_error);
        return false;
      }
      if (status == RecordReader::Status::End) {
        break;
      }
      if (statement_.options.header && !header_skipped) {
        header_skipped = true;
        continue;
      }
      if (record.size() != columns_.size()) {
        return record.size() < columns_.size() ? RejectMissingColumn(columns_, error)
                                               : RejectExtraColumn(error);
      }
      if (!BuildRewrittenFields(record, columns_, marker_, fields, marker_seen, error)) {
        return false;
      }
      line.clear();
      WriteRecord(line, fields, first);
      if (!WriteAllToDescriptor(rewritten_.Descriptor(), line)) {
        return RejectRewriteFailure(error);
      }
      first = false;
      rows++;
    }
    if (source.bad()) {
      return RejectCopyReadBack(error);
    }
    if (marker_seen) {
      continue;
    }
    rows_ = rows;
    rewritten_.Close();
    return true;
  }
  return RejectCopyNullMarker(error);
}

bool CopyInWriter::SupportsFormat(CopyError& error) const {
  if (statement_.options.format != CopyOptions::Format::Binary) {
    return true;
  }
  for (const CopyTargetColumn& column : columns_) {
    if (!SupportsBinaryLogicalType(column.type) || !SupportsBinaryType(column.type_oid)) {
      return RejectUnsupportedBinaryColumn(column.name, error);
    }
  }
  return true;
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
