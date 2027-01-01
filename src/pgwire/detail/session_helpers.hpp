#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "hyleon/auth/access_control.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/session_identity.hpp"
#include "hyleon/pgwire/statement_text.hpp"

namespace hyleon::pgwire {

using namespace ::hyleon::common;

inline bool CopyFileAccessAllowed(duckdb::ClientContext& context) {
  const auto* identity = ::hyleon::pgwire::FindSessionIdentity(context);
  if (identity == nullptr || identity->admin) {
    return true;
  }
  if (identity->authenticated && identity->role_id <= 0) {
    return true;
  }
  if (!identity->authenticated) {
    return false;
  }
  return ::hyleon::auth::IsSuperuser(context);
}

inline bool IsDdlModifier(std::string_view word) {
  return EqualFold(word, "OR") || EqualFold(word, "REPLACE") || EqualFold(word, "TEMP") ||
         EqualFold(word, "TEMPORARY") || EqualFold(word, "UNLOGGED") || EqualFold(word, "GLOBAL") ||
         EqualFold(word, "LOCAL") || EqualFold(word, "UNIQUE");
}

inline bool IsSessionStatementKeyword(std::string_view keyword) {
  return EqualFold(keyword, "SET") || EqualFold(keyword, "RESET") || EqualFold(keyword, "SHOW") ||
         EqualFold(keyword, "DISCARD");
}

inline std::string SessionVariableTag(const StatementText& text) {
  if (text.FirstIs("DISCARD")) {
    return "DISCARD ALL";
  }
  if (text.FirstIs("SET")) {
    return "SET";
  }
  if (text.FirstIs("RESET")) {
    return "RESET";
  }
  return "SHOW";
}

inline constexpr size_t kFlushThreshold = kMaxPendingReplyBytes;

inline bool ReplyBufferFull(size_t pending_bytes) {
  return pending_bytes >= kMaxPendingReplyBytes;
}

inline int16_t ResultFormatAt(const std::vector<int16_t>& result_formats, size_t column) {
  if (result_formats.empty()) {
    return kFormatText;
  }
  return result_formats.size() == 1 ? result_formats[0] : result_formats[column];
}

inline std::string DeferredMetadataMessage() {
  return "the result columns of this statement are known only when it executes, so it cannot be "
         "described before it runs";
}

inline std::string ResultFormatCountMessage(size_t formats, size_t columns) {
  return "bind message has " + std::to_string(formats) + " result formats but query has " +
         std::to_string(columns) + " columns";
}

inline std::vector<FieldDescription> FieldsWithResultFormats(
    const std::vector<FieldDescription>& fields, const std::vector<int16_t>& result_formats) {
  if (result_formats.empty()) {
    return fields;
  }
  std::vector<FieldDescription> described = fields;
  for (size_t i = 0; i < described.size(); i++) {
    described[i].format = ResultFormatAt(result_formats, i);
  }
  return described;
}

}
