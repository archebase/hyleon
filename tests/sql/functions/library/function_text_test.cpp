#include "catch.hpp"

#include <filesystem>
#include <string>

#include "duckdb.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "hyleon/sql/functions/function_statements.hpp"
#include "hyleon/sql/functions/function_type_list.hpp"
#include "hyleon/sql/functions/library_path.hpp"
#include "hyleon/testing/engine_fixture.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

using namespace hyleon::sql;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::sql::HyleonFunctionParseData;
using ::hyleon::testing::PlanFixture;

bool Rejects(duckdb::Connection& connection, const std::string& sql) {
  try {
    connection.ExtractStatements(sql);
    return false;
  } catch (duckdb::Exception&) {
    return true;
  }
}

duckdb::unique_ptr<HyleonFunctionParseData> ReadFunction(duckdb::Connection& connection,
                                                         const std::string& sql) {
  auto statements = connection.ExtractStatements(sql);
  if (statements.size() != 1 || statements[0]->type != duckdb::StatementType::EXTENSION_STATEMENT) {
    return nullptr;
  }
  auto& statement = statements[0]->Cast<duckdb::ExtensionStatement>();
  auto copied = statement.parse_data->Copy();
  auto* raw = copied.release();
  auto* parsed = dynamic_cast<HyleonFunctionParseData*>(raw);
  if (parsed == nullptr) {
    copied.reset(raw);
    return nullptr;
  }
  return duckdb::unique_ptr<HyleonFunctionParseData>{parsed};
}

}

