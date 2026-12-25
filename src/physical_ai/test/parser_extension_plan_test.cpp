#include "catch.hpp"

#include "parser_extension_plan.hpp"

namespace {

using duckdb::ClientContext;
using duckdb::ParserExtensionInfo;
using duckdb::ParserExtensionParseData;
using duckdb::ParserExtensionPlanResult;
using duckdb::unique_ptr;
using duckdb::physical_ai::InstallStatementParserExtension;
using duckdb::physical_ai::StatementParserExtension;

ParserExtensionPlanResult FirstPlan(
    [[maybe_unused]] ParserExtensionInfo* info, [[maybe_unused]] ClientContext& context,
    [[maybe_unused]] unique_ptr<ParserExtensionParseData> parse_data) {
  return {};
}

ParserExtensionPlanResult SecondPlan(
    [[maybe_unused]] ParserExtensionInfo* info, [[maybe_unused]] ClientContext& context,
    [[maybe_unused]] unique_ptr<ParserExtensionParseData> parse_data) {
  return {};
}

}

TEST_CASE("StatementParserExtension keeps one extension per plan function",
          "[parser_extension_plan]") {
  auto& first = StatementParserExtension(FirstPlan);
  auto& again = StatementParserExtension(FirstPlan);
  auto& other = StatementParserExtension(SecondPlan);
  REQUIRE((&first == &again));
  REQUIRE((&first != &other));
}

TEST_CASE("Installing a plan function leaves the extension able to plan",
          "[parser_extension_plan]") {
  auto& extension = StatementParserExtension(SecondPlan);
  InstallStatementParserExtension(extension, SecondPlan);
  REQUIRE((extension.plan_function == SecondPlan));
  REQUIRE((extension.parser_info != nullptr));
}

TEST_CASE("Reinstalling a plan function builds a fresh parser info", "[parser_extension_plan]") {
  auto& extension = StatementParserExtension(FirstPlan);
  InstallStatementParserExtension(extension, FirstPlan);
  const auto info = extension.parser_info;
  REQUIRE((info != nullptr));
  InstallStatementParserExtension(extension, FirstPlan);
  REQUIRE((extension.plan_function == FirstPlan));
  REQUIRE((extension.parser_info != nullptr));
  REQUIRE((extension.parser_info != info));
}
