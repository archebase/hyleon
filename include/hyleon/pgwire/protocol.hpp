#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"

namespace hyleon::pgwire {

constexpr int32_t kSslRequestCode = 80877103;
constexpr int32_t kCancelRequestCode = 80877102;
constexpr int32_t kGssencRequestCode = 80877104;

enum class CopyWireFormat : uint8_t { Text = 0, Binary = 1 };

constexpr int16_t kFormatText = 0;
constexpr int16_t kFormatBinary = 1;

inline bool IsFormatCode(int16_t format) {
  return format == kFormatText || format == kFormatBinary;
}

inline std::string UnsupportedFormatCode(int16_t format) {
  std::string message = "unsupported format code: ";
  message += std::to_string(format);
  return message;
}

constexpr char kTxIdle = 'I';
constexpr char kTxInTransaction = 'T';
constexpr char kTxFailed = 'E';

constexpr size_t kMaxWireCount = static_cast<size_t>(INT16_MAX);
constexpr size_t kMaxWireLength = static_cast<size_t>(INT32_MAX);

inline bool FitsWireCount(size_t count) {
  return count <= kMaxWireCount;
}

inline bool FitsWireLength(size_t length) {
  return length <= kMaxWireLength;
}

inline std::string WireCountExceeded(std::string_view what, size_t count) {
  return std::string(what) + " is " + std::to_string(count) + ", more than the " +
         std::to_string(kMaxWireCount) + " the 16-bit count the wire protocol can carry";
}

inline std::string WireLengthExceeded(std::string_view what, size_t length) {
  return std::string(what) + " is " + std::to_string(length) + " bytes, more than the " +
         std::to_string(kMaxWireLength) + " the 4-byte signed length prefix can carry";
}

inline void ThrowWireCountExceeded(std::string_view what, size_t count) {
  throw ProtocolError(WireCountExceeded(what, count));
}

inline constexpr size_t kMaxPendingReplyBytes = static_cast<size_t>(64) * 1024;

constexpr size_t kMaxPreparedStatements = 4096;
constexpr size_t kMaxPortals = 4096;

struct ParameterStatus {
  std::string_view name;
  std::string_view value;
};

struct ErrorFields {
  std::string_view severity;
  std::string_view sqlstate;
  std::string_view message;
};

struct FieldDescription {
  std::string name;
  uint32_t table_oid = 0;
  int16_t column_id = 0;
  uint32_t type_oid = 0;
  int16_t type_size = -1;
  int32_t type_modifier = -1;
  int16_t format = kFormatText;
};

struct ParamValue {
  bool is_null = false;
  int16_t format = kFormatText;
  std::string data;
};

struct QueryMessage {
  std::string sql;
};

struct ParseMessage {
  std::string name;
  std::string sql;
  std::vector<uint32_t> param_oids;
};

struct BindMessage {
  std::string portal;
  std::string statement;
  std::vector<ParamValue> params;
  std::vector<int16_t> param_formats;
  std::vector<int16_t> result_formats;
};

struct DescribeMessage {
  char target = 'P';
  std::string name;
};

struct ExecuteMessage {
  std::string portal;
  int32_t max_rows = 0;
};

struct CloseMessage {
  char target = 'P';
  std::string name;
};

QueryMessage ParseQuery(const std::string& payload);
ParseMessage ParseParse(const std::string& payload);
BindMessage ParseBind(const std::string& payload);
DescribeMessage ParseDescribe(const std::string& payload);
ExecuteMessage ParseExecute(const std::string& payload);
CloseMessage ParseClose(const std::string& payload);

struct StartupMessage {
  int32_t protocol_version = 0;
  std::vector<std::pair<std::string, std::string>> parameters;
  [[nodiscard]] std::string Parameter(const std::string& name) const;
};

StartupMessage ParseStartup(const std::string& payload);

size_t BeginMessage(Buffer& out, char type);
void EndMessage(Buffer& out, size_t message_start);

void CheckWireCount(size_t count, std::string_view what);
bool CheckWireLength(size_t length, std::string_view what, std::string& error);
void AppendCopyBinaryRowHeader(std::string& out, size_t column_count);
size_t AppendDataRowHeader(Buffer& out, size_t column_count);
bool AppendRowField(Buffer& out, std::string_view bytes, std::string& error);
bool AppendRowTextFields(Buffer& out, const std::vector<std::string_view>& fields,
                         std::string& error);

void AppendAuthenticationOk(Buffer& out);
void AppendAuthenticationCleartextPassword(Buffer& out);
void AppendAuthenticationMD5Password(Buffer& out, const std::array<uint8_t, 4>& salt);
void AppendAuthenticationSASL(Buffer& out, const std::vector<std::string_view>& mechanisms);
void AppendAuthenticationSASLContinue(Buffer& out, std::string_view data);
void AppendAuthenticationSASLFinal(Buffer& out, std::string_view data);
void AppendParameterStatus(Buffer& out, ParameterStatus parameter);
void AppendBackendKeyData(Buffer& out, int32_t process_id, int32_t secret);
void AppendReadyForQuery(Buffer& out, char status);
void AppendRowDescription(Buffer& out, const std::vector<FieldDescription>& fields);
void AppendCommandComplete(Buffer& out, std::string_view tag);
void AppendErrorResponse(Buffer& out, ErrorFields fields);
void AppendNoticeResponse(Buffer& out, ErrorFields fields);
void AppendParseComplete(Buffer& out);
void AppendBindComplete(Buffer& out);
void AppendCloseComplete(Buffer& out);
void AppendNoData(Buffer& out);
void AppendPortalSuspended(Buffer& out);
void AppendEmptyQueryResponse(Buffer& out);
void AppendParameterDescription(Buffer& out, const std::vector<uint32_t>& type_oids);
void AppendCopyInResponse(Buffer& out, CopyWireFormat format, size_t column_count);
void AppendCopyOutResponse(Buffer& out, CopyWireFormat format, size_t column_count);
void AppendCopyData(Buffer& out, std::string_view data);
void AppendCopyDone(Buffer& out);

}
