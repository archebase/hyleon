#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"

#include "catch.hpp"
#include "hyleon/testing/plan_assertions.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"
namespace duckdb::hyleon::operators::explain {}
using namespace duckdb::hyleon::operators::explain;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::testing;

namespace hyleon::testing {

inline std::string Scalar(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  if (result->HasError()) {
    FAIL("query failed: " << sql << ": " << result->GetError());
  }
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->ColumnCount() == 1));
  return result->Collection().GetValue(0, 0).ToString();
}

inline std::string QueryError(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  if (!result->HasError()) {
    while (result->Fetch()) {
    }
  }
  if (!result->HasError()) {
    return {};
  }
  return result->GetError();
}

inline void RequireRefused(duckdb::Connection& connection, const std::string& sql,
                           std::string_view fragment) {
  auto result = connection.Query(sql);
  INFO("statement: " << sql);
  INFO("error: " << (result->HasError() ? result->GetError() : "none"));
  REQUIRE((result->HasError()));
  REQUIRE((result->GetError().find(fragment) != std::string::npos));
}

inline std::string EnableMemWal(PlanFixture& fixture, const std::string& table) {
  auto result = fixture.Db().Query("ALTER TABLE " + table + " ENABLE MEM_WAL");
  REQUIRE((result != nullptr));
  return result->HasError() ? result->GetError() : std::string();
}

inline int64_t GlobCount(duckdb::Connection& connection, const std::string& pattern) {
  return ScalarCount(connection, "SELECT count(*) FROM glob(" + SqlLiteral(pattern) + ")");
}

inline void ExecuteSql(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  REQUIRE((result != nullptr));
  REQUIRE((!result->HasError()));
}

}
