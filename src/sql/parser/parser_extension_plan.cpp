#include "hyleon/sql/parser/parser_extension_plan.hpp"

#include <unordered_map>

using namespace ::duckdb;

namespace hyleon::sql {

ParserExtension& StatementParserExtension(plan_function_t plan_function) {
  static std::unordered_map<plan_function_t, unique_ptr<ParserExtension>> extensions;
  auto& extension = extensions[plan_function];
  if (!extension) {
    extension = make_uniq<ParserExtension>();
  }
  return *extension;
}

void InstallStatementParserExtension(ParserExtension& extension, plan_function_t plan_function) {
  extension.plan_function = plan_function;
  extension.parser_info = make_shared_ptr<ParserExtensionInfo>();
}

}
