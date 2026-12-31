#pragma once

#include "hyleon/metadata/metadata_store.hpp"

#include <memory>

namespace hyleon::metadata {

std::unique_ptr<MetadataStore> CreateDuckdbMetadataStore(const MetadataConfig& config);
std::unique_ptr<MetadataStore> CreatePostgresMetadataStore(const MetadataConfig& config);

}
