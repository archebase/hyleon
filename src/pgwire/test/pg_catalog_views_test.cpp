#include "pg_compat_fixture.hpp"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "catch.hpp"

#include "duckdb.hpp"
#include "pgwire/catalog_compat.hpp"
#include "pgwire/session.hpp"
#include "pgwire_test_support.hpp"
#include "physical_ai_extension.hpp"

namespace {

using hyleon::pgwire::testing::Query;
using hyleon::pgwire::testing::RecordingSink;
using hyleon::pgwire::testing::SessionOptionsFor;
using hyleon::pgwire::testing::StartSession;

constexpr std::string_view kRetainedRelations =
    "information_schema.character_sets\n"
    "information_schema.check_constraints\n"
    "information_schema.columns\n"
    "information_schema.constraint_column_usage\n"
    "information_schema.constraint_table_usage\n"
    "information_schema.enabled_roles\n"
    "information_schema.information_schema_catalog_name\n"
    "information_schema.key_column_usage\n"
    "information_schema.referential_constraints\n"
    "information_schema.schemata\n"
    "information_schema.sequences\n"
    "information_schema.table_constraints\n"
    "information_schema.tables\n"
    "information_schema.views\n"
    "pg_catalog.pg_am\n"
    "pg_catalog.pg_attrdef\n"
    "pg_catalog.pg_attribute\n"
    "pg_catalog.pg_auth_members\n"
    "pg_catalog.pg_available_extensions\n"
    "pg_catalog.pg_cast\n"
    "pg_catalog.pg_class\n"
    "pg_catalog.pg_collation\n"
    "pg_catalog.pg_constraint\n"
    "pg_catalog.pg_conversion\n"
    "pg_catalog.pg_database\n"
    "pg_catalog.pg_db_role_setting\n"
    "pg_catalog.pg_default_acl\n"
    "pg_catalog.pg_depend\n"
    "pg_catalog.pg_description\n"
    "pg_catalog.pg_enum\n"
    "pg_catalog.pg_event_trigger\n"
    "pg_catalog.pg_extension\n"
    "pg_catalog.pg_foreign_data_wrapper\n"
    "pg_catalog.pg_foreign_server\n"
    "pg_catalog.pg_foreign_table\n"
    "pg_catalog.pg_index\n"
    "pg_catalog.pg_indexes\n"
    "pg_catalog.pg_inherits\n"
    "pg_catalog.pg_language\n"
    "pg_catalog.pg_namespace\n"
    "pg_catalog.pg_operator\n"
    "pg_catalog.pg_policy\n"
    "pg_catalog.pg_prepared_statements\n"
    "pg_catalog.pg_proc\n"
    "pg_catalog.pg_publication\n"
    "pg_catalog.pg_publication_namespace\n"
    "pg_catalog.pg_publication_rel\n"
    "pg_catalog.pg_roles\n"
    "pg_catalog.pg_sequence\n"
    "pg_catalog.pg_sequences\n"
    "pg_catalog.pg_settings\n"
    "pg_catalog.pg_statistic_ext\n"
    "pg_catalog.pg_stats\n"
    "pg_catalog.pg_subscription\n"
    "pg_catalog.pg_tables\n"
    "pg_catalog.pg_tablespace\n"
    "pg_catalog.pg_timezone_names\n"
    "pg_catalog.pg_ts_config\n"
    "pg_catalog.pg_ts_dict\n"
    "pg_catalog.pg_ts_parser\n"
    "pg_catalog.pg_ts_template\n"
    "pg_catalog.pg_type\n"
    "pg_catalog.pg_user\n"
    "pg_catalog.pg_user_mappings\n"
    "pg_catalog.pg_views\n";

constexpr std::string_view kRemovedRelations =
    "information_schema._pg_foreign_data_wrappers\n"
    "information_schema._pg_foreign_servers\n"
    "information_schema._pg_foreign_table_columns\n"
    "information_schema._pg_foreign_tables\n"
    "information_schema._pg_user_mappings\n"
    "information_schema.administrable_role_authorizations\n"
    "information_schema.applicable_roles\n"
    "information_schema.attributes\n"
    "information_schema.check_constraint_routine_usage\n"
    "information_schema.collation_character_set_applicability\n"
    "information_schema.collations\n"
    "information_schema.column_column_usage\n"
    "information_schema.column_domain_usage\n"
    "information_schema.column_options\n"
    "information_schema.column_privileges\n"
    "information_schema.column_udt_usage\n"
    "information_schema.data_type_privileges\n"
    "information_schema.domain_constraints\n"
    "information_schema.domain_udt_usage\n"
    "information_schema.domains\n"
    "information_schema.element_types\n"
    "information_schema.foreign_data_wrapper_options\n"
    "information_schema.foreign_data_wrappers\n"
    "information_schema.foreign_server_options\n"
    "information_schema.foreign_servers\n"
    "information_schema.foreign_table_options\n"
    "information_schema.foreign_tables\n"
    "information_schema.parameters\n"
    "information_schema.role_column_grants\n"
    "information_schema.role_routine_grants\n"
    "information_schema.role_table_grants\n"
    "information_schema.role_udt_grants\n"
    "information_schema.role_usage_grants\n"
    "information_schema.routine_column_usage\n"
    "information_schema.routine_privileges\n"
    "information_schema.routine_routine_usage\n"
    "information_schema.routine_sequence_usage\n"
    "information_schema.routine_table_usage\n"
    "information_schema.routines\n"
    "information_schema.sql_features\n"
    "information_schema.sql_implementation_info\n"
    "information_schema.sql_parts\n"
    "information_schema.sql_sizing\n"
    "information_schema.table_privileges\n"
    "information_schema.transforms\n"
    "information_schema.triggered_update_columns\n"
    "information_schema.triggers\n"
    "information_schema.udt_privileges\n"
    "information_schema.usage_privileges\n"
    "information_schema.user_defined_types\n"
    "information_schema.user_mapping_options\n"
    "information_schema.user_mappings\n"
    "information_schema.view_column_usage\n"
    "information_schema.view_routine_usage\n"
    "information_schema.view_table_usage\n"
    "pg_catalog.pg_aggregate\n"
    "pg_catalog.pg_amop\n"
    "pg_catalog.pg_amproc\n"
    "pg_catalog.pg_authid\n"
    "pg_catalog.pg_available_extension_versions\n"
    "pg_catalog.pg_backend_memory_contexts\n"
    "pg_catalog.pg_config\n"
    "pg_catalog.pg_cursors\n"
    "pg_catalog.pg_file_settings\n"
    "pg_catalog.pg_group\n"
    "pg_catalog.pg_hba_file_rules\n"
    "pg_catalog.pg_ident_file_mappings\n"
    "pg_catalog.pg_init_privs\n"
    "pg_catalog.pg_largeobject\n"
    "pg_catalog.pg_largeobject_metadata\n"
    "pg_catalog.pg_locks\n"
    "pg_catalog.pg_matviews\n"
    "pg_catalog.pg_opclass\n"
    "pg_catalog.pg_opfamily\n"
    "pg_catalog.pg_parameter_acl\n"
    "pg_catalog.pg_partitioned_table\n"
    "pg_catalog.pg_policies\n"
    "pg_catalog.pg_prepared_xacts\n"
    "pg_catalog.pg_publication_tables\n"
    "pg_catalog.pg_range\n"
    "pg_catalog.pg_replication_origin\n"
    "pg_catalog.pg_replication_origin_status\n"
    "pg_catalog.pg_replication_slots\n"
    "pg_catalog.pg_rewrite\n"
    "pg_catalog.pg_rules\n"
    "pg_catalog.pg_seclabel\n"
    "pg_catalog.pg_seclabels\n"
    "pg_catalog.pg_shadow\n"
    "pg_catalog.pg_shdepend\n"
    "pg_catalog.pg_shdescription\n"
    "pg_catalog.pg_shmem_allocations\n"
    "pg_catalog.pg_shseclabel\n"
    "pg_catalog.pg_stat_activity\n"
    "pg_catalog.pg_stat_all_indexes\n"
    "pg_catalog.pg_stat_all_tables\n"
    "pg_catalog.pg_stat_archiver\n"
    "pg_catalog.pg_stat_bgwriter\n"
    "pg_catalog.pg_stat_database\n"
    "pg_catalog.pg_stat_database_conflicts\n"
    "pg_catalog.pg_stat_gssapi\n"
    "pg_catalog.pg_stat_io\n"
    "pg_catalog.pg_stat_progress_analyze\n"
    "pg_catalog.pg_stat_progress_basebackup\n"
    "pg_catalog.pg_stat_progress_cluster\n"
    "pg_catalog.pg_stat_progress_copy\n"
    "pg_catalog.pg_stat_progress_create_index\n"
    "pg_catalog.pg_stat_progress_vacuum\n"
    "pg_catalog.pg_stat_recovery_prefetch\n"
    "pg_catalog.pg_stat_replication\n"
    "pg_catalog.pg_stat_replication_slots\n"
    "pg_catalog.pg_stat_slru\n"
    "pg_catalog.pg_stat_ssl\n"
    "pg_catalog.pg_stat_subscription\n"
    "pg_catalog.pg_stat_subscription_stats\n"
    "pg_catalog.pg_stat_sys_indexes\n"
    "pg_catalog.pg_stat_sys_tables\n"
    "pg_catalog.pg_stat_user_functions\n"
    "pg_catalog.pg_stat_user_indexes\n"
    "pg_catalog.pg_stat_user_tables\n"
    "pg_catalog.pg_stat_wal\n"
    "pg_catalog.pg_stat_wal_receiver\n"
    "pg_catalog.pg_stat_xact_all_tables\n"
    "pg_catalog.pg_stat_xact_sys_tables\n"
    "pg_catalog.pg_stat_xact_user_functions\n"
    "pg_catalog.pg_stat_xact_user_tables\n"
    "pg_catalog.pg_statio_all_indexes\n"
    "pg_catalog.pg_statio_all_sequences\n"
    "pg_catalog.pg_statio_all_tables\n"
    "pg_catalog.pg_statio_sys_indexes\n"
    "pg_catalog.pg_statio_sys_sequences\n"
    "pg_catalog.pg_statio_sys_tables\n"
    "pg_catalog.pg_statio_user_indexes\n"
    "pg_catalog.pg_statio_user_sequences\n"
    "pg_catalog.pg_statio_user_tables\n"
    "pg_catalog.pg_statistic\n"
    "pg_catalog.pg_statistic_ext_data\n"
    "pg_catalog.pg_stats_ext\n"
    "pg_catalog.pg_stats_ext_exprs\n"
    "pg_catalog.pg_subscription_rel\n"
    "pg_catalog.pg_timezone_abbrevs\n"
    "pg_catalog.pg_transform\n"
    "pg_catalog.pg_trigger\n"
    "pg_catalog.pg_ts_config_map\n"
    "pg_catalog.pg_user_mapping\n";

std::vector<std::string> RelationNames(std::string_view text) {
  std::vector<std::string> names;
  std::istringstream stream{std::string(text)};
  std::string name;
  while (std::getline(stream, name)) {
    if (!name.empty()) {
      names.push_back(name);
    }
  }
  return names;
}

struct CatalogViewsFixture {
  duckdb::DBConfig config;
  duckdb::shared_ptr<duckdb::DuckDB> database;
  duckdb::Connection connection;

