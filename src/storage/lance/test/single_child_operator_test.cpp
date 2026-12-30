#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/common/enums/logical_operator_type.hpp"
#include "duckdb/hyleon/operators/lance/expr_ir.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <memory>
#include <string>
namespace duckdb::hyleon::operators::lance {}
using namespace duckdb::hyleon::operators::lance;
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;

namespace {

using duckdb::InternalException;
using duckdb::LogicalFilter;
using duckdb::LogicalOperator;
using duckdb::LogicalOperatorType;
using duckdb::LogicalProjection;
using duckdb::TableIndex;
using duckdb::unique_ptr;

}

TEST_CASE("A single child operator returns the child it carries", "[lance_single_child_operator]") {
  LogicalFilter parent;
  parent.children.push_back(std::make_unique<LogicalFilter>());
  LogicalOperator& child = LanceSingleChildOperator(parent, "the parent has no child");
  REQUIRE((child.type == LogicalOperatorType::LOGICAL_FILTER));
  REQUIRE((&child == parent.children[0].get()));
}

TEST_CASE("An operator without a child throws the message its caller names",
          "[lance_single_child_operator]") {
  LogicalFilter empty;
  try {
    LanceSingleChildOperator(empty, "Lance UPDATE projection has no child");
    FAIL("an operator without a child has to throw");
  } catch (const InternalException& error) {
    REQUIRE((std::string(error.what()).find("Lance UPDATE projection has no child") !=
             std::string::npos));
  }

  LogicalProjection null_child(TableIndex(0), {});
  null_child.children.push_back(unique_ptr<LogicalOperator>());
  bool threw = false;
  try {
    LanceSingleChildOperator(null_child, "Lance UPDATE projection has no child");
  } catch (const InternalException& error) {
    threw = true;
    REQUIRE((std::string(error.what()).find("Lance UPDATE projection has no child") !=
             std::string::npos));
  }
  REQUIRE(threw);
}

TEST_CASE("A const operator returns its single child without copying it",
          "[lance_single_child_operator]") {
  LogicalFilter parent;
  parent.children.push_back(std::make_unique<LogicalFilter>());
  const LogicalFilter& const_parent = parent;
  const LogicalOperator& child = LanceSingleChildOperator(const_parent, "the parent has no child");
  REQUIRE((&child == parent.children[0].get()));
}
