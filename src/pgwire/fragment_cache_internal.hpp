#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "metadata/metadata_store.hpp"
#include "pgwire/catalog_display.hpp"

namespace duckdb {
class ClientContext;
}

namespace hyleon::pgwire {

enum class FragmentCacheWriteOutcome : std::uint8_t { Changed, CacheHit, Conflict, NotFound };

struct FragmentCacheWriteResult {
  FragmentCacheWriteOutcome outcome = FragmentCacheWriteOutcome::Conflict;
  std::vector<FragmentDisplay> fragments;
  std::string json;
  int attempts = 0;
};

FragmentCacheWriteResult WriteFragmentCacheWithCas(
    duckdb::ClientContext& context, hyleon::metadata::MetadataStore& store, int64_t table_id,
    int64_t expected_fragments_version, const std::string& fragments_json,
    int64_t fragments_version, const std::vector<FragmentDisplay>& fragments);

}