  CatalogViewsFixture() : database(MakeDatabase(config)), connection(*database) {
    database->LoadStaticExtension<duckdb::PhysicalAiExtension>();
    auto grammar = connection.Query("SET active_grammar_extensions = ['physical_ai']");
    REQUIRE((grammar != nullptr && !grammar->HasError()));
    auto attached = connection.Query("ATTACH ':memory:' AS hyleon");
    REQUIRE((attached != nullptr && !attached->HasError()));
    auto selected = connection.Query("USE hyleon");
    REQUIRE((selected != nullptr && !selected->HasError()));
    std::string error;
    const bool installed = hyleon::pgwire::InstallCatalogCompatibility(connection, "hyleon", error);
    INFO(error);
    REQUIRE(installed);
  }

  static duckdb::shared_ptr<duckdb::DuckDB> MakeDatabase(duckdb::DBConfig& config) {
    config.options.maximum_threads = 2;
    return duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr, &config);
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

void RequireNoColumn(duckdb::Connection& connection, const std::string& schema,
                     const std::string& table, const std::string& column) {
  const std::string count = Scalar(
      connection, "SELECT count(*) FROM duckdb_columns() WHERE schema_name = '" + schema +
                      "' AND table_name = '" + table + "' AND column_name = '" + column + "'");
  INFO(schema << "." << table << "." << column);
  REQUIRE((count == "0"));
}

void RequireColumns(duckdb::Connection& connection, const std::string& schema,
                    const std::string& table, std::initializer_list<const char*> columns) {
  for (const char* const column : columns) {
    RequireColumn(connection, schema, table, column);
  }
}

void RequireRemovedViewAbsent(const std::string& name, RecordingSink& sink,
                              hyleon::pgwire::Session& session) {
  INFO(name);
  sink.Reset();
  session.SimpleQuery("SELECT count(*) FROM " + name, sink);
  REQUIRE((sink.ErrorSqlState() == "42P01"));
}

std::unique_ptr<hyleon::pgwire::Session> OpenSession(const CatalogViewsFixture& fixture,
                                                     RecordingSink& sink,
                                                     const std::string& application_name) {
  auto session =
      StartSession(fixture.database, SessionOptionsFor("hyleon", "hyleon"), application_name, sink);
  REQUIRE((session != nullptr));
  return session;
}

TEST_CASE("the retained PostgreSQL 16 relations are queryable", "[pgwire_catalog_views]") {
  CatalogViewsFixture fixture;
  const std::vector<std::string> names = RelationNames(kRetainedRelations);
  REQUIRE((names.size() == 65));
  for (const std::string& name : names) {
    INFO(name);
    auto result = Query(fixture.connection, "SELECT count(*) FROM " + name);
    REQUIRE((result->RowCount() == 1));
  }
}

TEST_CASE("the removed PostgreSQL system relations are absent", "[pgwire_catalog_views]") {
  const CatalogViewsFixture fixture;
  RecordingSink sink;
  auto session = OpenSession(fixture, sink, "catalog_views_removed");
  const std::vector<std::string> names = RelationNames(kRemovedRelations);
  REQUIRE((names.size() == 144));
  for (const std::string& name : names) {
    RequireRemovedViewAbsent(name, sink, *session);
  }
}

TEST_CASE("the new retained system views return real data", "[pgwire_catalog_views]") {
  CatalogViewsFixture fixture;
  auto& connection = fixture.connection;
  REQUIRE((Count(connection, "SELECT count(*) FROM pg_catalog.pg_available_extensions") > 0));
  REQUIRE((Count(connection,
                 "SELECT count(*) FROM pg_catalog.pg_available_extensions "
                 "WHERE name IS NOT NULL") > 0));
  const auto users = Query(connection,
                           "SELECT usename, passwd FROM pg_catalog.pg_user "
                           "WHERE usename = 'hyleon'");
  REQUIRE((users->RowCount() == 1));
  REQUIRE((users->Collection().GetValue(0, 0).ToString() == std::string("hyleon")));
  REQUIRE((users->Collection().GetValue(1, 0).ToString() == std::string("********")));
  const int64_t timezones = Count(connection, "SELECT count(*) FROM pg_catalog.pg_timezone_names");
  REQUIRE(((timezones == 0 || timezones == 638)));
  REQUIRE((Scalar(connection,
                  "SELECT catalog_name FROM information_schema."
                  "information_schema_catalog_name") == "hyleon"));
  Query(connection,
        "CREATE SEQUENCE hyleon.main.catalog_views_sequence START 5 "
        "INCREMENT 2 MINVALUE 1 MAXVALUE 100 CYCLE");
  const auto sequences =
      Query(connection,
            "SELECT sequence_catalog, sequence_schema, sequence_name, data_type, "
            "start_value, minimum_value, maximum_value, increment, cycle_option "
            "FROM information_schema.sequences WHERE sequence_name = "
            "'catalog_views_sequence'");
  REQUIRE((sequences->RowCount() == 1));
  REQUIRE((sequences->Collection().GetValue(0, 0).ToString() == std::string("hyleon")));
  REQUIRE((sequences->Collection().GetValue(1, 0).ToString() == std::string("main")));
  REQUIRE(
      (sequences->Collection().GetValue(2, 0).ToString() == std::string("catalog_views_sequence")));
  REQUIRE((sequences->Collection().GetValue(3, 0).ToString() == std::string("bigint")));
  REQUIRE((sequences->Collection().GetValue(4, 0).ToString() == std::string("5")));
  REQUIRE((sequences->Collection().GetValue(5, 0).ToString() == std::string("1")));
  REQUIRE((sequences->Collection().GetValue(6, 0).ToString() == std::string("100")));
  REQUIRE((sequences->Collection().GetValue(7, 0).ToString() == std::string("2")));
  REQUIRE((sequences->Collection().GetValue(8, 0).ToString() == std::string("YES")));
  RecordingSink sink;
  auto session = OpenSession(fixture, sink, "catalog_views_enabled_roles");
  sink.Reset();
  session->SimpleQuery("SELECT role_name FROM information_schema.enabled_roles", sink);
  INFO(sink.ErrorMessage());
  REQUIRE((sink.ErrorSqlState().empty()));
  REQUIRE((sink.FirstTextValue() == std::string("hyleon")));
}

TEST_CASE("pg_constraint reports primary key and unique constraints", "[pgwire_catalog_views]") {
  CatalogViewsFixture fixture;
  auto& connection = fixture.connection;
  Query(connection,
        "CREATE TABLE hyleon.main.catalog_constraint_probe (id "
        "BIGINT PRIMARY KEY, "
        "label VARCHAR UNIQUE, note VARCHAR NOT NULL)");
  const auto constraints =
      Query(connection,
            "SELECT constraints.contype, constraints.conkey FROM "
            "pg_catalog.pg_constraint AS constraints JOIN pg_catalog.pg_class AS "
            "classes ON classes.oid = constraints.conrelid WHERE "
            "classes.relname = 'catalog_constraint_probe'");
  REQUIRE((constraints->RowCount() == 2));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints JOIN "
                  "pg_catalog.pg_class AS classes ON classes.oid = "
                  "constraints.conrelid "
                  "WHERE classes.relname = 'catalog_constraint_probe' AND "
                  "constraints.contype = 'p' AND constraints.conname <> '' AND "
                  "constraints.conrelid = classes.oid AND constraints.conkey[1] = 1 "
                  "AND "
                  "array_length(constraints.conkey, 1) = 1") == "1"));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints JOIN "
                  "pg_catalog.pg_class AS classes ON classes.oid = "
                  "constraints.conrelid "
                  "WHERE classes.relname = 'catalog_constraint_probe' AND "
                  "constraints.contype = 'u' AND constraints.conname <> '' AND "
                  "constraints.conrelid = classes.oid AND constraints.conkey[1] = 2 "
                  "AND "
                  "array_length(constraints.conkey, 1) = 1") == "1"));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM pg_catalog.pg_constraint AS constraints JOIN "
                  "pg_catalog.pg_class AS classes ON classes.oid = "
                  "constraints.conrelid "
                  "WHERE classes.relname = 'catalog_constraint_probe' AND "
                  "constraints.contype NOT IN ('p', 'u')") == "0"));
}

