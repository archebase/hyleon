#include "duckdb/hyleon/storage/lance/sql/resolver.hpp"

#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_metadata.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::storage::lance::sql {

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
