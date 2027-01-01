#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <duckdb/common/typedefs.hpp>
#include <duckdb/common/types.hpp>
#include <duckdb/common/types/value.hpp>
#include <duckdb/common/vector.hpp>
#include <duckdb/main/client_context.hpp>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "detail/command_tag.hpp"
#include "detail/copy_start.hpp"
#include "detail/session_helpers.hpp"
#include "duckdb/common/string_util.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/hex.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/copy.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/pgwire/temp_file.hpp"
#include "hyleon/pgwire/types.hpp"
#include "hyleon/pgwire/values.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {

namespace {

constexpr size_t kCopyOutFlushThreshold = static_cast<size_t>(64) * 1024;

std::string StagesCopyOutPath(const std::string& path) {
  return path + ".hyleon-copy-tmp";
}

enum class CopyOutPayloadStatus : std::uint8_t { Ok, Failed };

struct RenderedCopyRow {
  bool ok = false;
  std::string bytes;
  CopyError error;
};

class CopyOutRenderer {
public:
  CopyOutRenderer(const CopyRequest& statement, const std::vector<ColumnDescription>& read_types,
                  int extra_float_digits)
      : options_(statement.options),
        read_types_(read_types),
        extra_float_digits_(extra_float_digits),
        csv_(statement.options.format == CopyOptions::Format::Csv),
        binary_(statement.options.format == CopyOptions::Format::Binary) {}

  bool Supports(CopyError& error) const {
    if (!binary_) {
      return true;
    }
    for (const ColumnDescription& column : read_types_) {
      if (!SupportsBinaryLogicalType(column.type)) {
        return RejectUnsupportedBinaryColumn(column.name, error);
      }
    }
    return true;
  }

  [[nodiscard]] std::string Preamble() const {
    if (binary_) {
      std::string out(kCopyBinarySignature);
      AppendBigEndian32(out, 0);
      AppendBigEndian32(out, 0);
      return out;
    }
    if (!options_.header) {
      return {};
    }
    std::string line;
    for (size_t i = 0; i < read_types_.size(); i++) {
      if (i > 0) {
        line.push_back(options_.delimiter);
      }
      AppendCell(line, read_types_[i].name);
    }
    line.push_back('\n');
    return line;
  }

  [[nodiscard]] std::string Epilogue() const {
    if (!binary_) {
      return {};
    }
    std::string out;
    AppendBigEndian16(out, 0xFFFF);
    return out;
  }

  RenderedCopyRow Row(const ResultStream& stream, duckdb::idx_t row,
                      duckdb::ClientContext& context) const {
    RenderedCopyRow row_result;
    std::string& out = row_result.bytes;
    if (binary_) {
      AppendCopyBinaryRowHeader(out, read_types_.size());
      for (size_t column = 0; column < read_types_.size(); column++) {
        const duckdb::Value value = stream.GetValue({static_cast<duckdb::idx_t>(column), row});
        if (value.IsNull()) {
          AppendBigEndian32(out, 0xFFFFFFFF);
          continue;
        }
        std::string payload;
        const BinaryValueStatus status =
            EncodeBinaryValue(value, read_types_[column].type, payload);
        if (status != BinaryValueStatus::Ok) {
          const std::string& column_name = read_types_[column].name;
          const duckdb::LogicalTypeId type_id = read_types_[column].type.id();
          if (type_id != duckdb::LogicalTypeId::LIST && type_id != duckdb::LogicalTypeId::ARRAY) {
            row_result.error = {std::string(hyleon::common::kFeatureNotSupported),
                                "the binary format of column \"" + column_name +
                                    "\" cannot represent this value: it falls outside the range "
                                    "the binary format can carry"};
            return row_result;
          }
          row_result.error = {
              std::string(hyleon::common::kFeatureNotSupported),
              status == BinaryValueStatus::OutOfRange
                  ? "an array element of column \"" + column_name +
                        "\" is larger than the 4-byte length prefix of the binary format can "
                        "carry"
                  : "the binary format of column \"" + column_name +
                        "\" cannot represent this array: a NULL sub-array or a ragged nesting "
                        "has no PostgreSQL binary representation"};
          return row_result;
        }
        if (!CheckWireLength(payload.size(), "binary COPY field length",
                             row_result.error.message)) {
          row_result.error.sqlstate = std::string(hyleon::common::kFeatureNotSupported);
          return row_result;
        }
        AppendBigEndian32(out, static_cast<uint32_t>(payload.size()));
        out += payload;
      }
      row_result.ok = true;
      return row_result;
    }
    for (size_t column = 0; column < read_types_.size(); column++) {
      if (column > 0) {
        out.push_back(options_.delimiter);
      }
      const CellRef cell{static_cast<duckdb::idx_t>(column), row};
      if (stream.IsNull(cell)) {
        out += options_.null_string;
        continue;
      }
      AppendCell(out, RenderValueText(stream, read_types_[column].type, cell, context,
                                      extra_float_digits_));
    }
    out.push_back('\n');
    row_result.ok = true;
    return row_result;
  }

private:
  [[nodiscard]] bool NeedsQuoting(std::string_view value) const {
    if (value.empty() || value == options_.null_string) {
      return true;
    }
    return value.find(options_.delimiter) != std::string_view::npos ||
           value.find(options_.quote) != std::string_view::npos ||
           value.find(options_.escape) != std::string_view::npos ||
           value.find('\r') != std::string_view::npos || value.find('\n') != std::string_view::npos;
  }

