#include "lance_resolver.hpp"

#include "lance_common.hpp"
#include "lance_table_entry.hpp"

namespace duckdb {

string ResolveLanceDatasetUri(ClientContext& context, const Value& input,
                              const string& function_name) {
  if (input.IsNull()) {
    throw InvalidInputException(function_name + " requires a non-null dataset path or table name");
  }
  auto input_str = input.GetValue<string>();
  if (input_str.empty()) {
    throw InvalidInputException(function_name + " requires a non-empty dataset path or table name");
  }

  if (auto* table = TryResolveLanceTableEntry(context, input_str)) {
    return table->DatasetUri();
  }
  return input_str;
}

}
