#include "hyleon/sql/functions/function_statements.hpp"
#include "hyleon/extension/positional_arguments.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <exception>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
#include "hyleon/extension/session_option.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/metadata_write_policy.hpp"
#include "hyleon/pgwire/server_diagnostics.hpp"
#include "hyleon/sql/functions/function_type_list.hpp"
#include "hyleon/sql/functions/library_path.hpp"
#include "hyleon/sql/parser/parser_extension_plan.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"
using namespace ::duckdb;
using namespace hyleon::storage;
using namespace hyleon::extension;
using namespace ::hyleon::common;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;

namespace hyleon::sql {

ParserExtensionPlanResult HyleonFunctionPlan([[maybe_unused]] ParserExtensionInfo* info,
                                             [[maybe_unused]] ClientContext& context,
                                             unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<HyleonFunctionParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("HyleonFunctionPlan received unexpected parse data");
  }
  ParserExtensionPlanResult result;
  if (parse_data->drop) {
    result.function = HyleonDropFunctionTableFunction();
    result.parameters = {Value(parse_data->name), Value::BOOLEAN(parse_data->if_exists)};
    return result;
  }
  if (!parse_data->catalog.empty() || !parse_data->schema.empty()) {
    throw BinderException(
        "a function is declared for the whole instance, so it has no catalog or schema: name it as "
        "%s",
        parse_data->name);
  }
  if (parse_data->symbol != parse_data->name) {
    throw BinderException(
        "the function has to be named the way the library registers it: %s registers %s, so "
        "declare "
        "%s",
        parse_data->library, parse_data->symbol, parse_data->symbol);
  }
  result.function = HyleonCreateFunctionTableFunction();
  result.parameters = {Value(parse_data->name),
                       Value(parse_data->argument_types),
                       Value(parse_data->return_type),
                       Value(parse_data->library),
                       Value(parse_data->symbol),
                       Value::BOOLEAN(parse_data->or_replace),
                       Value::BOOLEAN(parse_data->if_not_exists)};
  return result;
}

unique_ptr<ParserExtensionParseData> HyleonFunctionParseData::Copy() const {
  auto copy = make_uniq<HyleonFunctionParseData>();
  copy->drop = drop;
  copy->or_replace = or_replace;
  copy->if_not_exists = if_not_exists;
  copy->if_exists = if_exists;
  copy->catalog = catalog;
  copy->schema = schema;
  copy->name = name;
  copy->argument_types = argument_types;
  copy->return_type = return_type;
  copy->library = library;
  copy->symbol = symbol;
  return copy;
}

std::string HyleonFunctionParseData::ToString() const {
  return (drop ? "DROP FUNCTION " : "CREATE FUNCTION ") + name;
}

ParserExtension HyleonFunctionParserExtension() {
  return hyleon::sql::StatementParserExtension(HyleonFunctionPlan);
}

void InitializeHyleonFunctionPlan() {
  hyleon::sql::InstallStatementParserExtension(
      hyleon::sql::StatementParserExtension(HyleonFunctionPlan), HyleonFunctionPlan);
}

}
