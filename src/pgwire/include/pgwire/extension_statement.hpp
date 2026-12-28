#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "pgwire/protocol.hpp"

namespace hyleon::pgwire {

struct ExtensionStatementInfo {
  bool handled = false;
  bool returns_rows = false;
  std::vector<FieldDescription> fields;
  std::string command_tag;
};

struct ExtensionStatementOutcome {
  bool ok = true;
  std::string sqlstate;
  std::string message;
  bool returns_rows = false;
  std::vector<FieldDescription> fields;
  std::vector<std::vector<std::string>> rows;
  std::string command_tag;
};

class ExtensionStatementHandler {
public:
  ExtensionStatementHandler() = default;
  virtual ~ExtensionStatementHandler() = default;
  ExtensionStatementHandler(const ExtensionStatementHandler&) = delete;
  ExtensionStatementHandler& operator=(const ExtensionStatementHandler&) = delete;
  ExtensionStatementHandler(ExtensionStatementHandler&&) = delete;
  ExtensionStatementHandler& operator=(ExtensionStatementHandler&&) = delete;

  virtual ExtensionStatementInfo Inspect(std::string_view sql) const = 0;
  virtual ExtensionStatementOutcome Execute(std::string_view sql, std::string_view catalog) = 0;
};

}
