#include "pg_compat_fixture.hpp"

#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "catch.hpp"

#include "duckdb.hpp"
#include "pgwire/catalog_compat.hpp"
#include "pgwire/catalog_display.hpp"
#include "physical_ai_extension.hpp"

namespace {

using hyleon::pgwire::testing::Query;

struct AccuracyFixture {
  duckdb::DBConfig config;
  duckdb::shared_ptr<duckdb::DuckDB> database;
  duckdb::Connection connection;
  std::filesystem::path directory =
      std::filesystem::temp_directory_path() / "hyleon_pgwire_catalog_accuracy";

  AccuracyFixture() : database(MakeDatabase(config)), connection(*database) {
    database->LoadStaticExtension<duckdb::PhysicalAiExtension>();
    auto grammar = connection.Query("SET active_grammar_extensions = ['physical_ai']");
    REQUIRE((grammar != nullptr && !grammar->HasError()));
    auto attached = connection.Query("ATTACH ':memory:' AS hyleon");
    REQUIRE((attached != nullptr && !attached->HasError()));
    auto selected = connection.Query("USE hyleon");
    REQUIRE((selected != nullptr && !selected->HasError()));
    for (const char* const name : {"current_user", "current_role", "session_user"}) {
      auto identity = connection.Query(std::string("CREATE OR REPLACE TEMPORARY MACRO ") + name +
                                       "() AS 'hyleon'");
      REQUIRE((identity != nullptr && !identity->HasError()));
    }
    std::string error;
    const bool installed = hyleon::pgwire::InstallCatalogCompatibility(connection, "hyleon", error);
    INFO(error);
    REQUIRE(installed);
  }

  ~AccuracyFixture() {
    hyleon::pgwire::SetCatalogDisplaySource(nullptr);
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
  }

  AccuracyFixture(const AccuracyFixture&) = delete;
  AccuracyFixture& operator=(const AccuracyFixture&) = delete;

  static duckdb::shared_ptr<duckdb::DuckDB> MakeDatabase(duckdb::DBConfig& config) {
    config.options.maximum_threads = 2;
    return duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr, &config);
  }

  void CreateMetadataCatalog(const std::string& name) {
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory, ignored);
    Query(connection, "SET hyleon_metadata_backend = 'duckdb'");
    Query(connection,
          "SET hyleon_metadata_path = '" + (directory / "metadata.duckdb").string() + "'");
    Query(connection,
          "CREATE DATABASE " + name + " LOCATION '" + (directory / "lake").string() + "'");
    Query(connection, "USE " + name);
    hyleon::pgwire::SetCatalogDisplaySource(hyleon::pgwire::CreateMetadataCatalogDisplaySource());
    std::string error;
    const bool installed = hyleon::pgwire::InstallCatalogCompatibility(connection, "hyleon", error);
    INFO(error);
    REQUIRE(installed);
  }
};

std::string Scalar(duckdb::Connection& connection, const std::string& sql) {
  auto result = Query(connection, sql);
  REQUIRE((result->RowCount() == 1));
  return result->Collection().GetValue(0, 0).ToString();
}

int64_t Count(duckdb::Connection& connection, const std::string& sql) {
  return static_cast<int64_t>(std::stoll(Scalar(connection, sql)));
}

void RequireColumnCount(duckdb::Connection& connection, const std::string& schema,
                        const std::string& table, int64_t expected) {
  const std::string count =
      Scalar(connection, "SELECT count(*) FROM duckdb_columns() WHERE schema_name = '" + schema +
                             "' AND table_name = '" + table + "'");
  INFO(schema << "." << table);
  REQUIRE((count == std::to_string(expected)));
}

void RequireColumn(duckdb::Connection& connection, const std::string& schema,
                   const std::string& table, const std::string& column) {
  const std::string count = Scalar(
      connection, "SELECT count(*) FROM duckdb_columns() WHERE schema_name = '" + schema +
                      "' AND table_name = '" + table + "' AND column_name = '" + column + "'");
  INFO(schema << "." << table << "." << column);
  REQUIRE((count == "1"));
}

