#include "duckdb.hpp"

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hyleon/common/failure/errors.hpp"
#include "hyleon/pgwire/temp_file.hpp"
using namespace ::hyleon::common::failure;

namespace hyleon::pgwire {

inline constexpr std::string_view kCopyBinarySignature = std::string_view("PGCOPY\n\377\r\n\0", 11);

inline constexpr size_t kCopyMaxDataSize = 1073741824;

inline constexpr std::string_view kCopyReadFailedMessage = "could not read the COPY data";

inline constexpr std::string_view kCopyReadBackFailedMessage = "could not read back the COPY data";

inline std::string CopyDataTooLargeMessage(std::string_view what) {
  return "COPY " + std::string(what) + " exceeds the maximum size of " +
         std::to_string(kCopyMaxDataSize) + " bytes";
}

struct CopyOptions {
  enum class Format : uint8_t { Csv, Text, Binary };

  Format format = Format::Text;
  bool header = false;
  char delimiter = '\t';
  char quote = '"';
  bool has_escape = false;
  char escape = '"';
  std::string null_string = "\\N";
};

enum class CopyDirection : uint8_t { FromStdin, ToStdout, FromFile, ToFile };

struct CopyRequest {
  CopyDirection direction = CopyDirection::FromStdin;
  std::string source;
  bool source_is_query = false;
  std::vector<std::string> columns;
  std::string path;
  CopyOptions options;
};

struct CopyValue {
  enum class Kind : uint8_t {
    Null,
    Bool,
    Integer,
    Real,
    Text,
    Blob,
    Date,
    Time,
    Timestamp,
    TimestampTz,
    Array,
  };

  Kind kind = Kind::Null;
  bool boolean = false;
  int64_t integer = 0;
  double real = 0;
  std::string bytes;
  std::vector<CopyValue> elements;
  std::vector<int32_t> dimensions;
  uint32_t element_oid = 0;
};

struct CopyTargetColumn {
  std::string name;
  uint32_t type_oid = 0;
  duckdb::LogicalType type;
};

struct CopyTempFiles {
  std::string directory;
  std::string prefix;
};

struct CopyError {
  std::string sqlstate;
  std::string message;
};

inline void ReportFailure(const FailureReport& report, CopyError& error) {
  error.message.assign(report.message);
  error.sqlstate.assign(report.sqlstate);
}

inline bool RejectCopy(CopyError& error, std::string_view state, std::string message) {
  error.sqlstate.assign(state);
  error.message = std::move(message);
  return false;
}

inline bool RejectCopyReadBack(CopyError& error) {
  return RejectCopy(error, sqlstate::kIoError, std::string(kCopyReadBackFailedMessage));
}

struct ParsedOption {
  std::string name;
  bool has_value = false;
  std::string value;
};

struct CopySyntax {
  CopyRequest statement;
  std::vector<ParsedOption> options;
  bool accepted = false;
  bool parenthesized = false;
  bool header_explicit = false;
  bool trailing_text = false;
  size_t options_at = 0;
  size_t options_end = 0;
};

enum class CopyParseOutcome : uint8_t {
  NotCopy,
  Accepted,
  Rejected,
};

namespace detail {

bool CurrentTempDirectory(duckdb::Connection& connection, std::string& directory, CopyError& error);

}

enum class LoadTransactionStatement : std::uint8_t { Begin, Commit, Rollback };

bool HasActiveLoadTransaction(duckdb::Connection& connection);

bool RunLoadTransactionStatement(duckdb::Connection& connection, LoadTransactionStatement statement,
                                 CopyError& error);

bool BeginLoadTransaction(duckdb::Connection& connection, CopyError& error);

bool CommitLoadTransaction(duckdb::Connection& connection, CopyError& error);

void RollbackLoadTransaction(duckdb::Connection& connection, CopyError& error);

CopyParseOutcome ParseCopySyntax(std::string_view sql, CopySyntax& syntax, CopyError& error);

CopyParseOutcome ParseCopyStatement(std::string_view sql, CopyRequest& statement, CopyError& error);

CopyParseOutcome ParseCopyStatement(std::string_view sql, CopySyntax& syntax, CopyError& error);

std::optional<std::string> RewriteFileCopyHeaderDefault(std::string_view sql,
                                                        const CopySyntax& syntax);

class CopyInWriter {
public:
  CopyInWriter(CopyRequest statement, std::vector<CopyTargetColumn> columns,
               CopyTempFiles files = {});
  ~CopyInWriter();
  CopyInWriter(const CopyInWriter&) = delete;
  CopyInWriter(CopyInWriter&&) = delete;
  CopyInWriter& operator=(const CopyInWriter&) = delete;
  CopyInWriter& operator=(CopyInWriter&&) = delete;

  [[nodiscard]] bool Valid() const {
    return valid_;
  }

  [[nodiscard]] const std::string& CreationError() const {
    return creation_error_;
  }

  bool SupportsFormat(CopyError& error) const;

  bool Write(std::string_view chunk, CopyError& error) const;
  bool Load(duckdb::Connection& connection, CopyError& error);
  [[nodiscard]] uint64_t Rows() const {
    return rows_;
  }

private:
  bool Rewrite(CopyError& error);
  [[nodiscard]] std::string LoadStatement() const;
  [[nodiscard]] const std::string& InsertStatement(size_t rows);
  bool LoadText(duckdb::Connection& connection, CopyError& error);
  bool LoadBinary(duckdb::Connection& connection, CopyError& error);
  static bool LoadRowsInTransaction(duckdb::Connection& connection,
                                    const std::function<bool()>& load_rows, CopyError& error);
  bool InsertBatch(duckdb::Connection& connection, const std::vector<std::vector<CopyValue>>& rows,
                   CopyError& error);

  static std::string Marker(int attempt);
  static void WriteRecord(std::string& out, const std::vector<std::string>& fields, bool first);
  [[nodiscard]] TempFile OpenStagedFile(std::string_view suffix);

  CopyRequest statement_;
  std::vector<CopyTargetColumn> columns_;
  CopyTempFiles files_;
  TempFile raw_;
  TempFile rewritten_;
  std::string creation_error_;
  std::string marker_;
  std::string insert_statement_;
  size_t insert_statement_rows_ = 0;
  duckdb::unique_ptr<duckdb::PreparedStatement> insert_handle_;
  uint64_t rows_ = 0;
  bool valid_ = false;
};

}
