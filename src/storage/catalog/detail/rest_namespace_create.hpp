#pragma once

#include <functional>
#include <string>
#include <vector>

#include "hyleon/storage/lance_storage.hpp"

namespace hyleon::storage {

struct LanceRestNamespaceCreateInput {
  std::string namespace_id;
  std::string delimiter;
  std::string leaf_id;
  std::string table_id;
};

struct LanceRestNamespaceCreatedTable {
  std::string table_id;
  std::string location;
  std::vector<std::string> option_keys;
  std::vector<std::string> option_values;
};

LanceRestNamespaceCreatedTable LanceCreateRestNamespaceTable(
    const LanceRestNamespaceCreateInput& input,
    const std::function<bool(const std::string&, LanceNamespaceTableDescription&)>& create);

}  // namespace hyleon::storage