TEST_CASE("pg_catalog views keep PostgreSQL 16 shapes and ownership", "[pgwire_catalog_views]") {
  CatalogViewsFixture fixture;
  auto& connection = fixture.connection;
  Query(connection, "CREATE TABLE hyleon.main.catalog_owner_probe (id INTEGER)");
  REQUIRE((Scalar(connection,
                  "SELECT datdba FROM pg_catalog.pg_database WHERE datname = "
                  "'hyleon'") == "1"));
  REQUIRE(
      (Scalar(connection, "SELECT count(*) FROM pg_catalog.pg_database WHERE datdba <> 1") == "0"));
  REQUIRE((Scalar(connection,
                  "SELECT nspowner FROM pg_catalog.pg_namespace WHERE nspname = "
                  "'main'") == "1"));
  REQUIRE((Scalar(connection, "SELECT count(*) FROM pg_catalog.pg_namespace WHERE nspowner <> 1") ==
           "0"));
  RequireColumnCount(connection, "pg_catalog", "pg_class", 40);
  RequireColumnCount(connection, "pg_catalog", "pg_index", 26);
  RequireColumnCount(connection, "pg_catalog", "pg_stats", 17);
  RequireColumnCount(connection, "pg_catalog", "pg_tables", 8);
  RequireColumnCount(connection, "pg_catalog", "pg_database", 22);
  RequireColumnCount(connection, "pg_catalog", "pg_namespace", 7);
  RequireColumn(connection, "pg_catalog", "pg_namespace", "catalog_name");
  RequireNoColumn(connection, "pg_catalog", "pg_namespace", "nscatalog");
}

