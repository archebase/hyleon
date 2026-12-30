#pragma once

#include <string>
#include <string_view>

namespace hyleon::common::text {

inline void AppendQuoteDoubled(std::string_view body, char quote, std::string& out) {
  out.push_back(quote);
  for (const char ch : body) {
    if (ch == quote) {
      out.push_back(quote);
    }
    out.push_back(ch);
  }
  out.push_back(quote);
}

inline std::string QuoteDoubled(std::string_view body, char quote) {
  std::string quoted;
  AppendQuoteDoubled(body, quote, quoted);
  return quoted;
}

inline std::string QuoteDoubleQuoted(std::string_view body) {
  return QuoteDoubled(body, '"');
}

inline void AppendDoubleQuoted(std::string_view body, std::string& out) {
  AppendQuoteDoubled(body, '"', out);
}

}
