#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/pgwire/catalog_display.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

enum class FragmentCacheWriteOutcome : std::uint8_t { Changed, CacheHit, Conflict, NotFound };

struct FragmentCacheWriteResult {
  FragmentCacheWriteOutcome outcome = FragmentCacheWriteOutcome::Conflict;
  std::vector<::hyleon::pgwire::FragmentDisplay> fragments;
  std::string json;
  int attempts = 0;
};

FragmentCacheWriteResult WriteFragmentCacheWithCas(
    duckdb::ClientContext& context, ::hyleon::metadata::MetadataStore& store, int64_t table_id,
    int64_t expected_fragments_version, const std::string& fragments_json,
    int64_t fragments_version, const std::vector<::hyleon::pgwire::FragmentDisplay>& fragments);

}