  void AppendCell(std::string& out, std::string_view value) const {
    if (csv_) {
      if (!NeedsQuoting(value)) {
        out += value;
        return;
      }
      out.push_back(options_.quote);
      const bool doubled_quote = options_.escape == options_.quote;
      for (const char c : value) {
        if (c == options_.quote || (!doubled_quote && c == options_.escape)) {
          out.push_back(options_.escape);
        }
        out.push_back(c);
      }
      out.push_back(options_.quote);
      return;
    }
    const size_t start = out.size();
    AppendTextEscaped(out, value, options_.delimiter);
    const auto escaped = std::string_view(out).substr(start);
    if (value.empty() || escaped != options_.null_string) {
      return;
    }
    out.resize(start);
    AppendHexByte(out, value[0]);
    AppendTextEscaped(out, value.substr(1), options_.delimiter);
  }

  static void AppendHexByte(std::string& out, char byte) {
    AppendHexEscapedByte(out, static_cast<uint8_t>(byte));
  }

  static void AppendTextEscaped(std::string& out, std::string_view value, char delimiter) {
    for (const char c : value) {
      switch (c) {
        case '\\':
          out += "\\\\";
          continue;
        case '\b':
          out += "\\b";
          continue;
        case '\f':
          out += "\\f";
          continue;
        case '\n':
          out += "\\n";
          continue;
        case '\r':
          out += "\\r";
          continue;
        case '\t':
          out += "\\t";
          continue;
        case '\v':
          out += "\\v";
          continue;
        default:
          break;
      }
      if (c == delimiter) {
        out.push_back('\\');
      }
      out.push_back(c);
    }
  }

  CopyOptions options_;
  std::vector<ColumnDescription> read_types_;
  int extra_float_digits_ = 1;
  bool csv_ = false;
  bool binary_ = false;
};

struct CopyOutDestination {
  bool to_file;
  int file_descriptor;
};

class StagedCopyOutFile {
public:
  StagedCopyOutFile(std::string staged_path, std::string destination, int descriptor)
      : staged_path_(std::move(staged_path)),
        destination_(std::move(destination)),
        descriptor_(descriptor) {}
  StagedCopyOutFile(const StagedCopyOutFile&) = delete;
  StagedCopyOutFile& operator=(const StagedCopyOutFile&) = delete;
  StagedCopyOutFile(StagedCopyOutFile&&) = delete;
  StagedCopyOutFile& operator=(StagedCopyOutFile&&) = delete;
  ~StagedCopyOutFile() {
    if (descriptor_ >= 0) {
      ::close(descriptor_);
    }
    if (!committed_) {
      std::error_code ignored;
      std::filesystem::remove(staged_path_, ignored);
    }
  }