void RequireColumns(duckdb::Connection& connection, const std::string& schema,
                    const std::string& table, std::initializer_list<const char*> columns) {
  for (const char* const column : columns) {
    RequireColumn(connection, schema, table, column);
  }
}

TEST_CASE("pg_attrdef exposes column defaults joined to pg_class and pg_attribute",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection,
        "CREATE TABLE hyleon.main.accuracy_attrdef_one (id INTEGER DEFAULT 7, "
        "label VARCHAR DEFAULT 'alpha')");
  Query(connection,
        "CREATE TABLE hyleon.main.accuracy_attrdef_two (id INTEGER DEFAULT 9, "
        "label VARCHAR DEFAULT 'beta')");
  REQUIRE(
      (Count(connection,
             "SELECT count(*) FROM pg_catalog.pg_attrdef AS defaults "
             "JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid "
             "WHERE classes.relname IN ('accuracy_attrdef_one', 'accuracy_attrdef_two')") == 4));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_attrdef AS defaults "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid "
                 "JOIN pg_catalog.pg_attribute AS attributes "
                 "ON attributes.attrelid = defaults.adrelid "
                 "AND attributes.attnum = defaults.adnum "
                 "WHERE classes.relname = 'accuracy_attrdef_one' AND "
                 "attributes.attname = 'id' AND defaults.adnum = 1") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_attrdef AS defaults "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid "
                 "JOIN pg_catalog.pg_attribute AS attributes "
                 "ON attributes.attrelid = defaults.adrelid "
                 "AND attributes.attnum = defaults.adnum "
                 "WHERE classes.relname = 'accuracy_attrdef_one' AND "
                 "attributes.attname = 'label' AND defaults.adnum = 2") == 1));
  REQUIRE(
      (Count(connection,
             "SELECT count(*) - count(DISTINCT defaults.oid) "
             "FROM pg_catalog.pg_attrdef AS defaults "
             "JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid "
             "WHERE classes.relname IN ('accuracy_attrdef_one', 'accuracy_attrdef_two')") == 0));
  REQUIRE(
      (Count(connection,
             "SELECT count(*) - count(defaults.oid) "
             "FROM pg_catalog.pg_attrdef AS defaults "
             "JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid "
             "WHERE classes.relname IN ('accuracy_attrdef_one', 'accuracy_attrdef_two')") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_attrdef AS defaults "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid "
                 "JOIN pg_catalog.pg_attribute AS attributes "
                 "ON attributes.attrelid = defaults.adrelid "
                 "AND attributes.attnum = defaults.adnum "
                 "WHERE classes.relname = 'accuracy_attrdef_one' AND "
                 "attributes.attname = 'id' AND "
                 "pg_catalog.pg_get_expr(defaults.adbin, defaults.adrelid) LIKE '%7%'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_attrdef AS defaults "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = defaults.adrelid "
                 "JOIN pg_catalog.pg_attribute AS attributes "
                 "ON attributes.attrelid = defaults.adrelid "
                 "AND attributes.attnum = defaults.adnum "
                 "WHERE classes.relname = 'accuracy_attrdef_one' AND "
                 "attributes.attname = 'label' AND "
                 "pg_catalog.pg_get_expr(defaults.adbin, defaults.adrelid) LIKE '%alpha%'") == 1));
}

