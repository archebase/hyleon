#pragma once

#include <cstdint>
#include <memory>

#include "duckdb/catalog/default/default_generator.hpp"

namespace duckdb {
class Catalog;
class SchemaCatalogEntry;
}

namespace hyleon::storage {

using namespace ::duckdb;

struct LanceRegistryCatalog;
struct LanceDirectoryNamespaceConfig;

unique_ptr<DefaultGenerator> CreateLanceRegistryDefaultGenerator(
    Catalog& catalog, SchemaCatalogEntry& schema, duckdb::shared_ptr<LanceRegistryCatalog> registry,
    int64_t schema_id);
unique_ptr<DefaultGenerator> CreateLanceDirectoryDefaultGenerator(
    Catalog& catalog, SchemaCatalogEntry& schema,
    duckdb::shared_ptr<LanceDirectoryNamespaceConfig> ns);

}
