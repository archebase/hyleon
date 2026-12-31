#pragma once

#include <memory>

#include "hyleon/pgwire/catalog_display.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

std::shared_ptr<::hyleon::pgwire::CatalogDisplaySource> CreateMetadataCatalogDisplaySource();

}