TEST_CASE("pg_description and description functions reflect table column and view comments",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection,
        "CREATE TABLE hyleon.main.accuracy_description_table (id INTEGER, label VARCHAR)");
  Query(connection,
        "CREATE VIEW hyleon.main.accuracy_description_view AS "
        "SELECT id FROM hyleon.main.accuracy_description_table");
  Query(connection,
        "COMMENT ON TABLE hyleon.main.accuracy_description_table IS 'accuracy table comment'");
  Query(connection,
        "COMMENT ON COLUMN hyleon.main.accuracy_description_table.id IS "
        "'accuracy column comment'");
  Query(connection,
        "COMMENT ON VIEW hyleon.main.accuracy_description_view IS 'accuracy view comment'");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_description AS descriptions "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = descriptions.objoid "
                 "WHERE classes.relname = 'accuracy_description_table' "
                 "AND descriptions.classoid = 1259 AND descriptions.objsubid = 0 "
                 "AND descriptions.description = 'accuracy table comment'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_description AS descriptions "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = descriptions.objoid "
                 "JOIN pg_catalog.pg_attribute AS attributes "
                 "ON attributes.attrelid = classes.oid "
                 "AND attributes.attnum = descriptions.objsubid "
                 "WHERE classes.relname = 'accuracy_description_table' "
                 "AND attributes.attname = 'id' AND descriptions.classoid = 1259 "
                 "AND descriptions.objsubid = 1 "
                 "AND descriptions.description = 'accuracy column comment'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_description AS descriptions "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = descriptions.objoid "
                 "WHERE classes.relname = 'accuracy_description_view' "
                 "AND classes.relkind = 'v' AND descriptions.classoid = 1259 "
                 "AND descriptions.objsubid = 0 "
                 "AND descriptions.description = 'accuracy view comment'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_description "
                 "WHERE description IS NULL") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_class AS classes "
                 "JOIN pg_catalog.pg_attribute AS attributes "
                 "ON attributes.attrelid = classes.oid "
                 "WHERE classes.relname = 'accuracy_description_table' "
                 "AND attributes.attname = 'id' "
                 "AND pg_catalog.col_description(classes.oid, attributes.attnum) = "
                 "'accuracy column comment'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_class AS classes "
                 "JOIN pg_catalog.pg_attribute AS attributes "
                 "ON attributes.attrelid = classes.oid "
                 "WHERE classes.relname = 'accuracy_description_table' "
                 "AND attributes.attname = 'label' "
                 "AND pg_catalog.col_description(classes.oid, attributes.attnum) IS NULL") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_class AS classes "
                 "WHERE classes.relname = 'accuracy_description_table' "
                 "AND pg_catalog.obj_description(classes.oid, 'pg_class') = "
                 "'accuracy table comment'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_class AS classes "
                 "WHERE classes.relname = 'accuracy_description_view' "
                 "AND pg_catalog.obj_description(classes.oid, 'pg_class') = "
                 "'accuracy view comment'") == 1));
  REQUIRE((Scalar(connection, "SELECT 'pg_class'::regclass::VARCHAR") == "1259"));
}

TEST_CASE("pg_class and pg_tables report ownership and explicit index presence",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  fixture.CreateMetadataCatalog("accuracy_owner_db");
  auto& connection = fixture.connection;
  Query(connection, "CREATE TABLE accuracy_owner_db.public.accuracy_owner_table (id BIGINT)");
  Query(connection, "CREATE TABLE accuracy_owner_db.public.accuracy_plain_table (id BIGINT)");
  Query(connection, "INSERT INTO accuracy_owner_db.public.accuracy_owner_table VALUES (1)");
  Query(connection,
        "CREATE INDEX accuracy_owner_idx ON accuracy_owner_db.public.accuracy_owner_table "
        "USING BTREE (id)");
  Query(connection,
        "CREATE VIEW accuracy_owner_db.public.accuracy_owner_view AS "
        "SELECT id FROM accuracy_owner_db.public.accuracy_owner_table");
  Query(connection, "CREATE SEQUENCE accuracy_owner_db.public.accuracy_owner_sequence");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_class "
                 "WHERE relname IN ('accuracy_owner_table', 'accuracy_plain_table', "
                 "'accuracy_owner_view', 'accuracy_owner_sequence', 'accuracy_owner_idx') "
                 "AND relowner = 1") == 5));
  REQUIRE((Scalar(connection,
                  "SELECT hasindexes FROM pg_catalog.pg_tables "
                  "WHERE schemaname = 'public' AND tablename = 'accuracy_owner_table'") == "true"));
  REQUIRE(
      (Scalar(connection,
              "SELECT hasindexes FROM pg_catalog.pg_tables "
              "WHERE schemaname = 'public' AND tablename = 'accuracy_plain_table'") == "false"));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_tables AS tables "
                 "JOIN pg_catalog.pg_roles AS roles ON roles.oid = 1 "
                 "WHERE tables.schemaname = 'public' "
                 "AND tables.tablename IN ('accuracy_owner_table', 'accuracy_plain_table') "
                 "AND tables.tableowner = roles.rolname "
                 "AND tables.tableowner = current_user") == 2));
}

