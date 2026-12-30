#pragma once

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"

namespace hyleon::pgwire {

void InstallPgSystemViews(duckdb::CatalogTransaction transaction,
                          duckdb::SchemaCatalogEntry& pg_schema,
                          duckdb::SchemaCatalogEntry& information_schema);

}
