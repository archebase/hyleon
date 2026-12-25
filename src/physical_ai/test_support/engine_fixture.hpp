#pragma once

#include <memory>

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"

#include "physical_ai_extension.hpp"

namespace hyleon::testing {

class EngineFixture {
public:
  EngineFixture();

  duckdb::DuckDB& Engine();

  duckdb::Connection& Session();

  duckdb::Connection& GlobalSession();

private:
  duckdb::DuckDB engine;
  std::unique_ptr<duckdb::Connection> global;
  std::unique_ptr<duckdb::Connection> session;
};

inline EngineFixture::EngineFixture() : engine(nullptr) {
  engine.LoadStaticExtension<duckdb::PhysicalAiExtension>();
  global = std::make_unique<duckdb::Connection>(engine);
  session = std::make_unique<duckdb::Connection>(engine);
}

inline duckdb::DuckDB& EngineFixture::Engine() {
  return engine;
}

inline duckdb::Connection& EngineFixture::Session() {
  return *session;
}

inline duckdb::Connection& EngineFixture::GlobalSession() {
  return *global;
}

}