TEST_CASE("pg_database omits the system catalog and owns hyleon", "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_database WHERE datname = 'system'") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_database "
                 "WHERE datname = 'hyleon' AND datdba = 1") == 1));
}

TEST_CASE("pg_tablespace assigns the default tablespace to the owner",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_tablespace "
                 "WHERE spcname = 'pg_default' AND spcowner = 1") == 1));
}

TEST_CASE("pg_extension assigns loaded extensions to the owner", "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_extension "
                 "WHERE extname = 'physical_ai' AND extowner = 1") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_extension "
                 "WHERE extowner IS NULL OR extowner <> 1") == 0));
}

TEST_CASE("pg_enum rows match the enum type and preserve label order",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection, "CREATE TYPE main.accuracy_enum_mood AS ENUM ('sad', 'happy')");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_enum AS enums "
                 "JOIN pg_catalog.pg_type AS types ON types.oid = enums.enumtypid "
                 "WHERE types.typname = 'accuracy_enum_mood'") == 2));
  REQUIRE((Count(connection,
                 "SELECT count(*) - count(enums.oid) "
                 "FROM pg_catalog.pg_enum AS enums "
                 "JOIN pg_catalog.pg_type AS types ON types.oid = enums.enumtypid "
                 "WHERE types.typname = 'accuracy_enum_mood'") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) - count(DISTINCT enums.oid) "
                 "FROM pg_catalog.pg_enum AS enums "
                 "JOIN pg_catalog.pg_type AS types ON types.oid = enums.enumtypid "
                 "WHERE types.typname = 'accuracy_enum_mood'") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_enum AS enums "
                 "JOIN pg_catalog.pg_type AS types ON types.oid = enums.enumtypid "
                 "WHERE types.typname = 'accuracy_enum_mood' "
                 "AND enums.enumlabel = 'sad' AND enums.enumsortorder = 1") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_enum AS enums "
                 "JOIN pg_catalog.pg_type AS types ON types.oid = enums.enumtypid "
                 "WHERE types.typname = 'accuracy_enum_mood' "
                 "AND enums.enumlabel = 'happy' AND enums.enumsortorder = 2") == 1));
}

TEST_CASE("pg_constraint reports primary unique check and foreign key rows",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection,
        "CREATE TABLE hyleon.main.accuracy_constraint_parent (id BIGINT PRIMARY KEY, "
        "code VARCHAR UNIQUE, amount INTEGER CHECK (amount > 0))");
  Query(connection,
        "COMMENT ON TABLE hyleon.main.accuracy_constraint_parent IS "
        "'accuracy constraint parent'");
  Query(connection,
        "COMMENT ON COLUMN hyleon.main.accuracy_constraint_parent.code IS "
        "'accuracy parent code'");
  Query(connection,
        "CREATE TABLE hyleon.main.accuracy_constraint_child (id BIGINT PRIMARY KEY, "
        "parent_id BIGINT REFERENCES hyleon.main.accuracy_constraint_parent(id))");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = constraints.conrelid "
                 "WHERE classes.relname = 'accuracy_constraint_parent' "
                 "AND constraints.contype = 'p'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = constraints.conrelid "
                 "WHERE classes.relname = 'accuracy_constraint_parent' "
                 "AND constraints.contype = 'u'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = constraints.conrelid "
                 "WHERE classes.relname = 'accuracy_constraint_parent' "
                 "AND constraints.contype = 'c'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = constraints.conrelid "
                 "WHERE classes.relname = 'accuracy_constraint_child' "
                 "AND constraints.contype = 'p'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints "
                 "JOIN pg_catalog.pg_class AS child ON child.oid = constraints.conrelid "
                 "JOIN pg_catalog.pg_class AS parent ON parent.oid = constraints.confrelid "
                 "WHERE child.relname = 'accuracy_constraint_child' "
                 "AND parent.relname = 'accuracy_constraint_parent' "
                 "AND constraints.contype = 'f' "
                 "AND constraints.conname IS NOT NULL AND constraints.conname <> '' "
                 "AND array_length(constraints.confkey, 1) = 1 "
                 "AND constraints.confkey[1] = 1") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = constraints.conrelid "
                 "WHERE classes.relname IN ('accuracy_constraint_parent', "
                 "'accuracy_constraint_child') "
                 "AND (constraints.conname IS NULL OR constraints.conname = '')") == 0));
  REQUIRE((Count(connection, "SELECT count(*) - count(oid) FROM pg_catalog.pg_constraint") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) - count(DISTINCT oid) FROM pg_catalog.pg_constraint") == 0));
}