  [[nodiscard]] int Descriptor() const {
    return descriptor_;
  }

  bool Close() {
    if (descriptor_ < 0) {
      return true;
    }
    const int descriptor = descriptor_;
    descriptor_ = -1;
    return ::close(descriptor) == 0;
  }

  bool Rename(std::string& error_message) {
    std::error_code error;
    std::filesystem::rename(staged_path_, destination_, error);
    if (error) {
      error_message = error.message();
      return false;
    }
    committed_ = true;
    return true;
  }

private:
  std::string staged_path_;
  std::string destination_;
  int descriptor_ = -1;
  bool committed_ = false;
};

struct CopyOutProgress {
  std::optional<FailureReport>* stream_failure;
  uint64_t* exported;
  FailureReport* failure;
};

}

CopyOutPayloadStatus WriteCopyOutPayload(ResultStream& stream, const CopyOutRenderer& renderer,
                                         duckdb::ClientContext& context,
                                         const CopyOutDestination& destination, Buffer& out,
                                         MessageSink& sink, const CopyOutProgress& progress) {
  bool write_failed = false;
  const auto emit = [&](std::string_view bytes) {
    if (destination.to_file) {
      if (!write_failed && !WriteAllToDescriptor(destination.file_descriptor, bytes)) {
        write_failed = true;
      }
      return;
    }
    ::hyleon::pgwire::AppendCopyData(out, bytes);
  };
  const std::string preamble = renderer.Preamble();
  if (!preamble.empty()) {
    emit(preamble);
  }
  while (stream.Next(*progress.stream_failure)) {
    for (duckdb::idx_t row = 0; row < stream.Rows(); row++) {
      const RenderedCopyRow rendered = renderer.Row(stream, row, context);
      if (!rendered.ok) {
        progress.failure->sqlstate = rendered.error.sqlstate;
        progress.failure->message = rendered.error.message;
        return CopyOutPayloadStatus::Failed;
      }
      emit(rendered.bytes);
      (*progress.exported)++;
      if (!destination.to_file && out.Size() >= kCopyOutFlushThreshold) {
        SendReply(out, sink);
      }
    }
  }
  if (progress.stream_failure->has_value()) {
    *progress.failure = **progress.stream_failure;
    return CopyOutPayloadStatus::Failed;
  }
  const std::string epilogue = renderer.Epilogue();
  if (!epilogue.empty()) {
    emit(epilogue);
  }
  if (write_failed) {
    progress.failure->sqlstate = std::string(hyleon::common::kIoError);
    progress.failure->message = "could not write the COPY data";
    return CopyOutPayloadStatus::Failed;
  }
  return CopyOutPayloadStatus::Ok;
}

Session::CopyOutcome Session::TryStartCopyOut(std::string_view sql, MessageSink& sink) {
  return ParseAndStartCopy(
      sql, [&](const CopyError& error) { ReportError(error.sqlstate, error.message, sink); },
      [&](const CopyRequest& statement) { return StartCopyOut(statement, sink); });
}

