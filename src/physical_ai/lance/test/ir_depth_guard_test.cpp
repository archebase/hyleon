#include "catch.hpp"

#include "duckdb.hpp"
#include "lance_expr_ir.hpp"
#include "physical_ai/test_support/plan_fixture.hpp"
#include "test_support/test_helpers.hpp"

#include <cstdint>
#include <string>
#include <utility>

namespace {

using hyleon::testing::Execute;
using hyleon::testing::ExecuteExpectErrorContaining;
using hyleon::testing::PlanFixture;

using duckdb::InvalidInputException;
using duckdb::LANCE_EXPR_IR_MAX_NESTING_DEPTH;

std::string NestedCast(duckdb::idx_t casts) {
  std::string expression = "id";
  for (duckdb::idx_t i = 0; i < casts; i++) {
    std::string wrapped = "CAST(";
    wrapped += expression;
    wrapped += ((i % 2) == 0) ? " AS VARCHAR)" : " AS BIGINT)";
    expression = std::move(wrapped);
  }
  return expression;
}

}

TEST_CASE("Lance IR depth guard accepts the limit and rejects the level above it",
          "[lance_ir_depth_guard]") {
  REQUIRE_NOTHROW(duckdb::LanceCheckExprIRNestingDepth(LANCE_EXPR_IR_MAX_NESTING_DEPTH, "SET"));
  const int64_t above_limit = static_cast<int64_t>(LANCE_EXPR_IR_MAX_NESTING_DEPTH) + 1;
  bool rejected = false;
  try {
    duckdb::LanceCheckExprIRNestingDepth(above_limit, "SET");
  } catch (const InvalidInputException&) {
    rejected = true;
  }
  REQUIRE(rejected);
}

TEST_CASE("Lance IR depth rejection names the limit", "[lance_ir_depth_guard]") {
  const int64_t above_limit = static_cast<int64_t>(LANCE_EXPR_IR_MAX_NESTING_DEPTH) + 1;
  bool threw = false;
  try {
    duckdb::LanceCheckExprIRNestingDepth(above_limit, "SET");
  } catch (const InvalidInputException& error) {
    threw = true;
    const std::string message = error.what();
    REQUIRE((message.find("nesting depth") != std::string::npos));
    REQUIRE((message.find(std::to_string(LANCE_EXPR_IR_MAX_NESTING_DEPTH)) != std::string::npos));
  }
  REQUIRE(threw);
}

TEST_CASE(
    "Lance UPDATE SET accepts an expression nested at the depth limit and rejects one above it",
    "[lance_ir_depth_guard]") {
  PlanFixture fixture("lance_ir_depth_guard_update");
  fixture.CreateCatalog("ir_depth_db", "CREATE TABLE ir_depth_db.public.t (id BIGINT)");
  Execute(fixture.Db(), "INSERT INTO ir_depth_db.public.t VALUES (1)");

  Execute(fixture.Db(), "UPDATE ir_depth_db.public.t SET id = " +
                            NestedCast(LANCE_EXPR_IR_MAX_NESTING_DEPTH - 1));

  ExecuteExpectErrorContaining(
      fixture.Db(),
      "UPDATE ir_depth_db.public.t SET id = " + NestedCast(LANCE_EXPR_IR_MAX_NESTING_DEPTH + 4) +
          " WHERE id = 1",
      {"nesting depth", std::to_string(LANCE_EXPR_IR_MAX_NESTING_DEPTH)});
}