TEST_CASE("pg_type exposes base and enum ownership and relation fields",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection, "CREATE TYPE main.accuracy_type_mood AS ENUM ('sad', 'happy')");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_type "
                 "WHERE typname = 'int8' AND typrelid = 0 AND typcategory = 'N' "
                 "AND typowner = 1 AND typelem = 0 AND typarray = 0 "
                 "AND typcollation = 0") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_type "
                 "WHERE typname = 'accuracy_type_mood' AND typcategory = 'E' "
                 "AND typrelid = 0") == 1));
  REQUIRE(
      (Count(connection, "SELECT count(*) FROM pg_catalog.pg_type WHERE typrelid IS NULL") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_type "
                 "WHERE typrelid = 0 AND typname = 'int8'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_type AS types "
                 "LEFT JOIN pg_catalog.pg_namespace AS schemas "
                 "ON schemas.oid = types.typnamespace "
                 "WHERE types.typrelid = 0 AND schemas.nspname = 'main' "
                 "AND types.typname = 'accuracy_type_mood'") == 1));
}

TEST_CASE("pg_sequence and pg_sequences expose sequence options and ownership",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection,
        "CREATE SEQUENCE hyleon.main.accuracy_sequence START 5 "
        "INCREMENT 2 MINVALUE 1 MAXVALUE 100 CYCLE");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_sequence AS sequences "
                 "JOIN pg_catalog.pg_class AS classes ON classes.oid = sequences.seqrelid "
                 "WHERE classes.relname = 'accuracy_sequence' "
                 "AND sequences.seqtypid = 20 AND sequences.seqcache = 1 "
                 "AND sequences.seqstart = 5 AND sequences.seqincrement = 2 "
                 "AND sequences.seqmin = 1 AND sequences.seqmax = 100 "
                 "AND sequences.seqcycle = true") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_sequences AS sequences "
                 "JOIN pg_catalog.pg_roles AS roles ON roles.oid = 1 "
                 "WHERE sequences.schemaname = 'main' "
                 "AND sequences.sequencename = 'accuracy_sequence' "
                 "AND sequences.sequenceowner = roles.rolname "
                 "AND sequences.sequenceowner = current_user "
                 "AND sequences.data_type = 'bigint' AND sequences.cache_size = 1 "
                 "AND sequences.start_value = 5 AND sequences.min_value = 1 "
                 "AND sequences.max_value = 100 AND sequences.increment_by = 2 "
                 "AND sequences.cycle = true") == 1));
}

TEST_CASE("pg_views and pg_get_viewdef expose user view definitions and owners",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection, "CREATE TABLE hyleon.main.accuracy_view_base (id INTEGER)");
  Query(connection,
        "CREATE VIEW hyleon.main.accuracy_view AS "
        "SELECT id FROM hyleon.main.accuracy_view_base");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_views AS views "
                 "JOIN pg_catalog.pg_roles AS roles ON roles.oid = 1 "
                 "WHERE views.schemaname = 'main' AND views.viewname = 'accuracy_view' "
                 "AND views.viewowner = roles.rolname "
                 "AND views.viewowner = current_user") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_views "
                 "WHERE schemaname = 'main' AND viewname = 'accuracy_view' "
                 "AND definition NOT ILIKE 'CREATE %' "
                 "AND definition ILIKE '%SELECT%'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_views "
                 "WHERE schemaname IN ('system', 'pg_catalog', 'information_schema')") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_views AS views "
                 "JOIN pg_catalog.pg_class AS classes "
                 "ON classes.relname = views.viewname AND classes.relkind = 'v' "
                 "WHERE views.schemaname = 'main' AND views.viewname = 'accuracy_view' "
                 "AND pg_catalog.pg_get_viewdef(classes.oid) NOT ILIKE 'CREATE %' "
                 "AND pg_catalog.pg_get_viewdef(classes.oid) ILIKE '%SELECT%'") == 1));
}