TEST_CASE("a declaration the server cannot honour is refused where it reads", "[function_text]") {
  PlanFixture fixture("function_text_language");
  auto& db = fixture.Db();
  REQUIRE(Rejects(db, "CREATE FUNCTION f(x INTEGER) RETURNS INTEGER AS 'lib' LANGUAGE sql"));
  auto anonymous_symbol =
      ReadFunction(db, "CREATE FUNCTION udf_add(x INTEGER) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((anonymous_symbol != nullptr));
  REQUIRE((anonymous_symbol->symbol == "udf_add"));
  auto named =
      ReadFunction(db, "CREATE FUNCTION f(value INTEGER) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((named != nullptr));
  REQUIRE((named->argument_types == "INTEGER"));
  REQUIRE((named->return_type == "INTEGER"));
}

TEST_CASE("a parameter name is read only where a name is allowed", "[function_text]") {
  PlanFixture fixture("function_text_parameters");
  auto& db = fixture.Db();
  auto anonymous_arguments = ReadFunction(
      db, "CREATE FUNCTION f(DOUBLE PRECISION, DECIMAL(18,4)) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((anonymous_arguments != nullptr));
  REQUIRE((anonymous_arguments->argument_types == "DOUBLE,DECIMAL(18, 4)"));

  auto columns = ReadFunction(db,
                              "CREATE FUNCTION f(row STRUCT(a INTEGER)) "
                              "RETURNS TABLE(range BIGINT, note VARCHAR) AS 'lib' LANGUAGE C");
  REQUIRE((columns != nullptr));
  REQUIRE((columns->argument_types == "STRUCT(a INTEGER)"));
  REQUIRE((columns->return_type == "TABLE(BIGINT,VARCHAR)"));

  auto type_words =
      ReadFunction(db,
                   "CREATE FUNCTION f(moment TIMESTAMP WITH TIME ZONE, date DATE) RETURNS INTEGER "
                   "AS 'lib' LANGUAGE C");
  REQUIRE((type_words != nullptr));
  REQUIRE((type_words->argument_types == "TIMESTAMP WITH TIME ZONE,DATE"));

  auto catalog_level = ReadFunction(
      db, "CREATE FUNCTION cat.corpus.udf_add(x INTEGER) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((catalog_level != nullptr));
  REQUIRE((catalog_level->catalog == "cat"));
  REQUIRE((catalog_level->schema == "corpus"));
  REQUIRE((catalog_level->name == "udf_add"));
}

TEST_CASE("a bare multi-word type needs no parameter name", "[function_text]") {
  PlanFixture fixture("function_text_multiword");
  auto& db = fixture.Db();
  auto varying =
      ReadFunction(db, "CREATE FUNCTION f(CHARACTER VARYING) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((varying != nullptr));
  REQUIRE((varying->argument_types == "VARCHAR"));
  auto timestamp = ReadFunction(
      db, "CREATE FUNCTION f(TIMESTAMP WITHOUT TIME ZONE) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((timestamp != nullptr));
  REQUIRE((timestamp->argument_types == "TIMESTAMP"));
  auto interval = ReadFunction(
      db, "CREATE FUNCTION f(INTERVAL YEAR TO MONTH) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((interval != nullptr));
  REQUIRE((interval->argument_types == "INTERVAL"));
}

TEST_CASE("an unbalanced type list is refused", "[function_text]") {
  PlanFixture fixture("function_text_unbalanced");
  auto& db = fixture.Db();
  REQUIRE(Rejects(db, "CREATE FUNCTION f(x DECIMAL(18,4"));
  REQUIRE(Rejects(db, "CREATE FUNCTION f() RETURNS DECIMAL(18,4 AS 'lib' LANGUAGE C"));
  REQUIRE_THROWS_AS(hyleon::sql::SplitTypeList("INTEGER,,BIGINT"), duckdb::ParserException);
  REQUIRE_THROWS_AS(hyleon::sql::SplitTypeList("INTEGER]"), duckdb::ParserException);
}

TEST_CASE("the one type list splitter keeps entries whole", "[function_text]") {
  const auto entries =
      hyleon::sql::SplitTypeList("DOUBLE PRECISION, DECIMAL(18,4), STRUCT(a INTEGER)");
  REQUIRE((entries.size() == 3));
  REQUIRE((entries[0] == "DOUBLE PRECISION"));
  REQUIRE((entries[1] == "DECIMAL(18,4)"));
  REQUIRE((entries[2] == "STRUCT(a INTEGER)"));
  REQUIRE(hyleon::sql::SplitTypeList("").empty());
}

TEST_CASE("a quoted identifier keeps the quote it doubled", "[function_text]") {
  PlanFixture fixture("function_text_quoted");
  auto parsed = ReadFunction(
      fixture.Db(),
      R"(CREATE FUNCTION "odd""name"(x INTEGER) RETURNS INTEGER AS 'lib', 'odd' LANGUAGE C)");
  REQUIRE((parsed != nullptr));
  REQUIRE((parsed->name == "odd\"name"));
  REQUIRE((parsed->symbol == "odd"));
}

TEST_CASE("a declaration keeps its create and drop modifiers", "[function_text]") {
  PlanFixture fixture("function_text_modifiers");
  auto& db = fixture.Db();
  auto replaced = ReadFunction(
      db, "CREATE OR REPLACE FUNCTION f(x INTEGER) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((replaced != nullptr));
  REQUIRE(replaced->or_replace);
  REQUIRE((!replaced->if_not_exists));
  auto tolerant = ReadFunction(
      db, "CREATE FUNCTION IF NOT EXISTS f(x INTEGER) RETURNS INTEGER AS 'lib' LANGUAGE C");
  REQUIRE((tolerant != nullptr));
  REQUIRE(tolerant->if_not_exists);
  auto drop = ReadFunction(db, "DROP FUNCTION IF EXISTS f");
  REQUIRE((drop != nullptr));
  REQUIRE(drop->drop);
  REQUIRE(drop->if_exists);
  REQUIRE((drop->name == "f"));
  auto qualified_drop = ReadFunction(db, "DROP FUNCTION cat.corpus.f");
  REQUIRE((qualified_drop != nullptr));
  REQUIRE((qualified_drop->catalog == "cat"));
  REQUIRE((qualified_drop->schema == "corpus"));
  REQUIRE((qualified_drop->name == "f"));
}

TEST_CASE("a table column keeps a parameterised type", "[function_text]") {
  PlanFixture fixture("function_text_table_column");
  auto parsed = ReadFunction(
      fixture.Db(), "CREATE FUNCTION f() RETURNS TABLE(v DECIMAL(10,2)) AS 'lib' LANGUAGE C");
  REQUIRE((parsed != nullptr));
  REQUIRE((parsed->return_type == "TABLE(DECIMAL(10, 2))"));
}

TEST_CASE("a function library declaration must name a library", "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE_THROWS_AS(hyleon::sql::ResolveLibraryPath(*session.context, ""),
                    duckdb::InvalidInputException);
}

TEST_CASE("a bare library name needs a dynamic library search path", "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE(hyleon::sql::DynamicLibraryPath(*session.context).empty());
  REQUIRE_THROWS_AS(hyleon::sql::ResolveLibraryPath(*session.context, "missinglib"),
                    duckdb::InvalidInputException);
}

TEST_CASE("a library path must carry the engine's extension suffix", "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE_THROWS_AS(hyleon::sql::ResolveLibraryPath(*session.context, "/opt/hyleon/libhyleon.so"),
                    duckdb::InvalidInputException);
}

TEST_CASE("a relative library path joins the dynamic library search path", "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  const ::hyleon::testing::ScratchPath directory("/tmp/hyleon_function_text_library_path");
  const auto& search_path = static_cast<const std::string&>(directory);
  std::filesystem::create_directories(search_path);
  REQUIRE((!session.Query("SET hyleon_dynamic_library_path = '" + search_path + "'")->HasError()));
  REQUIRE((hyleon::sql::DynamicLibraryPath(*session.context) == search_path));

  REQUIRE_THROWS_AS(hyleon::sql::ResolveLibraryPath(*session.context, "missinglib"),
                    duckdb::IOException);
  REQUIRE_THROWS_AS(
      hyleon::sql::ResolveLibraryPath(*session.context, "sub/missing.duckdb_extension"),
      duckdb::IOException);
}

TEST_CASE("a library path outside the dynamic library search path is refused", "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  const ::hyleon::testing::ScratchPath directory("/tmp/hyleon_function_text_library_inside");
  const auto& search_path = static_cast<const std::string&>(directory);
  std::filesystem::create_directories(search_path);
  REQUIRE((!session.Query("SET hyleon_dynamic_library_path = '" + search_path + "'")->HasError()));

  REQUIRE_THROWS_AS(
      hyleon::sql::ResolveLibraryPath(*session.context, "/opt/hyleon/outside.duckdb_extension"),
      duckdb::PermissionException);
}

TEST_CASE("a bare library name cannot escape the search path through a symlink",
          "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  const ::hyleon::testing::ScratchPath directory("/tmp/hyleon_function_text_library_symlink");
  const auto& base = static_cast<const std::string&>(directory);
  const auto libraries = base + "/libraries";
  const auto outside = base + "/outside";
  std::filesystem::create_directories(libraries);
  std::filesystem::create_directories(outside);
  ::hyleon::testing::WriteFile(outside + "/escape.duckdb_extension", "hyleon");
  std::filesystem::create_symlink(outside + "/escape.duckdb_extension",
                                  libraries + "/escape.duckdb_extension");
  REQUIRE((!session.Query("SET hyleon_dynamic_library_path = '" + libraries + "'")->HasError()));

  REQUIRE_THROWS_AS(hyleon::sql::ResolveLibraryPath(*session.context, "escape"),
                    duckdb::PermissionException);
}

TEST_CASE("the same library file has one resolved path however it is written", "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  const ::hyleon::testing::ScratchPath directory("/tmp/hyleon_function_text_library_one_key");
  const auto& base = static_cast<const std::string&>(directory);
  const auto libraries = base + "/libraries";
  const auto library_path = libraries + "/hyleon_test_udf.duckdb_extension";
  std::filesystem::create_directories(libraries);
  ::hyleon::testing::WriteFile(library_path, "hyleon");
  REQUIRE((!session
                .Query("SET hyleon_dynamic_library_path = '" + base + "/../" +
                       std::filesystem::path(base).filename().string() + "'")
                ->HasError()));
  const auto expected = std::filesystem::weakly_canonical(library_path).string();

  REQUIRE(
      (hyleon::sql::ResolveLibraryPath(
           *session.context, base + "/libraries/hyleon_test_udf.duckdb_extension") == expected));
  REQUIRE((hyleon::sql::ResolveLibraryPath(
               *session.context, "libraries/../libraries/hyleon_test_udf.duckdb_extension") ==
           expected));
  REQUIRE((hyleon::sql::ResolveLibraryPath(*session.context, library_path) == expected));
  REQUIRE((hyleon::sql::ResolveLibraryPath(*session.context, base + "/libraries/./hyleon_test_udf" +
                                                                 ".duckdb_extension") == expected));
  REQUIRE((!session.Query("SET hyleon_dynamic_library_path = '" + libraries + "/../libraries'")
                ->HasError()));
  REQUIRE((hyleon::sql::DynamicLibraryPath(*session.context) == libraries + "/../libraries"));
  REQUIRE((hyleon::sql::ResolveLibraryPath(*session.context, "hyleon_test_udf") ==
           hyleon::sql::ResolveLibraryPath(
               *session.context, base + "/libraries/./hyleon_test_udf" + ".duckdb_extension")));
}

TEST_CASE("a digest of a missing function library is refused", "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  REQUIRE_THROWS_AS(
      hyleon::sql::DigestOfFile(*session.context, "/tmp/hyleon_function_text_missing_library.so"),
      duckdb::IOException);
}

TEST_CASE("a digest of a present function library is its sha256", "[function_text]") {
  ::hyleon::testing::EngineFixture fixture;
  auto& session = fixture.Session();
  const ::hyleon::testing::ScratchPath path("/tmp/hyleon_function_text_digest_library.so");
  ::hyleon::testing::WriteFile(path, "hyleon");

  const auto digest = hyleon::sql::DigestOfFile(*session.context, path);
  REQUIRE((digest.size() == 64));
  REQUIRE((digest.find_first_not_of("0123456789abcdef") == std::string::npos));
}
