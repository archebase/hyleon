#pragma once

#include "hyleon/metadata/metadata_types.hpp"

#include <cstdint>
#include <vector>

namespace hyleon::metadata {

inline std::vector<int64_t> CatalogIds(const CatalogTree& tree) {
  std::vector<int64_t> ids;
  ids.reserve(tree.catalogs.size());
  for (const auto& catalog : tree.catalogs) {
    ids.push_back(catalog.id);
  }
  return ids;
}

}