TEST_CASE("information_schema.tables stays in the current catalog and keeps comments",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection, "CREATE TABLE hyleon.main.accuracy_tables_probe (id INTEGER)");
  Query(connection,
        "COMMENT ON TABLE hyleon.main.accuracy_tables_probe IS 'accuracy table comment'");
  Query(connection,
        "CREATE VIEW hyleon.main.accuracy_tables_view AS "
        "SELECT id FROM hyleon.main.accuracy_tables_probe");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.tables "
                 "WHERE table_catalog <> current_database()") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.tables "
                 "WHERE table_catalog = current_database() "
                 "AND table_schema = 'main' AND table_name = 'accuracy_tables_probe' "
                 "AND table_type = 'BASE TABLE' "
                 "AND table_comment = 'accuracy table comment'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.tables "
                 "WHERE table_catalog = current_database() "
                 "AND table_schema = 'main' AND table_name = 'accuracy_tables_view' "
                 "AND table_type = 'VIEW'") == 1));
}

TEST_CASE("information_schema.schemata stays in the current catalog and reports owners",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection, "CREATE SCHEMA hyleon.accuracy_schema");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.schemata "
                 "WHERE catalog_name <> current_database()") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.schemata AS schemas "
                 "JOIN pg_catalog.pg_roles AS roles ON roles.oid = 1 "
                 "WHERE schemas.catalog_name = current_database() "
                 "AND schemas.schema_name = 'accuracy_schema' "
                 "AND schemas.schema_owner = roles.rolname "
                 "AND schemas.schema_owner = current_user") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.schemata AS schemas "
                 "JOIN pg_catalog.pg_roles AS roles ON roles.oid = 1 "
                 "WHERE schemas.catalog_name = current_database() "
                 "AND schemas.schema_owner <> roles.rolname") == 0));
}

TEST_CASE("information_schema.columns reports timestamp enum and numeric types",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  Query(connection, "CREATE TYPE main.accuracy_column_mood AS ENUM ('sad', 'happy')");
  Query(connection,
        "CREATE TABLE hyleon.main.accuracy_columns_probe ("
        "id INTEGER, code VARCHAR(20), body TEXT, ts TIMESTAMP, tz TIMESTAMPTZ, "
        "mood main.accuracy_column_mood, amount NUMERIC(10, 2))");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.columns "
                 "WHERE table_catalog = current_database() "
                 "AND table_schema = 'main' "
                 "AND table_name = 'accuracy_columns_probe'") == 7));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.columns "
                 "WHERE table_catalog = current_database() "
                 "AND table_schema = 'main' "
                 "AND table_name = 'accuracy_columns_probe' "
                 "AND column_name = 'code' AND data_type = 'character varying'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.columns "
                 "WHERE table_catalog = current_database() "
                 "AND table_schema = 'main' "
                 "AND table_name = 'accuracy_columns_probe' "
                 "AND column_name = 'ts' "
                 "AND data_type = 'timestamp without time zone'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.columns "
                 "WHERE table_catalog = current_database() "
                 "AND table_schema = 'main' "
                 "AND table_name = 'accuracy_columns_probe' "
                 "AND column_name = 'tz' "
                 "AND data_type = 'timestamp with time zone'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.columns "
                 "WHERE table_catalog = current_database() "
                 "AND table_schema = 'main' "
                 "AND table_name = 'accuracy_columns_probe' "
                 "AND column_name = 'mood' AND data_type = 'USER-DEFINED' "
                 "AND udt_catalog = current_database() "
                 "AND udt_schema = current_schema() "
                 "AND udt_name = 'accuracy_column_mood'") == 1));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM information_schema.columns "
                 "WHERE table_catalog = current_database() "
                 "AND table_schema = 'main' "
                 "AND table_name = 'accuracy_columns_probe' "
                 "AND column_name = 'amount' AND data_type = 'numeric' "
                 "AND numeric_precision = 10 AND numeric_scale = 2") == 1));
}

