#include "catch.hpp"

#include "lance_dataset_name.hpp"

#include <string>
#include <vector>

namespace {

using duckdb::CatalogException;
using duckdb::DirectoryNamespaceRootMissingMessage;
using duckdb::Exception;
using duckdb::IsLanceDatasetDirectoryName;
using duckdb::IsSafeLanceDatasetName;
using duckdb::LANCE_DATASET_DIRECTORY_SUFFIX;
using duckdb::LanceDatasetDirectoryName;
using duckdb::LanceDatasetNameFromDirectoryName;
using duckdb::LanceRelationExistsMessage;
using duckdb::ThrowDirectoryNamespaceRootMissing;
using duckdb::ThrowLanceRelationExists;
using duckdb::ThrowUnsafeLanceName;
using duckdb::ThrowUnsafeLanceNameForStatement;
using duckdb::UnsafeLanceNameForStatementMessage;
using duckdb::UnsafeLanceNameMessage;

}

TEST_CASE("a dataset directory name carries one suffix", "[lance_dataset_name]") {
  REQUIRE((LANCE_DATASET_DIRECTORY_SUFFIX == std::string(".lance")));
  REQUIRE((LanceDatasetDirectoryName("users") == "users.lance"));
  REQUIRE((LanceDatasetDirectoryName("events_2026") == "events_2026.lance"));
}

TEST_CASE("only names that stay below one directory are safe dataset names",
          "[lance_dataset_name]") {
  const std::vector<std::string> refused = {"", ".", "..", "a/b", "a\\b", "../escape", "/etc"};
  for (const auto& name : refused) {
    INFO("refused name: " << name);
    REQUIRE_FALSE(IsSafeLanceDatasetName(name));
  }

  const std::vector<std::string> accepted = {"ok", "users", "a.b", "a-b_c", "..x", "x.."};
  for (const auto& name : accepted) {
    INFO("accepted name: " << name);
    REQUIRE(IsSafeLanceDatasetName(name));
  }
}

TEST_CASE("the directory suffix decides whether a directory holds a dataset",
          "[lance_dataset_name]") {
  REQUIRE(IsLanceDatasetDirectoryName("users.lance"));
  REQUIRE(IsLanceDatasetDirectoryName(".lance"));
  REQUIRE(IsLanceDatasetDirectoryName("users.lance.lance"));
  REQUIRE_FALSE(IsLanceDatasetDirectoryName("users"));
  REQUIRE_FALSE(IsLanceDatasetDirectoryName("users.lanc"));
  REQUIRE_FALSE(IsLanceDatasetDirectoryName("users.lance.extra"));
  REQUIRE_FALSE(IsLanceDatasetDirectoryName("public"));
}

TEST_CASE("stripping the directory suffix removes exactly that suffix", "[lance_dataset_name]") {
  REQUIRE((LanceDatasetNameFromDirectoryName("users.lance") == "users"));
  REQUIRE((LanceDatasetNameFromDirectoryName(".lance").empty()));
  REQUIRE((LanceDatasetNameFromDirectoryName("users.lance.lance") == "users.lance"));
  REQUIRE((LanceDatasetNameFromDirectoryName("a.b.lance") == "a.b"));
  REQUIRE_THROWS_AS(LanceDatasetNameFromDirectoryName("users"), Exception);
  REQUIRE_THROWS_AS(LanceDatasetNameFromDirectoryName("users.lanc"), Exception);
  REQUIRE_THROWS_AS(LanceDatasetNameFromDirectoryName("users.lance.extra"), Exception);
}

TEST_CASE("deriving a directory name and stripping it is a round trip", "[lance_dataset_name]") {
  const std::vector<std::string> names = {"users", "events_2026", "a.b", "x.lance", ".lance"};
  for (const auto& name : names) {
    INFO("round trip name: " << name);
    const auto directory = LanceDatasetDirectoryName(name);
    REQUIRE(IsLanceDatasetDirectoryName(directory));
    const auto stripped = LanceDatasetNameFromDirectoryName(directory);
    REQUIRE((stripped == name));
  }
}

TEST_CASE("the suffix length follows the suffix literal", "[lance_dataset_name]") {
  const std::string suffix(LANCE_DATASET_DIRECTORY_SUFFIX);
  REQUIRE((suffix == ".lance"));
  const std::string name = "users";
  const auto directory = LanceDatasetDirectoryName(name);
  REQUIRE((directory.size() == name.size() + suffix.size()));
  REQUIRE((directory.substr(0, directory.size() - suffix.size()) == name));
}

TEST_CASE("an unsafe name is named with its object and, when there is one, its statement",
          "[lance_dataset_name]") {
  REQUIRE((UnsafeLanceNameMessage("schema", "bad/name") == "Unsafe Lance schema name: bad/name"));
  REQUIRE((UnsafeLanceNameForStatementMessage("dataset", "DROP TABLE", "a/b") ==
           "Unsafe Lance dataset name for DROP TABLE: a/b"));
  REQUIRE_THROWS_AS(ThrowUnsafeLanceName("table", ".."), Exception);
  REQUIRE_THROWS_AS(ThrowUnsafeLanceNameForStatement("database", "CREATE DATABASE", "a/b"),
                    Exception);
  try {
    ThrowUnsafeLanceName("schema", "a/b");
    FAIL("an unsafe schema name has to throw");
  } catch (const Exception& error) {
    REQUIRE((std::string(error.what()).find("Unsafe Lance schema name: a/b") != std::string::npos));
  }
}

TEST_CASE("an already existing relation is reported through one message", "[lance_dataset_name]") {
  REQUIRE((LanceRelationExistsMessage("events") == "relation \"events\" already exists"));
  REQUIRE((LanceRelationExistsMessage("a.b") == "relation \"a.b\" already exists"));
  REQUIRE_THROWS_AS(ThrowLanceRelationExists("events"), CatalogException);
  try {
    ThrowLanceRelationExists("events");
    FAIL("an already existing relation has to throw");
  } catch (const Exception& error) {
    REQUIRE((std::string(error.what()).find(R"(relation \"events\" already exists)") !=
             std::string::npos));
  }
}

TEST_CASE("an empty directory namespace root is reported through one message",
          "[lance_dataset_name]") {
  REQUIRE((std::string(DirectoryNamespaceRootMissingMessage()) ==
           "Lance directory namespace root is empty"));
  REQUIRE_THROWS_AS(ThrowDirectoryNamespaceRootMissing(), Exception);
  try {
    ThrowDirectoryNamespaceRootMissing();
    FAIL("an empty directory namespace root has to throw");
  } catch (const Exception& error) {
    REQUIRE((std::string(error.what()).find("Lance directory namespace root is empty") !=
             std::string::npos));
  }
}