Session::CopyOutcome Session::StartCopyOut(const CopyRequest& parsed, MessageSink& sink) {
  const CopyRequest statement = parsed;
  CopyError error;
  const bool to_file = statement.direction == CopyDirection::ToFile;
  if (statement.direction != CopyDirection::ToStdout && !to_file) {
    return CopyOutcome::NotCopy;
  }
  if (to_file && !CopyFileAccessAllowed(*connection_.context)) {
    ReportError(hyleon::common::kInsufficientPrivilege,
                "permission denied: COPY TO a server file requires a superuser", sink);
    return CopyOutcome::Failed;
  }
  if (to_file &&
      RefuseWriteInReadOnlyTransaction(duckdb::StatementType::COPY_STATEMENT, true, {}, sink)) {
    return CopyOutcome::Failed;
  }

  std::string source;
  if (statement.source_is_query) {
    source = statement.source;
  } else {
    source = "SELECT " +
             (statement.columns.empty()
                  ? std::string("*")
                  : duckdb::StringUtil::Join(statement.columns, ", ",
                                             [](const std::string& column) { return column; })) +
             " FROM " + statement.source;
  }

  const bool binary = statement.options.format == CopyOptions::Format::Binary;
  auto handle = connection_.Prepare(source);
  if (Failed(handle.get())) {
    const FailureReport report = DescribeFailure(handle.get());
    ReportError(report.sqlstate, report.message, sink);
    return CopyOutcome::Failed;
  }
  if (PreparedStatementRunsCheckpoint(*handle)) {
    ReportError(hyleon::common::kFeatureNotSupported, CheckpointRefusalMessage(), sink);
    return CopyOutcome::Failed;
  }
  const size_t wire_columns = handle->ColumnCount();
  if ((!to_file || binary) && wire_columns > kMaxWireCount) {
    ReportError(hyleon::common::kProgramLimitExceeded,
                "COPY has " + std::to_string(wire_columns) + " columns, more than the " +
                    std::to_string(kMaxWireCount) + " the 16-bit COPY field count can carry",
                sink);
    return CopyOutcome::Failed;
  }
  ResultStream stream;
  std::vector<ColumnDescription> read_types;
  duckdb::vector<duckdb::Value> no_params;
  std::optional<FailureReport> stream_failure;
  if (const auto failure = stream.Start(*handle, no_params, read_types)) {
    ReportError(failure->sqlstate, failure->message, sink);
    return CopyOutcome::Failed;
  }
  if ((!to_file || binary) && !FitsWireCount(read_types.size())) {
    ReportError(hyleon::common::kProgramLimitExceeded,
                WireCountExceeded("COPY field count", read_types.size()), sink);
    return CopyOutcome::Failed;
  }
  const CopyOutRenderer renderer(statement, read_types, ExtraFloatDigits());
  if (!renderer.Supports(error)) {
    ReportError(error.sqlstate, error.message, sink);
    return CopyOutcome::Failed;
  }

  std::optional<StagedCopyOutFile> staged;
  if (to_file) {
    const std::string staged_path = StagesCopyOutPath(statement.path);
    const int file_descriptor =
        ::open(staged_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (file_descriptor < 0) {
      const std::error_code open_error(errno, std::system_category());
      if (open_error == std::errc::file_exists) {
        ReportError(hyleon::common::kIoError,
                    "could not write file \"" + statement.path + "\": the staging file \"" +
                        staged_path + "\" already exists",
                    sink);
      } else {
        ReportError(hyleon::common::kUndefinedFile,
                    "could not open file \"" + statement.path + "\" for writing", sink);
      }
      return CopyOutcome::Failed;
    }
    staged.emplace(staged_path, statement.path, file_descriptor);
  } else {
    AppendCopyOutResponse(out_, binary ? CopyWireFormat::Binary : CopyWireFormat::Text,
                          read_types.size());
  }
  uint64_t exported = 0;
  FailureReport payload_failure;
  const CopyOutPayloadStatus payload_status = WriteCopyOutPayload(
      stream, renderer, *connection_.context, {to_file, staged ? staged->Descriptor() : -1}, out_,
      sink, {&stream_failure, &exported, &payload_failure});
  bool close_failed = false;
  if (staged) {
    close_failed = !staged->Close();
  }
  if (payload_status != CopyOutPayloadStatus::Ok) {
    staged.reset();
    ReportError(payload_failure.sqlstate, payload_failure.message, sink);
    return CopyOutcome::Failed;
  }
  if (to_file) {
    if (close_failed) {
      staged.reset();
      ReportError(hyleon::common::kIoError, "could not write file \"" + statement.path + "\"",
                  sink);
      return CopyOutcome::Failed;
    }
    std::string move_error_message;
    if (!staged->Rename(move_error_message)) {
      staged.reset();
      ReportError(hyleon::common::kIoError,
                  "could not write file \"" + statement.path + "\": " + move_error_message, sink);
      return CopyOutcome::Failed;
    }
  } else {
    AppendCopyDone(out_);
  }
  AppendCommandComplete(out_, RowCountTag("COPY", exported));
  return CopyOutcome::Handled;
}

}