TEST_CASE("pg_index exposes list keys for single column indexes", "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  fixture.CreateMetadataCatalog("accuracy_index_db");
  auto& connection = fixture.connection;
  Query(connection,
        "CREATE TABLE accuracy_index_db.public.accuracy_index_table ("
        "id BIGINT, code VARCHAR)");
  Query(connection,
        "INSERT INTO accuracy_index_db.public.accuracy_index_table "
        "VALUES (1, 'alpha'), (2, 'beta')");
  Query(connection,
        "CREATE INDEX accuracy_index_table_code_idx "
        "ON accuracy_index_db.public.accuracy_index_table USING BTREE (code)");
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_index AS indexes "
                 "JOIN pg_catalog.pg_class AS index_classes "
                 "ON index_classes.oid = indexes.indexrelid "
                 "JOIN pg_catalog.pg_attribute AS attributes "
                 "ON attributes.attrelid = indexes.indrelid "
                 "AND attributes.attname = 'code' "
                 "WHERE index_classes.relname = 'accuracy_index_table_code_idx' "
                 "AND array_length(indexes.indkey, 1) = 1 "
                 "AND indexes.indkey[1] = attributes.attnum "
                 "AND attributes.attnum = 2 "
                 "AND indexes.indisunique = false "
                 "AND indexes.indisprimary = false") == 1));
  RequireColumnCount(connection, "pg_catalog", "pg_index", 26);
}

TEST_CASE("pg_proc assigns owners and languages to functions", "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  REQUIRE((Count(connection, "SELECT count(*) FROM pg_catalog.pg_proc") > 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_proc "
                 "WHERE proowner IS NULL OR proowner <> 1") == 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_proc "
                 "WHERE prolang IS NULL OR prolang NOT IN (12, 14)") == 0));
}

TEST_CASE("ecosystem catalog views and _pg_expandarray keep their PostgreSQL shapes",
          "[pgwire_catalog_accuracy]") {
  AccuracyFixture fixture;
  auto& connection = fixture.connection;
  RequireColumnCount(connection, "pg_catalog", "pg_opclass", 9);
  RequireColumns(connection, "pg_catalog", "pg_opclass",
                 {"oid", "opcmethod", "opcname", "opcnamespace", "opcowner", "opcfamily",
                  "opcintype", "opcdefault", "opckeytype"});
  Query(connection,
        "SELECT oid, opcmethod, opcname, opcnamespace, opcowner, opcfamily, "
        "opcintype, opcdefault, opckeytype FROM pg_catalog.pg_opclass");
  RequireColumnCount(connection, "pg_catalog", "pg_matviews", 7);
  RequireColumns(connection, "pg_catalog", "pg_matviews",
                 {"schemaname", "matviewname", "matviewowner", "tablespace", "hasindexes",
                  "ispopulated", "definition"});
  REQUIRE((Count(connection, "SELECT count(*) FROM pg_catalog.pg_matviews") == 0));
  RequireColumnCount(connection, "pg_catalog", "pg_rewrite", 8);
  RequireColumns(connection, "pg_catalog", "pg_rewrite",
                 {"oid", "rulename", "ev_class", "ev_type", "ev_enabled", "is_instead", "ev_qual",
                  "ev_action"});
  REQUIRE((Count(connection, "SELECT count(*) FROM pg_catalog.pg_rewrite") == 0));
  auto expanded = Query(connection,
                        "SELECT x, n FROM information_schema._pg_expandarray([10, 20]) "
                        "ORDER BY n");
  REQUIRE((expanded->RowCount() == 2));
  REQUIRE((expanded->Collection().GetValue(0, 0).ToString() == "10"));
  REQUIRE((expanded->Collection().GetValue(1, 0).ToString() == "1"));
  REQUIRE((expanded->Collection().GetValue(0, 1).ToString() == "20"));
  REQUIRE((expanded->Collection().GetValue(1, 1).ToString() == "2"));
}

}
