#include "catch.hpp"

#include "duckdb/parser/qualified_name.hpp"
#include "lance_common.hpp"
#include "physical_ai/test_support/plan_fixture.hpp"
#include "test_support/test_helpers.hpp"

#include <string>

namespace {

using duckdb::Identifier;
using duckdb::LANCE_DEFAULT_SCHEMA;
using duckdb::LanceDefaultCatalogName;
using duckdb::LanceDefaultSchemaName;
using duckdb::LanceQualifiedNameText;
using duckdb::LanceQualifyTableName;
using duckdb::QualifiedName;
using hyleon::testing::Execute;
using hyleon::testing::PlanFixture;
using hyleon::testing::SqlLiteral;

}

TEST_CASE("a qualified name renders as catalog schema table text", "[lance_table_name]") {
  const QualifiedName name(Identifier("hyleon"), Identifier("public"), Identifier("events"));
  REQUIRE((LanceQualifiedNameText(name) == "hyleon.public.events"));
}

TEST_CASE("the session default catalog names the catalog unqualified statements target",
          "[lance_table_name]") {
  PlanFixture fixture("lance_table_name_default_catalog");
  auto& context = *fixture.Db().context;
  context.RunFunctionInTransaction(
      [&]() { REQUIRE((LanceDefaultCatalogName(context) == "memory")); });
}

TEST_CASE("a qualified name takes the default catalog and schema from the session",
          "[lance_table_name]") {
  PlanFixture fixture("lance_table_name_qualify");
  Execute(fixture.Db(), "SET schema = 'main'");
  auto& context = *fixture.Db().context;
  context.RunFunctionInTransaction([&]() {
    const auto bare = LanceQualifyTableName(context, QualifiedName(Identifier("events")));
    REQUIRE((bare.Catalog().GetIdentifierName() == "memory"));
    REQUIRE((bare.Schema().GetIdentifierName() == "main"));
    REQUIRE((LanceQualifiedNameText(bare) == "memory.main.events"));

    const auto schema_only = LanceQualifyTableName(context, QualifiedName::Parse("other.events"));
    REQUIRE((schema_only.Catalog().GetIdentifierName() == "memory"));
    REQUIRE((schema_only.Schema().GetIdentifierName() == "other"));
    REQUIRE((LanceQualifiedNameText(schema_only) == "memory.other.events"));

    const auto qualified = LanceQualifyTableName(
        context, QualifiedName(Identifier("lake"), Identifier("other"), Identifier("events")));
    REQUIRE((qualified.Catalog().GetIdentifierName() == "lake"));
    REQUIRE((qualified.Schema().GetIdentifierName() == "other"));
    REQUIRE((LanceQualifiedNameText(qualified) == "lake.other.events"));
  });
}

TEST_CASE("an attached Lance catalog resolves its default schema to the Lance default",
          "[lance_table_name]") {
  PlanFixture fixture("lance_table_name_default_schema");
  Execute(fixture.Db(), "ATTACH " + SqlLiteral(fixture.Path("lake")) + " AS lake (TYPE LANCE)");
  auto& context = *fixture.Db().context;
  context.RunFunctionInTransaction([&]() {
    REQUIRE((LanceDefaultSchemaName(context, "lake") == std::string(LANCE_DEFAULT_SCHEMA)));
    REQUIRE((LanceDefaultSchemaName(context, "memory") == "main"));
  });
}

TEST_CASE("a bare table name takes the schema the session search path names",
          "[lance_table_name]") {
  PlanFixture fixture("lance_table_name_search_path_schema");
  Execute(fixture.Db(), "CREATE SCHEMA other");
  Execute(fixture.Db(), "SET schema = 'other'");
  auto& context = *fixture.Db().context;
  context.RunFunctionInTransaction([&]() {
    const auto bare = LanceQualifyTableName(context, QualifiedName(Identifier("events")));
    REQUIRE((bare.Catalog().GetIdentifierName() == "memory"));
    REQUIRE((bare.Schema().GetIdentifierName() == "other"));
    REQUIRE((LanceQualifiedNameText(bare) == "memory.other.events"));
  });
  Execute(fixture.Db(), "SET schema = 'main'");
  context.RunFunctionInTransaction([&]() {
    const auto bare = LanceQualifyTableName(context, QualifiedName(Identifier("events")));
    REQUIRE((LanceQualifiedNameText(bare) == "memory.main.events"));
  });
}
