#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/copy.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

using namespace ::hyleon::common::text;

namespace hyleon::pgwire {

namespace {

bool IsCsvFormat(const std::string& format) {
  return EqualFold(format, "csv");
}

bool HasCsvName(const std::string& path) {
  const std::string name = FoldAscii(path);
  return duckdb::StringUtil::EndsWith(name, ".csv") ||
         duckdb::StringUtil::EndsWith(name, ".csv.gz") ||
         duckdb::StringUtil::EndsWith(name, ".csv.zst");
}

}

bool ResolvedCopyFormatIsCsv(const CopySyntax& syntax) {
  std::string format;
  for (const ParsedOption& option : syntax.options) {
    if (option.name == "format") {
      format = option.value;
      continue;
    }
    if (!syntax.parenthesized && (option.name == "csv" || option.name == "text")) {
      format = option.name;
    }
  }
  return format.empty() ? HasCsvName(syntax.statement.path) : IsCsvFormat(format);
}

bool RebuildableCopyOption(const ParsedOption& option, CopyDirection direction) {
  const bool formats = option.name == "format" || option.name == "csv" || option.name == "text";
  const bool same_name =
      option.name == "delimiter" || option.name == "quote" || option.name == "escape";
  if (!formats && !same_name && option.name != "null" && option.name != "encoding") {
    return false;
  }
  return option.name != "encoding" || direction == CopyDirection::FromFile;
}

std::string RebuiltCopyOption(const ParsedOption& option) {
  if (option.name == "format" || option.name == "csv" || option.name == "text") {
    const std::string& value = option.name == "format" ? option.value : option.name;
    return "FORMAT " + duckdb::SQLString::ToString(value);
  }
  static constexpr std::array<std::pair<const char*, const char*>, 5> kPrefixed = {
      std::pair{"delimiter", "DELIMITER "}, std::pair{"quote", "QUOTE "},
      std::pair{"escape", "ESCAPE "},       std::pair{"null", "NULL "},
      std::pair{"encoding", "ENCODING "},
  };
  std::string rebuilt;
  for (const auto& [name, prefix] : kPrefixed) {
    if (option.name == name) {
      rebuilt += prefix;
      break;
    }
  }
  return rebuilt + duckdb::SQLString::ToString(option.value);
}

std::optional<std::string> RewriteFileCopyHeaderDefault(std::string_view sql,
                                                        const CopySyntax& syntax) {
  if (!syntax.accepted) {
    return std::nullopt;
  }
  const CopyRequest& statement = syntax.statement;
  if (statement.direction != CopyDirection::ToFile &&
      statement.direction != CopyDirection::FromFile) {
    return std::nullopt;
  }
  if (syntax.header_explicit) {
    return std::nullopt;
  }
  const bool csv = ResolvedCopyFormatIsCsv(syntax);
  if (!csv) {
    return std::nullopt;
  }
  if (syntax.parenthesized) {
    std::string rewritten(sql.substr(0, syntax.options_end));
    if (!syntax.options.empty()) {
      rewritten += ", ";
    }
    rewritten += "HEADER false";
    rewritten.append(sql.substr(syntax.options_end));
    return rewritten;
  }
  const size_t text_end = TrimmedEnd(sql, syntax.options_at);
  const std::string before(sql.substr(0, text_end));
  if (syntax.options.empty()) {
    std::string rewritten = before;
    rewritten += " (HEADER false)";
    rewritten.append(sql.substr(syntax.options_at));
    return rewritten;
  }
  std::string rebuilt;
  for (const ParsedOption& option : syntax.options) {
    if (!RebuildableCopyOption(option, statement.direction)) {
      return std::nullopt;
    }
    if (!rebuilt.empty()) {
      rebuilt += ", ";
    }
    rebuilt += RebuiltCopyOption(option);
  }
  rebuilt += ", HEADER false";
  return before + " (" + rebuilt + ")";
}

}
