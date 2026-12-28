#pragma once

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"

#include "hyleon_server/config.hpp"
#include "hyleon_server/startup.hpp"
#include "metadata/metadata_store.hpp"

namespace hyleon::server {

struct EngineRuntime {
  duckdb::shared_ptr<duckdb::DuckDB> database;
  std::unique_ptr<metadata::MetadataStore> store;
  std::vector<metadata::CatalogInfo> attached;
  std::vector<std::string> unserved;
  FunctionRestore functions;
  std::string session_catalog;
};

class EngineStartupError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

EngineRuntime StartEngine(ServerConfig& config, bool adopt_configured_catalogs);

std::unique_ptr<duckdb::Connection> OpenSessionConnection(const EngineRuntime& runtime,
                                                          const ServerConfig& config,
                                                          std::string_view catalog = {});

std::vector<std::string> ListRegisteredTables(metadata::MetadataStore& store,
                                              const std::string& catalog_name);

}
