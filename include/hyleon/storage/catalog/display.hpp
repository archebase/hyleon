#pragma once

#include <memory>

#include "hyleon/pgwire/catalog_display.hpp"

namespace hyleon::storage {

std::shared_ptr<::hyleon::pgwire::CatalogDisplaySource> CreateMetadataCatalogDisplaySource();

}