TEST_CASE("Hyleon extension columns use lower snake_case names", "[pgwire_catalog_views]") {
  CatalogViewsFixture fixture;
  auto& connection = fixture.connection;
  RequireColumns(connection, "pg_catalog", "pg_class",
                 {"state", "location", "dataset_version", "fragments", "disk_bytes",
                  "purge_started_at", "fragments_json"});
  RequireColumns(connection, "pg_catalog", "pg_database",
                 {"location", "storage", "ownership", "endpoint", "state"});
  RequireColumns(connection, "pg_catalog", "pg_index",
                 {"index_type", "columns", "rows_indexed", "size_bytes", "details"});
  RequireColumns(connection, "pg_catalog", "pg_stats", {"min_value", "max_value", "catalog_name"});
  RequireColumns(connection, "pg_catalog", "pg_namespace", {"location", "state", "catalog_name"});
}

TEST_CASE("pg_proc exposes the PostgreSQL 16 function catalog", "[pgwire_catalog_views]") {
  CatalogViewsFixture fixture;
  auto& connection = fixture.connection;
  RequireColumnCount(connection, "pg_catalog", "pg_proc", 30);
  RequireNoColumn(connection, "pg_catalog", "pg_proc", "proisagg");
  REQUIRE((Count(connection, "SELECT count(*) FROM pg_catalog.pg_proc") > 0));
  REQUIRE(
      (Count(connection, "SELECT count(*) FROM pg_catalog.pg_proc WHERE proname IS NOT NULL") > 0));
}

