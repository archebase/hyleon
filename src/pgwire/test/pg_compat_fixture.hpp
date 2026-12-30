#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/hyleon_extension.hpp"

#include "hyleon/common/detail/internal_catalog.hpp"
#include "hyleon/pgwire/catalog_compat.hpp"
#include "hyleon/pgwire/catalog_display.hpp"
#include "hyleon/pgwire/pg_compat.hpp"
#include "hyleon/pgwire/session.hpp"
#include "pgwire_test_support.hpp"
using namespace ::hyleon::common::detail;
using namespace ::hyleon::pgwire;

namespace hyleon::testing {

inline std::string Rewrite(const std::string& sql) {
  return RewritePostgresSql(sql, RewriteScope{"hyleon"});
}

inline std::string Rewrite(const std::string& sql, const RewriteScope& scope,
                           SqlRewriteErrorOutlet failure) {
  return RewritePostgresSql(sql, scope, failure);
}

inline duckdb::unique_ptr<duckdb::QueryResult> Query(duckdb::Connection& connection,
                                                     const std::string& sql) {
  const auto rewritten = ::hyleon::common::detail::QualifyHelperSql(Rewrite(sql));
  auto result = connection.Query(rewritten);
  std::string detail;
  if (result == nullptr) {
    detail = "the query returned no result";
  } else if (result->HasError()) {
    detail = result->GetError();
  }
  INFO(rewritten);
  INFO(detail);
  REQUIRE((result != nullptr && !result->HasError()));
  return result;
}

struct CatalogCompatFixture {
  duckdb::DBConfig config;
  duckdb::shared_ptr<duckdb::DuckDB> database;
  duckdb::Connection connection;

  CatalogCompatFixture()
      : database(duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr, TwoThreads(config))),
        connection(*database) {
    database->LoadStaticExtension<duckdb::HyleonExtension>();
    ::hyleon::pgwire::SetCatalogDisplaySource(nullptr);
    auto grammar = connection.Query("SET active_grammar_extensions = ['hyleon']");
    REQUIRE((grammar != nullptr && !grammar->HasError()));
    std::string error;
    const bool installed = InstallCatalogCompatibility(connection, "hyleon", error);
    INFO(error);
    REQUIRE(installed);
  }

  static duckdb::DBConfig* TwoThreads(duckdb::DBConfig& target) {
    target.options.maximum_threads = 2;
    return &target;
  }
};

struct CatalogSessionFixture {
  struct Peer {
    RecordingSink sink;
    std::unique_ptr<Session> session;
  };

  duckdb::shared_ptr<duckdb::DuckDB> database = duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr);
  duckdb::Connection connection{*database};
  std::vector<std::unique_ptr<Peer>> peers;

  CatalogSessionFixture() {
    Query(connection, "ATTACH ':memory:' AS hyleon");
  }

  Peer& Open(const std::string& application_name) {
    auto peer = std::make_unique<Peer>();
    peer->session =
        StartSession(database, SessionOptionsFor("hyleon"), application_name, peer->sink);
    REQUIRE((peer->session != nullptr));
    peers.push_back(std::move(peer));
    return *peers.back();
  }
};

}