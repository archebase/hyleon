#include "hyleon/storage/sql/resolver.hpp"

#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
using namespace ::duckdb;
namespace hyleon::storage {}
using namespace hyleon::storage;
namespace hyleon::storage {}
using namespace hyleon::storage;
using namespace hyleon::storage;

namespace hyleon::storage {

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
