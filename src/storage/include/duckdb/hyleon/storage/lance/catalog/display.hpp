#pragma once

#include <memory>

#include "hyleon/pgwire/catalog_display.hpp"

namespace duckdb::hyleon::storage::lance::catalog {

std::shared_ptr<::hyleon::pgwire::CatalogDisplaySource> CreateMetadataCatalogDisplaySource();

}
