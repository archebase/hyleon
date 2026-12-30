#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "hyleon/common/text/hex.hpp"
#include "hyleon/common/text/sql_quote.hpp"
#include "hyleon/common/text/utf8.hpp"
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {

enum class BackslashEscapeSyntax : std::uint8_t {
  CopyData,
  SqlString,
};

enum class SqlLiteralKind : std::uint8_t {
  String,
  Identifier,
};

inline bool ReadFixedHexDigits(std::string_view input, size_t& pos, size_t digits,
                               uint32_t& decoded) {
  if (pos + digits > input.size()) {
    return false;
  }
  uint32_t value = 0;
  for (size_t i = 0; i < digits; i++) {
    const int digit = HexDigitValue(input[pos + i]);
    if (digit < 0) {
      return false;
    }
    value = value * 16U + static_cast<uint32_t>(digit);
  }
  pos += digits;
  decoded = value;
  return true;
}

inline bool DecodeUnicodeEscape(std::string_view input, size_t& pos, bool wide, std::string& out) {
  uint32_t code_point = 0;
  if (!ReadFixedHexDigits(input, pos, wide ? 8 : 4, code_point)) {
    return false;
  }
  if (code_point >= 0xDC00 && code_point <= 0xDFFF) {
    return false;
  }
  if (code_point >= 0xD800 && code_point <= 0xDBFF) {
    if (wide) {
      return false;
    }
    size_t low_pos = pos;
    uint32_t low = 0;
    if (low_pos + 2 <= input.size() && input[low_pos] == '\\' && input[low_pos + 1] == 'u') {
      low_pos += 2;
      if (ReadFixedHexDigits(input, low_pos, 4, low) && low >= 0xDC00 && low <= 0xDFFF) {
        pos = low_pos;
        const uint32_t combined = 0x10000U + ((code_point - 0xD800U) << 10U) + (low - 0xDC00U);
        return AppendUtf8CodePoint(combined, out);
      }
    }
    return false;
  }
  return AppendUtf8CodePoint(code_point, out);
}

inline bool DecodeBackslashEscape(std::string_view input, size_t& pos, char escaped,
                                  BackslashEscapeSyntax syntax, std::string& out) {
  const bool sql = syntax == BackslashEscapeSyntax::SqlString;
  switch (escaped) {
    case 'b':
      out.push_back('\b');
      return true;
    case 'f':
      out.push_back('\f');
      return true;
    case 'n':
      out.push_back('\n');
      return true;
    case 'r':
      out.push_back('\r');
      return true;
    case 't':
      out.push_back('\t');
      return true;
    case 'v':
      out.push_back('\v');
      return true;
    case 'x':
    case 'X': {
      if (escaped == 'X' && sql) {
        break;
      }
      int decoded = 0;
      size_t digits = 0;
      while (digits < 2 && pos < input.size() && IsHexDigit(input[pos])) {
        decoded = decoded * 16 + HexDigitValue(input[pos]);
        pos++;
        digits++;
      }
      if (digits == 0) {
        if (!sql) {
          return false;
        }
        break;
      }
      out.push_back(static_cast<char>(decoded));
      return true;
    }
    case 'u':
    case 'U':
      if (!sql) {
        break;
      }
      return DecodeUnicodeEscape(input, pos, escaped == 'U', out);
    default:
      break;
  }
  if (escaped >= '0' && escaped <= '7') {
    int decoded = escaped - '0';
    size_t digits = 1;
    while (digits < 3 && pos < input.size() && input[pos] >= '0' && input[pos] <= '7') {
      decoded = decoded * 8 + (input[pos] - '0');
      pos++;
      digits++;
    }
    out.push_back(static_cast<char>(decoded));
    return true;
  }
  out.push_back(escaped);
  return true;
}

inline void AppendQuoteFolded(std::string_view body, char quote, std::string& out) {
  for (size_t index = 0; index < body.size(); index++) {
    if (body[index] == quote && index + 1 < body.size() && body[index + 1] == quote) {
      out.push_back(quote);
      index++;
      continue;
    }
    out.push_back(body[index]);
  }
}

inline bool IsExtendedStringLiteral(std::string_view text) {
  return text.size() >= 2 && (text.front() == 'E' || text.front() == 'e') && text[1] == '\'';
}

inline bool IsQuotedSqlString(std::string_view text) {
  if (text.size() < 2 || text.back() != '\'') {
    return false;
  }
  return text.front() == '\'' || IsExtendedStringLiteral(text);
}

inline bool DecodeSqlLiteral(std::string_view input, SqlLiteralKind kind, std::string& out) {
  std::string_view text = input;
  bool extended = false;
  if (kind == SqlLiteralKind::String && IsExtendedStringLiteral(text)) {
    text.remove_prefix(1);
    extended = true;
  }
  if (text.empty() || (text.front() != '\'' && text.front() != '"')) {
    out.append(text);
    return true;
  }
  const char quote = text.front();
  if (kind == SqlLiteralKind::Identifier && quote != '"') {
    out.append(text);
    return true;
  }
  const bool terminated = text.size() >= 2 && text.back() == quote;
  const std::string_view body = terminated ? text.substr(1, text.size() - 2) : text.substr(1);
  if (!extended) {
    AppendQuoteFolded(body, quote, out);
    return true;
  }
  size_t index = 0;
  while (index < body.size()) {
    const char current = body[index];
    if (current == '\'' && index + 1 < body.size() && body[index + 1] == '\'') {
      out.push_back('\'');
      index += 2;
      continue;
    }
    if (current != '\\') {
      out.push_back(current);
      index++;
      continue;
    }
    index++;
    if (index >= body.size()) {
      out.push_back('\\');
      break;
    }
    const char escaped = body[index];
    index++;
    if (!DecodeBackslashEscape(body, index, escaped, BackslashEscapeSyntax::SqlString, out)) {
      return false;
    }
  }
  return true;
}

inline void AppendQuotedIdentifier(std::string_view name, std::string& out) {
  std::string identifier;
  (void)DecodeSqlLiteral(name, SqlLiteralKind::Identifier, identifier);
  AppendDoubleQuoted(identifier, out);
}

inline void AppendCopyQuotedField(std::string_view value, std::string& out) {
  out.push_back('"');
  if (!value.empty() && value.front() == '"') {
    const bool terminated = value.size() >= 2 && value.back() == '"';
    const std::string_view body = terminated ? value.substr(1, value.size() - 2) : value.substr(1);
    for (size_t index = 0; index < body.size(); index++) {
      if (body[index] == '"' && index + 1 < body.size() && body[index + 1] == '"') {
        out.push_back('"');
        out.push_back('"');
        index++;
        continue;
      }
      if (body[index] == '"') {
        out.push_back('"');
      }
      out.push_back(body[index]);
    }
  } else {
    for (const char ch : value) {
      if (ch == '"') {
        out.push_back('"');
      }
      out.push_back(ch);
    }
  }
  out.push_back('"');
}

}
