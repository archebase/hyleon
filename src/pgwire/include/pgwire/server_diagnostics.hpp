#pragma once

#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace hyleon::pgwire {

inline constexpr std::string_view kServerDiagnosticPrefix = "hyleon-server: ";

inline void EmitServerDiagnostic(std::string_view message) {
  std::cerr << kServerDiagnosticPrefix << message << '\n';
}

template <typename... Parts>
void LogServerDiagnostic(const Parts&... parts) {
  std::ostringstream line;
  (line << ... << parts);
  EmitServerDiagnostic(line.str());
}

}
