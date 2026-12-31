#include <filesystem>
#include <string>
#include <vector>

#include "duckdb.hpp"

#include "catch.hpp"
#include "hyleon/testing/test_helpers.hpp"

using namespace ::hyleon::testing;

namespace hyleon::testing {
namespace {

std::filesystem::path ScratchDirectory() {
  const auto directory = std::filesystem::temp_directory_path() / "hyleon-test-helpers";
  std::filesystem::create_directories(directory);
  return directory;
}

}

TEST_CASE("every cell of every row comes back from a result", "[test_helpers]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  auto result = connection.Query("SELECT * FROM (VALUES (1, 'a'), (2, NULL)) AS t(x, y)");
  REQUIRE((result != nullptr));
  const auto rows = Rows(*result);
  REQUIRE((rows.size() == 2));
  REQUIRE((rows[0] == std::vector<std::string>{"1", "a"}));
  REQUIRE((rows[1] == std::vector<std::string>{"2", "NULL"}));

  REQUIRE(Rows(*connection.Query("SELECT 1 WHERE 1 = 0")).empty());
}

TEST_CASE("a result larger than one vector yields every row", "[test_helpers]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  const auto rows = Rows(*connection.Query("SELECT range AS x FROM range(3000)"));
  REQUIRE((rows.size() == 3000));
  REQUIRE((rows.front() == std::vector<std::string>{"0"}));
  REQUIRE((rows.back() == std::vector<std::string>{"2999"}));
}

TEST_CASE("a row renders as its cells joined with a pipe", "[test_helpers]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  REQUIRE((RowsAsText(*connection.Query("SELECT * FROM (VALUES (1, 'a'), (2, 'b')) AS t(x, y)")) ==
           std::vector<std::string>{"1|a", "2|b"}));
  REQUIRE(
      (RowsAsText(*connection.Query("SELECT 'only' AS x")) == std::vector<std::string>{"only"}));
  REQUIRE(RowsAsText(*connection.Query("SELECT 1 WHERE 1 = 0")).empty());
}

TEST_CASE("a query renders its rows as text", "[test_helpers]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  REQUIRE((QueryRowsAsText(connection, "SELECT * FROM (VALUES (1, 'a'), (2, 'b')) AS t(x, y)") ==
           std::vector<std::string>{"1|a", "2|b"}));
  REQUIRE((QueryRowsAsText(connection, "SELECT 42").front() == "42"));
}

TEST_CASE("a query that fails stops the case that reads its rows", "[test_helpers][!shouldfail]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  QueryRowsAsText(connection, "SELECT * FROM no_such_table");
}

TEST_CASE("an expected error comes back with its message", "[test_helpers]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  const auto message = ExecuteExpectError(connection, "SELECT * FROM no_such_table");
  REQUIRE((message.find("no_such_table") != std::string::npos));
}

TEST_CASE("a statement that does not fail is not an expected error",
          "[test_helpers][!shouldfail]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  ExecuteExpectError(connection, "SELECT 1");
}

TEST_CASE("a statement runs without a result expectation", "[test_helpers]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  Run(connection, "CREATE TABLE sample(value INTEGER)");
  Run(connection, "INSERT INTO sample VALUES (7)");
  REQUIRE(
      (QueryRowsAsText(connection, "SELECT value FROM sample") == std::vector<std::string>{"7"}));
}

TEST_CASE("a statement that fails stops the case that runs it", "[test_helpers][!shouldfail]") {
  duckdb::DuckDB engine(nullptr);
  duckdb::Connection connection(engine);

  Run(connection, "SELECT * FROM no_such_table");
}

TEST_CASE("a missing engine result stops the case that expected one",
          "[test_helpers][!shouldfail]") {
  RequireResult(nullptr, "query", "SELECT 1");
}

TEST_CASE("a written file reads back byte for byte", "[test_helpers]") {
  const auto directory = ScratchDirectory();
  RemoveTree(directory.string());
  std::filesystem::create_directories(directory);
  const auto path = (directory / "bytes.bin").string();
  const std::string payload("\x00\x01hello", 7);

  WriteFile(path, payload);
  REQUIRE((ReadFile(path) == payload));

  WriteFile(path, std::string());
  REQUIRE(ReadFile(path).empty());

  RemoveTree(directory.string());
  REQUIRE(!std::filesystem::exists(directory));
}

TEST_CASE("reading a file that is not there stops the case", "[test_helpers][!shouldfail]") {
  ReadFile(ScratchDirectory() / "absent.bin");
}

TEST_CASE("a little-endian word lands in the buffer in order", "[test_helpers]") {
  std::string bytes("x", 1);
  PutU32(bytes, 0x11223344U);
  REQUIRE((bytes == std::string("x\x44\x33\x22\x11", 5)));

  std::string zeros;
  PutU32(zeros, 0);
  REQUIRE((zeros == std::string(4, '\0')));

  std::string ones;
  PutU32(ones, 0xFFFFFFFFU);
  REQUIRE((ones == std::string(4, '\xFF')));
}

TEST_CASE("a removed tree takes its files with it", "[test_helpers]") {
  const auto directory = ScratchDirectory();
  RemoveTree(directory.string());
  std::filesystem::create_directories(directory / "nested" / "deeper");
  WriteFile((directory / "nested" / "deeper" / "file.bin").string(), "payload");

  RemoveTree(directory.string());
  REQUIRE(!std::filesystem::exists(directory));
  REQUIRE_NOTHROW(RemoveTree(directory.string()));
}

TEST_CASE("a file holds the text a case looks for", "[test_helpers]") {
  const auto directory = ScratchDirectory();
  std::filesystem::create_directories(directory);
  const auto path = (directory / "text.txt").string();

  WriteFile(path, "the needle sits here");
  RequireContains(path, "needle");

  RemoveTree(directory.string());
}

TEST_CASE("a file without the expected text stops the case", "[test_helpers][!shouldfail]") {
  const auto directory = ScratchDirectory();
  std::filesystem::create_directories(directory);
  const auto path = (directory / "text.txt").string();

  WriteFile(path, "present");
  RequireContains(path, "absent");
}

}
