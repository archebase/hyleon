#include "hyleon/pgwire/protocol.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/typedefs.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/pgwire/binary.hpp"
#include "hyleon/pgwire/buffer.hpp"
using namespace ::hyleon::common::bytes;

namespace hyleon::pgwire {

size_t BeginMessage(Buffer& out, char type) {
  const size_t start = out.Size();
  out.WriteByte(type);
  out.WriteInt32(0);
  return start;
}

void CheckWireCount(size_t count, std::string_view what) {
  if (!FitsWireCount(count)) {
    ThrowWireCountExceeded(what, count);
  }
}

bool CheckWireLength(size_t length, std::string_view what, std::string& error) {
  if (FitsWireLength(length)) {
    return true;
  }
  error = WireLengthExceeded(what, length);
  return false;
}

void AppendCopyBinaryRowHeader(std::string& out, size_t column_count) {
  CheckWireCount(column_count, "binary COPY row field count");
  AppendBigEndian16(out, static_cast<uint16_t>(column_count));
}

size_t AppendDataRowHeader(Buffer& out, size_t column_count) {
  CheckWireCount(column_count, "data row column count");
  const size_t start = BeginMessage(out, 'D');
  out.WriteInt16(static_cast<int16_t>(column_count));
  return start;
}

bool AppendRowField(Buffer& out, std::string_view bytes, std::string& error) {
  if (!CheckWireLength(bytes.size(), "field length", error)) {
    return false;
  }
  out.WriteInt32(static_cast<int32_t>(bytes.size()));
  out.WriteRaw(bytes);
  return true;
}

bool AppendRowTextFields(Buffer& out, const std::vector<std::string_view>& fields,
                         std::string& error) {
  CheckWireCount(fields.size(), "data row column count");
  const size_t start = out.Size();
  size_t lengths = 0;
  for (const std::string_view field : fields) {
    if (!CheckWireLength(field.size(), "field length", error)) {
      out.Data().resize(start);
      return false;
    }
    lengths += field.size() + 4;
  }
  if (!CheckWireLength(lengths + 6, "message length", error)) {
    out.Data().resize(start);
    return false;
  }
  const size_t message_start = BeginMessage(out, 'D');
  out.WriteInt16(static_cast<int16_t>(fields.size()));
  for (const std::string_view field : fields) {
    out.WriteInt32(static_cast<int32_t>(field.size()));
    out.WriteRaw(field);
  }
  EndMessage(out, message_start);
  return true;
}

void EndMessage(Buffer& out, size_t message_start) {
  const size_t length_offset = message_start + 1;
  const size_t length = out.Size() - length_offset;
  std::string& data = out.Data();
  ::hyleon::common::bytes::WriteBigEndianU32At(data.data(), length_offset,
                                               static_cast<uint32_t>(length));
  std::string error;
  if (!CheckWireLength(length, "message length", error)) {
    out.Data().resize(message_start);
    throw ProtocolError(error);
  }
}

namespace {

void AppendErrorFields(Buffer& out, const ErrorFields& fields) {
  out.WriteByte('S');
  out.WriteCString(fields.severity);
  out.WriteByte('V');
  out.WriteCString(fields.severity);
  out.WriteByte('C');
  out.WriteCString(fields.sqlstate);
  out.WriteByte('M');
  out.WriteCString(fields.message);
  out.WriteByte('\0');
}

void AppendAuthenticationRequest(Buffer& out, int32_t code, std::string_view data) {
  const size_t start = BeginMessage(out, 'R');
  out.WriteInt32(code);
  out.WriteRaw(data);
  EndMessage(out, start);
}

void AppendCopyResponse(Buffer& out, char type, CopyWireFormat format, size_t column_count) {
  CheckWireCount(column_count, "COPY column count");
  const size_t start = BeginMessage(out, type);
  const auto code = static_cast<int16_t>(format);
  out.WriteByte(static_cast<char>(code));
  out.WriteInt16(static_cast<int16_t>(column_count));
  for (size_t i = 0; i < column_count; i++) {
    out.WriteInt16(code);
  }
  EndMessage(out, start);
}

void AppendEmptyMessage(Buffer& out, char type) {
  EndMessage(out, BeginMessage(out, type));
}

void RejectTrailingBytes(const Buffer& buffer, std::string_view message_name) {
  const size_t remaining = buffer.Remaining();
  if (remaining == 0) {
    return;
  }
  throw ProtocolError("unexpected trailing " + std::to_string(remaining) +
                      (remaining == 1 ? " byte" : " bytes") + " in the " +
                      std::string(message_name) + " message");
}

}

QueryMessage ParseQuery(const std::string& payload) {
  Buffer buffer(payload);
  QueryMessage message;
  message.sql = buffer.ReadCString();
  RejectTrailingBytes(buffer, "Query");
  return message;
}

ParseMessage ParseParse(const std::string& payload) {
  Buffer buffer(payload);
  ParseMessage message;
  message.name = buffer.ReadCString();
  message.sql = buffer.ReadCString();
  const int16_t count = buffer.ReadInt16();
  if (count < 0) {
    throw ProtocolError("negative parameter count in Parse");
  }
  message.param_oids.reserve(static_cast<size_t>(count));
  for (int16_t i = 0; i < count; i++) {
    message.param_oids.push_back(static_cast<uint32_t>(buffer.ReadInt32()));
  }
  RejectTrailingBytes(buffer, "Parse");
  return message;
}

BindMessage ParseBind(const std::string& payload) {
  Buffer buffer(payload);
  BindMessage message;
  message.portal = buffer.ReadCString();
  message.statement = buffer.ReadCString();

  const int16_t format_count = buffer.ReadInt16();
  if (format_count < 0) {
    throw ProtocolError("negative format count in Bind");
  }
  message.param_formats.reserve(static_cast<size_t>(format_count));
  for (int16_t i = 0; i < format_count; i++) {
    message.param_formats.push_back(buffer.ReadInt16());
  }

  const int16_t param_count = buffer.ReadInt16();
  if (param_count < 0) {
    throw ProtocolError("negative parameter count in Bind");
  }
  message.params.reserve(static_cast<size_t>(param_count));
  for (int16_t i = 0; i < param_count; i++) {
    ParamValue value;
    if (format_count == 1) {
      value.format = message.param_formats[0];
    } else if (format_count == param_count) {
      value.format = message.param_formats[static_cast<size_t>(i)];
    }
    const int32_t length = buffer.ReadInt32();
    if (length < 0) {
      value.is_null = true;
    } else {
      value.data = buffer.ReadBytes(static_cast<size_t>(length));
    }
    message.params.push_back(std::move(value));
  }

  const int16_t result_format_count = buffer.ReadInt16();
  if (result_format_count < 0) {
    throw ProtocolError("negative result format count in Bind");
  }
  message.result_formats.reserve(static_cast<size_t>(result_format_count));
  for (int16_t i = 0; i < result_format_count; i++) {
    message.result_formats.push_back(buffer.ReadInt16());
  }
  RejectTrailingBytes(buffer, "Bind");
  return message;
}

DescribeMessage ParseDescribe(const std::string& payload) {
  Buffer buffer(payload);
  DescribeMessage message;
  message.target = buffer.ReadByte();
  message.name = buffer.ReadCString();
  if (message.target != 'S' && message.target != 'P') {
    throw ProtocolError("Describe target must be 'S' or 'P'");
  }
  RejectTrailingBytes(buffer, "Describe");
  return message;
}

ExecuteMessage ParseExecute(const std::string& payload) {
  Buffer buffer(payload);
  ExecuteMessage message;
  message.portal = buffer.ReadCString();
  message.max_rows = buffer.ReadInt32();
  RejectTrailingBytes(buffer, "Execute");
  return message;
}

CloseMessage ParseClose(const std::string& payload) {
  Buffer buffer(payload);
  CloseMessage message;
  message.target = buffer.ReadByte();
  message.name = buffer.ReadCString();
  if (message.target != 'S' && message.target != 'P') {
    throw ProtocolError("Close target must be 'S' or 'P'");
  }
  RejectTrailingBytes(buffer, "Close");
  return message;
}

StartupMessage ParseStartup(const std::string& payload) {
  Buffer buffer(payload);
  StartupMessage message;
  message.protocol_version = buffer.ReadInt32();
  bool terminated = false;
  while (!buffer.Empty()) {
    std::string key = buffer.ReadCString();
    if (key.empty()) {
      terminated = true;
      break;
    }
    message.parameters.emplace_back(std::move(key), buffer.ReadCString());
  }
  if (!terminated) {
    throw ProtocolError("startup message payload has no terminating zero byte");
  }
  RejectTrailingBytes(buffer, "Startup");
  return message;
}

std::string StartupMessage::Parameter(const std::string& name) const {
  for (const auto& entry : parameters) {
    if (entry.first == name) {
      return entry.second;
    }
  }
  return {};
}

void AppendAuthenticationOk(Buffer& out) {
  AppendAuthenticationRequest(out, 0, std::string_view());
}

void AppendAuthenticationCleartextPassword(Buffer& out) {
  AppendAuthenticationRequest(out, 3, std::string_view());
}

void AppendAuthenticationMD5Password(Buffer& out, const std::array<uint8_t, 4>& salt) {
  AppendAuthenticationRequest(
      out, 5, std::string_view(duckdb::const_char_ptr_cast(salt.data()), salt.size()));
}

void AppendAuthenticationSASL(Buffer& out, const std::vector<std::string_view>& mechanisms) {
  const size_t start = BeginMessage(out, 'R');
  out.WriteInt32(10);
  for (const std::string_view mechanism : mechanisms) {
    out.WriteRaw(mechanism);
    out.WriteByte('\0');
  }
  out.WriteByte('\0');
  EndMessage(out, start);
}

void AppendAuthenticationSASLContinue(Buffer& out, std::string_view data) {
  AppendAuthenticationRequest(out, 11, data);
}

void AppendAuthenticationSASLFinal(Buffer& out, std::string_view data) {
  AppendAuthenticationRequest(out, 12, data);
}

void AppendParameterStatus(Buffer& out, ParameterStatus parameter) {
  const size_t start = BeginMessage(out, 'S');
  out.WriteCString(parameter.name);
  out.WriteCString(parameter.value);
  EndMessage(out, start);
}

void AppendBackendKeyData(Buffer& out, int32_t process_id, int32_t secret) {
  const size_t start = BeginMessage(out, 'K');
  out.WriteInt32(process_id);
  out.WriteInt32(secret);
  EndMessage(out, start);
}

void AppendReadyForQuery(Buffer& out, char status) {
  const size_t start = BeginMessage(out, 'Z');
  out.WriteByte(status);
  EndMessage(out, start);
}

void AppendRowDescription(Buffer& out, const std::vector<FieldDescription>& fields) {
  CheckWireCount(fields.size(), "row description field count");
  for (const auto& field : fields) {
    if (!IsFormatCode(field.format)) {
      throw ProtocolError("row description has " + UnsupportedFormatCode(field.format));
    }
  }
  const size_t start = BeginMessage(out, 'T');
  out.WriteInt16(static_cast<int16_t>(fields.size()));
  for (const auto& field : fields) {
    out.WriteCString(field.name);
    out.WriteInt32(static_cast<int32_t>(field.table_oid));
    out.WriteInt16(field.column_id);
    out.WriteInt32(static_cast<int32_t>(field.type_oid));
    out.WriteInt16(field.type_size);
    out.WriteInt32(field.type_modifier);
    out.WriteInt16(field.format);
  }
  EndMessage(out, start);
}

void AppendCommandComplete(Buffer& out, std::string_view tag) {
  const size_t start = BeginMessage(out, 'C');
  out.WriteCString(tag);
  EndMessage(out, start);
}

void AppendErrorResponse(Buffer& out, ErrorFields fields) {
  const size_t start = BeginMessage(out, 'E');
  AppendErrorFields(out, fields);
  EndMessage(out, start);
}

void AppendNoticeResponse(Buffer& out, ErrorFields fields) {
  const size_t start = BeginMessage(out, 'N');
  AppendErrorFields(out, fields);
  EndMessage(out, start);
}

void AppendParseComplete(Buffer& out) {
  AppendEmptyMessage(out, '1');
}

void AppendBindComplete(Buffer& out) {
  AppendEmptyMessage(out, '2');
}

void AppendCloseComplete(Buffer& out) {
  AppendEmptyMessage(out, '3');
}

void AppendNoData(Buffer& out) {
  AppendEmptyMessage(out, 'n');
}

void AppendPortalSuspended(Buffer& out) {
  AppendEmptyMessage(out, 's');
}

void AppendCopyOutResponse(Buffer& out, CopyWireFormat format, size_t column_count) {
  AppendCopyResponse(out, 'H', format, column_count);
}

void AppendCopyData(Buffer& out, std::string_view data) {
  const size_t start = BeginMessage(out, 'd');
  out.WriteRaw(data);
  EndMessage(out, start);
}

void AppendCopyDone(Buffer& out) {
  AppendEmptyMessage(out, 'c');
}

void AppendCopyInResponse(Buffer& out, CopyWireFormat format, size_t column_count) {
  AppendCopyResponse(out, 'G', format, column_count);
}

void AppendEmptyQueryResponse(Buffer& out) {
  AppendEmptyMessage(out, 'I');
}

void AppendParameterDescription(Buffer& out, const std::vector<uint32_t>& type_oids) {
  CheckWireCount(type_oids.size(), "parameter count");
  const size_t start = BeginMessage(out, 't');
  out.WriteInt16(static_cast<int16_t>(type_oids.size()));
  for (uint32_t const oid : type_oids) {
    out.WriteInt32(static_cast<int32_t>(oid));
  }
  EndMessage(out, start);
}

}