TEST_CASE("information_schema tables and columns use lower comment columns",
          "[pgwire_catalog_views]") {
  CatalogViewsFixture fixture;
  auto& connection = fixture.connection;
  Query(connection, "CREATE TABLE hyleon.main.catalog_comment_probe (id INTEGER)");
  Query(connection, "COMMENT ON TABLE hyleon.main.catalog_comment_probe IS 'table comment'");
  Query(connection,
        "COMMENT ON COLUMN hyleon.main.catalog_comment_probe.id IS "
        "'column comment'");
  RequireColumnCount(connection, "information_schema", "tables", 13);
  RequireColumnCount(connection, "information_schema", "columns", 45);
  RequireColumn(connection, "information_schema", "tables", "table_comment");
  RequireNoColumn(connection, "information_schema", "tables", "TABLE_COMMENT");
  RequireColumn(connection, "information_schema", "columns", "column_comment");
  RequireNoColumn(connection, "information_schema", "columns", "COLUMN_COMMENT");
  REQUIRE((Scalar(connection,
                  "SELECT table_comment FROM information_schema.tables WHERE "
                  "table_name = 'catalog_comment_probe'") == "table comment"));
  REQUIRE(
      (Scalar(connection,
              "SELECT column_comment FROM information_schema.columns WHERE "
              "table_name = 'catalog_comment_probe' AND column_name = 'id'") == "column comment"));
}

}  // namespace
