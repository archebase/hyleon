#pragma once

#include "duckdb.hpp"
#include "duckdb/hyleon_extension.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/common/detail/internal_catalog.hpp"

#include <filesystem>
#include <memory>
#include <string>

#include "catch.hpp"
#include "hyleon/testing/test_helpers.hpp"
using namespace ::hyleon::common::detail;

#ifndef HYLEON_TEST_SOURCE_DIR
#error "HYLEON_TEST_SOURCE_DIR is provided by hyleon_add_cxx_test"
#endif

namespace hyleon::testing {

inline void RequireNoError(duckdb::BaseQueryResult& result, const std::string& what) {
  if (result.HasError()) {
    FAIL(what << ": " << result.GetError());
  }
}

inline void Execute(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  RequireNoError(*result, "statement failed: " + sql);
}

inline std::string SourceDataset(const std::string& relative_path) {
  return (std::filesystem::path(HYLEON_TEST_SOURCE_DIR) / relative_path).string();
}

inline std::string LanceTestData(const std::string& name) {
  return SourceDataset("src/storage/lance/test/data/" + name);
}

class PlanFixture {
public:
  explicit PlanFixture(const std::string& case_name)
      : directory(std::filesystem::temp_directory_path() / "hyleon_plan_assertions" / case_name) {
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
    engine = std::make_unique<Engine>(std::string());
    Execute(Db(), "LOAD json");
  }

  duckdb::Connection& Db() {
    return engine->Db();
  }

  duckdb::DuckDB& Database() {
    return engine->Database();
  }

  [[nodiscard]] std::string Path(const std::string& file_name) const {
    return (directory / file_name).string();
  }

  [[nodiscard]] std::string Quoted(const std::string& file_name) const {
    return SqlLiteral(Path(file_name));
  }

  [[nodiscard]] static std::string LanceWriteOptions(const std::string& mode,
                                                     bool normalize_vectors = true) {
    std::string options = " (FORMAT lance, mode '" + mode + "'";
    if (!normalize_vectors) {
      options += ", normalize_vectors false";
    }
    options += ")";
    return options;
  }

  [[nodiscard]] std::string CopyToLance(const std::string& target, const std::string& mode,
                                        bool normalize_vectors = true) const {
    return "COPY (SELECT * FROM " + target + ") TO " + Quoted(target) +
           LanceWriteOptions(mode, normalize_vectors);
  }

  [[nodiscard]] std::string Directory() const {
    return directory.string();
  }

  [[nodiscard]] duckdb::Connection PeerConnection() const {
    duckdb::Connection peer(*engine->Db().context->db);
    Execute(peer, "SET active_grammar_extensions = ['hyleon']");
    return peer;
  }

  void CreateRegistryDatabase(const std::string& database_name) {
    Execute(Db(), "SET hyleon_metadata_backend = 'duckdb'");
    Execute(Db(), "SET hyleon_metadata_path = " + Quoted("metadata.duckdb"));
    Execute(Db(), "SET active_grammar_extensions = ['hyleon']");
    Execute(Db(), "CREATE DATABASE " + database_name + " LOCATION " + Quoted("lake"));
  }

  void CreateCatalog(const std::string& database_name, const std::string& create_table_sql) {
    CreateRegistryDatabase(database_name);
    Execute(Db(), create_table_sql);
  }

  // Test-only views for unit tests; product code never installs them.
  void InstallIndexListViews() {
    Execute(
        Db(),
        ::hyleon::common::detail::QualifyHelperSql(
            "CREATE VIEW test_index_list AS "
            "SELECT CAST(__hyleon_index_text(index, 'catalog_name') AS VARCHAR) AS catalog_name, "
            "CAST(__hyleon_index_text(index, 'schema_name') AS VARCHAR) AS schema_name, "
            "CAST(__hyleon_index_text(index, 'table_name') AS VARCHAR) AS table_name, "
            "CAST(__hyleon_index_bigint(index, 'table_id') AS BIGINT) AS table_id, "
            "CAST(__hyleon_index_bigint(index, 'index_id') AS BIGINT) AS index_id, "
            "CAST(__hyleon_index_text(index, 'index_name') AS VARCHAR) AS index_name, "
            "CAST(__hyleon_index_text(index, 'index_type') AS VARCHAR) AS index_type, "
            "CAST(__hyleon_index_text(index, 'columns') AS VARCHAR) AS columns, "
            "CAST(__hyleon_index_text(index, 'params') AS VARCHAR) AS params, "
            "CAST(__hyleon_index_bigint(index, 'rows_indexed') AS BIGINT) AS rows_indexed, "
            "CAST(__hyleon_index_bigint(index, 'size_bytes') AS BIGINT) AS size_bytes, "
            "CAST(__hyleon_index_text(index, 'details') AS VARCHAR) AS details, "
            "CAST(__hyleon_index_bigint(index, 'deleted') AS BIGINT) <> 0 AS deleted, "
            "CAST(__hyleon_index_text(index, 'definition') AS VARCHAR) AS definition, "
            "CAST(__hyleon_index_bigint(index, 'dataset_version') AS BIGINT) AS dataset_version, "
            "CAST(__hyleon_index_text(index, 'metadata') AS VARCHAR) AS metadata, "
            "__hyleon_index_fragments(index, 'covered_fragments') AS covered_fragments, "
            "__hyleon_index_fragments(index, 'uncovered_fragments') AS uncovered_fragments "
            "FROM range(0, __hyleon_index_count()) AS indexes(index)"));
    Execute(
        Db(),
        ::hyleon::common::detail::QualifyHelperSql(
            "CREATE VIEW test_table_list AS "
            "SELECT CAST(__hyleon_table_text(index, 'catalog_name') AS VARCHAR) AS catalog_name, "
            "CAST(__hyleon_table_text(index, 'schema_name') AS VARCHAR) AS schema_name, "
            "CAST(__hyleon_table_text(index, 'table_name') AS VARCHAR) AS table_name, "
            "CAST(__hyleon_table_bigint(index, 'table_id') AS BIGINT) AS table_id, "
            "CAST(__hyleon_table_text(index, 'location') AS VARCHAR) AS location, "
            "CAST(__hyleon_table_bigint(index, 'dataset_version') AS BIGINT) AS dataset_version, "
            "__hyleon_table_fragments(index) AS fragments "
            "FROM range(0, __hyleon_table_count()) AS indexes(index)"));
  }

  void Reopen(const std::string& engine_file = std::string(),
              duckdb::AccessMode access_mode = duckdb::AccessMode::AUTOMATIC) {
    engine = std::make_unique<Engine>(engine_file, access_mode);
    Execute(Db(), "LOAD json");
  }

private:
  class Engine {
  public:
    explicit Engine(const std::string& engine_file,
                    duckdb::AccessMode access_mode = duckdb::AccessMode::AUTOMATIC) {
      config.options.access_mode = access_mode;
      database = std::make_unique<duckdb::DuckDB>(
          engine_file.empty() ? nullptr : engine_file.c_str(), &config);
      database->LoadStaticExtension<duckdb::HyleonExtension>();
      connection = std::make_unique<duckdb::Connection>(*database);
      Execute(*connection, "SET active_grammar_extensions = ['hyleon']");
    }

    duckdb::DuckDB& Database() {
      return *database;
    }

    duckdb::Connection& Db() {
      return *connection;
    }

  private:
    duckdb::DBConfig config;
    std::unique_ptr<duckdb::DuckDB> database;
    std::unique_ptr<duckdb::Connection> connection;
  };

  std::filesystem::path directory;
  std::unique_ptr<Engine> engine;
};

}
