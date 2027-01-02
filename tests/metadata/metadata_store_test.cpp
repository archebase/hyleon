#include "hyleon/metadata/metadata_store.hpp"
#if defined(__linux__)
#include <bits/types/idtype_t.h>
#include <bits/types/siginfo_t.h>
#include <bits/waitflags.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#endif
#include <algorithm>
#include "detail/ddl.hpp"
#include "detail/failure.hpp"
#include "detail/format.hpp"
#include "detail/sql_catalog.hpp"
#include "detail/transaction.hpp"
#include "hyleon/metadata/metadata_counters.hpp"
#include "hyleon/metadata/metadata_types.hpp"
#include "hyleon/metadata/partition_commit.hpp"

#include <libpq-fe.h>

#include "duckdb.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/failure/transaction_failure.hpp"
#include "hyleon/testing/test_config.hpp"

#include <signal.h>
#include <stdlib.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <typeinfo>
#include <vector>

#if !defined(_WIN32)
#if defined(__linux__)
#include <fcntl.h>
#include <spawn.h>
#endif
#include <unistd.h>
#include "catch.hpp"

using namespace ::hyleon::common;
using namespace ::hyleon::metadata;
using namespace ::hyleon::testing;

#endif

namespace {

void Stamp(const char* stage) {
  const auto now = std::chrono::system_clock::now();
  const auto seconds = std::chrono::duration<double>(now.time_since_epoch()).count();
  std::cout << "[metadata-timing] " << std::left << std::setw(16) << stage << ' ' << std::fixed
            << std::setprecision(3) << seconds << std::defaultfloat << std::right << '\n'
            << std::flush;
}

using ::hyleon::metadata::CatalogInfo;
using ::hyleon::metadata::CatalogOwnership;
using ::hyleon::metadata::CatalogStorage;
using ::hyleon::metadata::IndexInfo;
using ::hyleon::metadata::MetadataBackend;
using ::hyleon::metadata::MetadataConfig;
using ::hyleon::metadata::MetadataError;
using ::hyleon::metadata::MetadataStore;
using ::hyleon::metadata::PartitionInfo;
using ::hyleon::metadata::PartitionSpecInfo;
using ::hyleon::metadata::PrivilegeInfo;
using ::hyleon::metadata::RoleInfo;
using ::hyleon::metadata::RoleMemberInfo;
using ::hyleon::metadata::RoleUpdate;
using ::hyleon::metadata::SchemaInfo;
using ::hyleon::metadata::StatisticsInfo;
using ::hyleon::metadata::TableInfo;
using ::hyleon::metadata::TableUpdateResult;
using ::hyleon::metadata::WriteResult;

const char* TestEnvironment(const char* name) {
  return std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
}

std::filesystem::path ScratchDirectory() {
  const char* const directory = TestEnvironment("HYLEON_METADATA_TEST_SCRATCH_DIR");
  if (directory != nullptr && *directory != '\0') {
    const std::filesystem::path scratch(directory);
    std::error_code error;
    std::filesystem::create_directories(scratch, error);
    return scratch;
  }
  return std::filesystem::temp_directory_path();
}

std::filesystem::path ScratchPath(const std::string& name) {
  return ScratchDirectory() / name;
}

std::optional<std::string> MetadataTestDsn() {
  auto dsn = hyleon::testing::TestConfigString("metadata", "dsn");
  if (dsn && !dsn->empty()) {
    return dsn;
  }
  const char* const environment = TestEnvironment("HYLEON_METADATA_TEST_DSN");
  if (environment != nullptr && *environment != '\0') {
    return std::string(environment);
  }
  return dsn;
}

bool MetadataTestRequiresPostgres() {
  if (const auto required = hyleon::testing::TestConfigBool("metadata", "require_postgres")) {
    return *required;
  }
  const char* const environment = TestEnvironment("HYLEON_METADATA_TEST_REQUIRE_POSTGRES");
  return environment != nullptr && std::string_view(environment) == "1";
}

IndexInfo IndexOn(int64_t table_id, const std::string& name, const std::string& index_type) {
  IndexInfo index;
  index.table_id = table_id;
  index.name = name;
  index.index_type = index_type;
  index.columns_json = R"(["id"])";
  index.params_json = "{}";
  index.details_json = "{}";
  return index;
}

void RemoveScratchDatabase(const std::filesystem::path& path) {
  std::filesystem::remove(path);
  std::filesystem::remove(path.string() + ".wal");
}

struct RegistryState {
  int64_t hyleon_tables = 0;
  int64_t hyleon_sequences = 0;
  bool version_table_present = false;
  int64_t schema_version = -1;
};

int64_t Scalar(duckdb::Connection& connection, const std::string& statement) {
  auto result = connection.Query(statement);
  if (::hyleon::common::Failed(result.get()) || result->RowCount() == 0) {
    return -1;
  }
  return result->Collection().GetValue(0, 0).GetValue<int64_t>();
}

RegistryState ReadRegistryState(const std::filesystem::path& path) {
  RegistryState state;
  duckdb::DuckDB database(path.string());
  duckdb::Connection connection(database);
  state.hyleon_tables = Scalar(connection,
                               "SELECT count(*) FROM duckdb_tables() "
                               "WHERE substr(table_name, 1, 7) = 'hyleon_' "
                               "AND database_name = current_database() "
                               "AND schema_name = current_schema()");
  state.hyleon_sequences = Scalar(connection,
                                  "SELECT count(*) FROM duckdb_sequences() "
                                  "WHERE substr(sequence_name, 1, 7) = 'hyleon_' "
                                  "AND database_name = current_database() "
                                  "AND schema_name = current_schema()");
  state.version_table_present =
      Scalar(connection,
             "SELECT count(*) FROM duckdb_tables() WHERE table_name = 'hyleon_metadata_version' "
             "AND database_name = current_database() "
             "AND schema_name = current_schema()") > 0;
  if (state.version_table_present) {
    state.schema_version = Scalar(connection, "SELECT schema_version FROM hyleon_metadata_version");
  }
  return state;
}

struct StaleSchemaRegistry {
  void Write(int64_t schema_version) const {
    Remove();
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    CreateVersionTable(connection);
    connection.Query("INSERT INTO hyleon_metadata_version VALUES (1, " +
                     std::to_string(schema_version) + ", '2020-01-01T00:00:00Z')");
  }

  void WriteWithoutVersion() const {
    Remove();
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    CreateVersionTable(connection);
  }

  void WriteWithoutVersionTable() const {
    Remove();
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    connection.Query("CREATE TABLE hyleon_catalog (id BIGINT, name TEXT)");
  }

  void WriteFresh() const {
    Remove();
  }

  void WriteLegacyVersionNineLayout() const {
    Remove();
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    std::string ddl = ::hyleon::metadata::MetadataSchemaDdl(MetadataBackend::Duckdb);
    for (std::size_t at = ddl.find("hyleon_"); at != std::string::npos;
         at = ddl.find("hyleon_", at + 7)) {
      ddl.replace(at, 7, "alloy_");
    }
    auto created = connection.Query(ddl);
    REQUIRE((!created->HasError()));
    for (const char* const table : {"alloy_role", "alloy_role_member", "alloy_privilege"}) {
      connection.Query(std::string("DROP TABLE ") + table);
    }
    for (const char* const sequence : {"alloy_role_id_seq", "alloy_role_member_id_seq"}) {
      connection.Query(std::string("DROP SEQUENCE ") + sequence);
    }
    for (const char* const table : {"alloy_catalog", "alloy_schema", "alloy_table"}) {
      connection.Query(std::string("ALTER TABLE ") + table + " DROP COLUMN owner_id");
    }
    connection.Query(
        "INSERT INTO alloy_metadata_version (id, schema_version, updated_at) "
        "VALUES (1, 9, '2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO alloy_catalog (name, location, storage, ownership, endpoint, deleted, "
        "purge_started_at, created_at, updated_at) VALUES ('legacy', '/data/legacy', 'local', "
        "'managed', '', FALSE, '', '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO alloy_schema (catalog_id, name, location, deleted, purge_started_at, "
        "created_at, updated_at) SELECT id, 'public', 'public', FALSE, '', "
        "'2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z' FROM alloy_catalog WHERE name = 'legacy'");
    connection.Query(
        "INSERT INTO alloy_table (schema_id, name, location, snapshot_id, version, deleted, "
        "statistics_retention, purge_started_at, created_at, updated_at) SELECT id, 'events', "
        "'/data/legacy/events', 's1', 1, FALSE, 0, '', '2020-01-01T00:00:00Z', "
        "'2020-01-01T00:00:00Z' FROM alloy_schema WHERE name = 'public'");
  }

  void WriteVersionTenLayout() const {
    Remove();
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    auto created = connection.Query(::hyleon::metadata::MetadataSchemaDdl(MetadataBackend::Duckdb));
    REQUIRE((!created->HasError()));
    for (const char* const table : {"hyleon_role", "hyleon_role_member", "hyleon_privilege"}) {
      connection.Query(std::string("DROP TABLE ") + table);
    }
    for (const char* const sequence : {"hyleon_role_id_seq", "hyleon_role_member_id_seq"}) {
      connection.Query(std::string("DROP SEQUENCE ") + sequence);
    }
    for (const char* const table : {"hyleon_catalog", "hyleon_schema", "hyleon_table"}) {
      connection.Query(std::string("ALTER TABLE ") + table + " DROP COLUMN owner_id");
    }
    connection.Query("INSERT INTO hyleon_metadata_version VALUES (1, 10, '2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO hyleon_catalog (name, location, storage, ownership, endpoint, deleted, "
        "purge_started_at, created_at, updated_at) VALUES ('legacy10', '/data/legacy10', "
        "'local', 'managed', '', FALSE, '', '2020-01-01T00:00:00Z', "
        "'2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO hyleon_schema (catalog_id, name, location, deleted, purge_started_at, "
        "created_at, updated_at) SELECT id, 'public', 'public', FALSE, '', "
        "'2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z' FROM hyleon_catalog "
        "WHERE name = 'legacy10'");
    connection.Query(
        "INSERT INTO hyleon_table (schema_id, name, location, snapshot_id, version, deleted, "
        "statistics_retention, purge_started_at, created_at, updated_at, dataset_version, "
        "fragments_json, catalog_fragments_json, fragments_version) SELECT id, 'events', "
        "'/data/legacy10/events', 's1', 1, FALSE, 0, '', '2020-01-01T00:00:00Z', "
        "'2020-01-01T00:00:00Z', 0, '', '', 0 FROM hyleon_schema WHERE name = 'public' "
        "AND catalog_id = (SELECT id FROM hyleon_catalog WHERE name = 'legacy10')");
  }

  void WriteVersionFiveLayout() const {
    Remove();
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    CreateVersionTable(connection);
    connection.Query("INSERT INTO hyleon_metadata_version VALUES (1, 5, '2020-01-01T00:00:00Z')");
    for (const char* const sequence : {"hyleon_catalog_id_seq", "hyleon_schema_id_seq",
                                       "hyleon_table_id_seq", "hyleon_function_id_seq"}) {
      connection.Query(std::string("CREATE SEQUENCE ") + sequence);
    }
    connection.Query(
        "CREATE TABLE hyleon_catalog (id BIGINT PRIMARY KEY DEFAULT nextval("
        "'hyleon_catalog_id_seq'), name TEXT NOT NULL UNIQUE, location TEXT NOT NULL, "
        "storage TEXT NOT NULL, ownership TEXT NOT NULL, endpoint TEXT NOT NULL DEFAULT '', "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, created_at TEXT NOT NULL, "
        "updated_at TEXT NOT NULL)");
    connection.Query(
        "CREATE TABLE hyleon_schema (id BIGINT PRIMARY KEY DEFAULT "
        "nextval('hyleon_schema_id_seq'), "
        "catalog_id BIGINT NOT NULL, name TEXT NOT NULL, location TEXT NOT NULL, "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, created_at TEXT NOT NULL, "
        "updated_at TEXT NOT NULL, UNIQUE (catalog_id, name))");
    connection.Query(
        "CREATE TABLE hyleon_table (id BIGINT PRIMARY KEY DEFAULT nextval('hyleon_table_id_seq'), "
        "schema_id BIGINT NOT NULL, name TEXT NOT NULL, location TEXT NOT NULL, "
        "snapshot_id TEXT NOT NULL DEFAULT '', version BIGINT NOT NULL DEFAULT 1, "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, created_at TEXT NOT NULL, "
        "updated_at TEXT NOT NULL, UNIQUE (schema_id, name))");
    connection.Query(
        "CREATE TABLE hyleon_table_statistics (table_id BIGINT NOT NULL, snapshot_id TEXT NOT "
        "NULL, "
        "row_count BIGINT NOT NULL, column_statistics TEXT NOT NULL DEFAULT '', "
        "collected_at TEXT NOT NULL, PRIMARY KEY (table_id, snapshot_id))");
    connection.Query(
        "CREATE TABLE hyleon_partitioned_table (table_id BIGINT PRIMARY KEY, "
        "partition_column TEXT NOT NULL, partition_method TEXT NOT NULL, "
        "boundary_policy TEXT NOT NULL DEFAULT '', created_at TEXT NOT NULL, "
        "updated_at TEXT NOT NULL)");
    connection.Query(
        "CREATE TABLE hyleon_partition (table_id BIGINT NOT NULL, partition_name TEXT NOT NULL, "
        "lower_bound BIGINT NOT NULL, upper_bound BIGINT NOT NULL, location TEXT NOT NULL, "
        "dataset_version BIGINT NOT NULL DEFAULT 0, row_count BIGINT NOT NULL DEFAULT 0, "
        "fragment_count BIGINT NOT NULL DEFAULT 0, status TEXT NOT NULL DEFAULT 'ACTIVE', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL, "
        "PRIMARY KEY (table_id, partition_name))");
    connection.Query(
        "CREATE TABLE hyleon_function (id BIGINT PRIMARY KEY DEFAULT nextval("
        "'hyleon_function_id_seq'), name TEXT NOT NULL UNIQUE, argument_types TEXT NOT NULL, "
        "return_type TEXT NOT NULL, library TEXT NOT NULL, content_digest TEXT NOT NULL, "
        "disabled BOOLEAN NOT NULL DEFAULT FALSE, restore_error TEXT NOT NULL DEFAULT '', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL)");
  }

  void WriteVersionSixLayout() const {
    Remove();
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    CreateVersionTable(connection);
    connection.Query("INSERT INTO hyleon_metadata_version VALUES (1, 6, '2020-01-01T00:00:00Z')");
    for (const char* const sequence :
         {"hyleon_catalog_id_seq", "hyleon_schema_id_seq", "hyleon_table_id_seq",
          "hyleon_index_id_seq", "hyleon_function_id_seq"}) {
      connection.Query(std::string("CREATE SEQUENCE ") + sequence);
    }
    connection.Query(
        "CREATE TABLE hyleon_catalog (id BIGINT PRIMARY KEY DEFAULT nextval("
        "'hyleon_catalog_id_seq'), name TEXT NOT NULL UNIQUE, location TEXT NOT NULL, "
        "storage TEXT NOT NULL, ownership TEXT NOT NULL, endpoint TEXT NOT NULL DEFAULT '', "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, purge_started_at TEXT NOT NULL DEFAULT '', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL)");
    connection.Query(
        "CREATE TABLE hyleon_schema (id BIGINT PRIMARY KEY DEFAULT "
        "nextval('hyleon_schema_id_seq'), "
        "catalog_id BIGINT NOT NULL, name TEXT NOT NULL, location TEXT NOT NULL, "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, purge_started_at TEXT NOT NULL DEFAULT '', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL, UNIQUE (catalog_id, name))");
    connection.Query(
        "CREATE TABLE hyleon_table (id BIGINT PRIMARY KEY DEFAULT nextval('hyleon_table_id_seq'), "
        "schema_id BIGINT NOT NULL, name TEXT NOT NULL, location TEXT NOT NULL, "
        "snapshot_id TEXT NOT NULL DEFAULT '', version BIGINT NOT NULL DEFAULT 1, "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, statistics_retention BIGINT NOT NULL DEFAULT 0, "
        "purge_started_at TEXT NOT NULL DEFAULT '', created_at TEXT NOT NULL, "
        "updated_at TEXT NOT NULL, UNIQUE (schema_id, name))");
    connection.Query(
        "CREATE TABLE hyleon_index (id BIGINT PRIMARY KEY DEFAULT nextval('hyleon_index_id_seq'), "
        "table_id BIGINT NOT NULL, name TEXT NOT NULL UNIQUE, index_type TEXT NOT NULL, "
        "columns_json TEXT NOT NULL DEFAULT '', params_json TEXT NOT NULL DEFAULT '', "
        "rows_indexed BIGINT NOT NULL DEFAULT 0, size_bytes BIGINT NOT NULL DEFAULT 0, "
        "details_json TEXT NOT NULL DEFAULT '', deleted BOOLEAN NOT NULL DEFAULT FALSE, "
        "version BIGINT NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL)");
    connection.Query(
        "CREATE TABLE hyleon_table_statistics (table_id BIGINT NOT NULL, snapshot_id TEXT NOT "
        "NULL, "
        "row_count BIGINT NOT NULL, column_statistics TEXT NOT NULL DEFAULT '', "
        "collected_at TEXT NOT NULL, PRIMARY KEY (table_id, snapshot_id))");
    connection.Query(
        "CREATE TABLE hyleon_function (id BIGINT PRIMARY KEY DEFAULT nextval("
        "'hyleon_function_id_seq'), name TEXT NOT NULL UNIQUE, argument_types TEXT NOT NULL, "
        "return_type TEXT NOT NULL, library TEXT NOT NULL, content_digest TEXT NOT NULL, "
        "disabled BOOLEAN NOT NULL DEFAULT FALSE, restore_error TEXT NOT NULL DEFAULT '', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL)");
    connection.Query(
        "INSERT INTO hyleon_catalog (id, name, location, storage, ownership, endpoint, deleted, "
        "purge_started_at, created_at, updated_at) VALUES (1, 'legacy', '/data/legacy', 'local', "
        "'managed', '', FALSE, '', '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO hyleon_schema (id, catalog_id, name, location, deleted, purge_started_at, "
        "created_at, updated_at) VALUES (1, 1, 'public', 'public', FALSE, '', "
        "'2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO hyleon_table (id, schema_id, name, location, snapshot_id, version, deleted, "
        "statistics_retention, purge_started_at, created_at, updated_at) VALUES (1, 1, 'events', "
        "'public/events.lance', 's1', 1, FALSE, 0, '', '2020-01-01T00:00:00Z', "
        "'2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO hyleon_index (id, table_id, name, index_type, columns_json, params_json, "
        "rows_indexed, size_bytes, details_json, deleted, version, created_at, updated_at) "
        "VALUES (1, 1, 'legacy_by_id', 'BTREE', '[\"id\"]', '{}', 0, 0, '{}', FALSE, 1, "
        "'2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z')");
  }

  void WriteVersionEightLayout() const {
    Remove();
    duckdb::DuckDB database(path.string());
    duckdb::Connection connection(database);
    CreateVersionTable(connection);
    connection.Query("INSERT INTO hyleon_metadata_version VALUES (1, 8, '2020-01-01T00:00:00Z')");
    for (const char* const sequence :
         {"hyleon_catalog_id_seq", "hyleon_schema_id_seq", "hyleon_table_id_seq",
          "hyleon_index_id_seq", "hyleon_function_id_seq"}) {
      connection.Query(std::string("CREATE SEQUENCE ") + sequence);
    }
    connection.Query(
        "CREATE TABLE hyleon_catalog (id BIGINT PRIMARY KEY DEFAULT nextval("
        "'hyleon_catalog_id_seq'), name TEXT NOT NULL UNIQUE, location TEXT NOT NULL, "
        "storage TEXT NOT NULL, ownership TEXT NOT NULL, endpoint TEXT NOT NULL DEFAULT '', "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, purge_started_at TEXT NOT NULL DEFAULT '', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL)");
    connection.Query(
        "CREATE TABLE hyleon_schema (id BIGINT PRIMARY KEY DEFAULT "
        "nextval('hyleon_schema_id_seq'), "
        "catalog_id BIGINT NOT NULL, name TEXT NOT NULL, location TEXT NOT NULL, "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, purge_started_at TEXT NOT NULL DEFAULT '', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL, UNIQUE (catalog_id, name))");
    connection.Query(
        "CREATE TABLE hyleon_table (id BIGINT PRIMARY KEY DEFAULT nextval('hyleon_table_id_seq'), "
        "schema_id BIGINT NOT NULL, name TEXT NOT NULL, location TEXT NOT NULL, "
        "snapshot_id TEXT NOT NULL DEFAULT '', version BIGINT NOT NULL DEFAULT 1, "
        "deleted BOOLEAN NOT NULL DEFAULT FALSE, statistics_retention BIGINT NOT NULL DEFAULT 0, "
        "purge_started_at TEXT NOT NULL DEFAULT '', created_at TEXT NOT NULL, "
        "updated_at TEXT NOT NULL, dataset_version BIGINT NOT NULL DEFAULT 0, "
        "fragments_json TEXT NOT NULL DEFAULT '', catalog_fragments_json TEXT NOT NULL DEFAULT '', "
        "fragments_version BIGINT NOT NULL DEFAULT 0, UNIQUE (schema_id, name))");
    connection.Query(
        "CREATE TABLE hyleon_index (id BIGINT PRIMARY KEY DEFAULT nextval('hyleon_index_id_seq'), "
        "table_id BIGINT NOT NULL, name TEXT NOT NULL UNIQUE, index_type TEXT NOT NULL, "
        "columns_json TEXT NOT NULL DEFAULT '', params_json TEXT NOT NULL DEFAULT '', "
        "rows_indexed BIGINT NOT NULL DEFAULT 0, size_bytes BIGINT NOT NULL DEFAULT 0, "
        "details_json TEXT NOT NULL DEFAULT '', deleted BOOLEAN NOT NULL DEFAULT FALSE, "
        "version BIGINT NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL, "
        "dataset_version BIGINT NOT NULL DEFAULT 0, metadata_json TEXT NOT NULL DEFAULT '', "
        "covered_fragments_json TEXT NOT NULL DEFAULT '', "
        "uncovered_fragments_json TEXT NOT NULL DEFAULT '')");
    connection.Query(
        "CREATE TABLE hyleon_table_statistics (table_id BIGINT NOT NULL, snapshot_id TEXT NOT "
        "NULL, "
        "row_count BIGINT NOT NULL, column_statistics TEXT NOT NULL DEFAULT '', "
        "collected_at TEXT NOT NULL, PRIMARY KEY (table_id, snapshot_id))");
    connection.Query(
        "CREATE TABLE hyleon_partitioned_table (table_id BIGINT PRIMARY KEY, "
        "partition_column TEXT NOT NULL, partition_method TEXT NOT NULL, "
        "boundary_policy TEXT NOT NULL DEFAULT '', created_at TEXT NOT NULL, "
        "updated_at TEXT NOT NULL)");
    connection.Query(
        "CREATE TABLE hyleon_partition (table_id BIGINT NOT NULL, partition_name TEXT NOT NULL, "
        "lower_bound BIGINT NOT NULL, upper_bound BIGINT NOT NULL, location TEXT NOT NULL, "
        "dataset_version BIGINT NOT NULL DEFAULT 0, row_count BIGINT NOT NULL DEFAULT 0, "
        "fragment_count BIGINT NOT NULL DEFAULT 0, status TEXT NOT NULL DEFAULT 'ACTIVE', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL, "
        "PRIMARY KEY (table_id, partition_name))");
    connection.Query(
        "CREATE TABLE hyleon_function (id BIGINT PRIMARY KEY DEFAULT nextval("
        "'hyleon_function_id_seq'), name TEXT NOT NULL UNIQUE, argument_types TEXT NOT NULL, "
        "return_type TEXT NOT NULL, library TEXT NOT NULL, content_digest TEXT NOT NULL, "
        "disabled BOOLEAN NOT NULL DEFAULT FALSE, restore_error TEXT NOT NULL DEFAULT '', "
        "created_at TEXT NOT NULL, updated_at TEXT NOT NULL)");
    connection.Query(
        "INSERT INTO hyleon_catalog (id, name, location, storage, ownership, endpoint, deleted, "
        "purge_started_at, created_at, updated_at) VALUES (1, 'legacy', '/data/legacy', 'local', "
        "'managed', '', FALSE, '', '2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO hyleon_schema (id, catalog_id, name, location, deleted, purge_started_at, "
        "created_at, updated_at) VALUES (1, 1, 'public', 'public', FALSE, '', "
        "'2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO hyleon_table (id, schema_id, name, location, snapshot_id, version, deleted, "
        "statistics_retention, purge_started_at, created_at, updated_at) VALUES (1, 1, 'events', "
        "'public/events.lance', 's1', 1, FALSE, 0, '', '2020-01-01T00:00:00Z', "
        "'2020-01-01T00:00:00Z')");
    connection.Query(
        "INSERT INTO hyleon_index (id, table_id, name, index_type, columns_json, params_json, "
        "rows_indexed, size_bytes, details_json, deleted, version, created_at, updated_at) "
        "VALUES (1, 1, 'legacy_by_id', 'BTREE', '[\"id\"]', '{}', 0, 0, '{}', FALSE, 1, "
        "'2020-01-01T00:00:00Z', '2020-01-01T00:00:00Z')");
  }

  std::filesystem::path path = ScratchPath("hyleon_metadata_schema_version_test.duckdb");

private:
  void Remove() const {
    RemoveScratchDatabase(path);
  }

  static void CreateVersionTable(duckdb::Connection& connection) {
    connection.Query(
        "CREATE TABLE hyleon_metadata_version (id INTEGER PRIMARY KEY CHECK (id = 1), "
        "schema_version BIGINT NOT NULL, updated_at TEXT NOT NULL)");
  }
};

#if defined(__linux__)
std::string SelfExecutable() {
  std::error_code error;
  const auto path = std::filesystem::read_symlink("/proc/self/exe", error);
  return error ? std::string() : path.string();
}

constexpr int kHolderRefusedRegistry = 70;
constexpr int kSigKill = 9;

constexpr auto kHolderDeadline = std::chrono::seconds(120);

class HeldRegistry {
public:
  explicit HeldRegistry(const std::filesystem::path& path)
      : ready_(path.string() + ".ready"), stderr_path_(path.string() + ".stderr") {
    Remove(path);
    std::filesystem::remove(ready_);
    std::filesystem::remove(stderr_path_);
    std::string executable = SelfExecutable();
    if (executable.empty()) {
      failure_ = "the test could not resolve its own executable, so no holder was started";
      return;
    }
    std::string argument = "--hold-registry";
    std::string registry = path.string();
    std::array<char*, 4> argv = {executable.data(), argument.data(), registry.data(), nullptr};
    if (posix_spawn(&pid_, executable.c_str(), nullptr, nullptr, argv.data(), nullptr) != 0) {
      pid_ = -1;
      failure_ = "the holder process could not be spawned";
      return;
    }
    Wait();
  }

  HeldRegistry(const HeldRegistry&) = delete;
  HeldRegistry& operator=(const HeldRegistry&) = delete;
  HeldRegistry(HeldRegistry&&) = delete;
  HeldRegistry& operator=(HeldRegistry&&) = delete;

  ~HeldRegistry() {
    if (pid_ > 0) {
      (void)::syscall(SYS_kill, pid_, kSigKill);
      int status = 0;
      (void)waitpid(pid_, &status, 0);
    }
    std::filesystem::remove(ready_);
    std::filesystem::remove(stderr_path_);
  }

  [[nodiscard]] bool Ready() const {
    return ready_written_;
  }

  [[nodiscard]] const std::string& Failure() const {
    return failure_;
  }

private:
  void Wait() {
    const auto deadline = std::chrono::steady_clock::now() + kHolderDeadline;
    for (;;) {
      if (std::filesystem::exists(ready_)) {
        ready_written_ = true;
        return;
      }
      siginfo_t info{};
      if (::waitid(P_PID, static_cast<id_t>(pid_), &info, WEXITED | WNOHANG) == 0 &&
          info.si_pid == pid_) {
        pid_ = -1;
        DescribeExit(info);
        return;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        failure_ = "the holder is still running after " + std::to_string(kHolderDeadline.count()) +
                   "s and never wrote " + ready_.string();
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  void DescribeExit(const siginfo_t& info) {
    const std::string reported = ReportedFailure();
    if (info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
      failure_ = "the holder was killed by signal " + std::to_string(info.si_status) +
                 " before it wrote " + ready_.string() + Reported(reported);
      return;
    }
    if (info.si_status == kHolderRefusedRegistry) {
      failure_ = "the holder was refused the registry" + Reported(reported);
      return;
    }
    failure_ = "the holder exited with code " + std::to_string(info.si_status) +
               " before it wrote " + ready_.string() + Reported(reported);
  }

  [[nodiscard]] std::string ReportedFailure() const {
    std::ifstream captured(stderr_path_);
    std::string text((std::istreambuf_iterator<char>(captured)), std::istreambuf_iterator<char>());
    for (auto& character : text) {
      if (character == '\n' || character == '\r') {
        character = ' ';
      }
    }
    constexpr size_t kMaxReported = 400;
    if (text.size() > kMaxReported) {
      text = text.substr(text.size() - kMaxReported);
    }
    return text;
  }

  static std::string Reported(const std::string& text) {
    return text.empty() ? std::string() : " and reported: " + text;
  }

  static void Remove(const std::filesystem::path& path) {
    RemoveScratchDatabase(path);
  }

  bool ready_written_ = false;
  std::string failure_;
  pid_t pid_ = -1;
  std::filesystem::path ready_;
  std::filesystem::path stderr_path_;
};

int HoldRegistry(const char* registry_path) {
  const std::string registry = registry_path;
  const int stderr_fd = open((registry + ".stderr").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (stderr_fd < 0 || dup2(stderr_fd, STDERR_FILENO) < 0) {
    std::cerr << "the holder could not redirect its own diagnostics\n";
  }
  if (stderr_fd >= 0) {
    close(stderr_fd);
  }
  std::unique_ptr<MetadataStore> store;
  try {
    MetadataConfig config;
    config.backend = MetadataBackend::Duckdb;
    config.path = registry;
    store = ::hyleon::metadata::CreateMetadataStore(config);
    store->Initialize();
  } catch (const std::exception& error) {
    std::cerr << "the holder could not open the registry: " << error.what() << '\n';
    return kHolderRefusedRegistry;
  }
  std::ofstream ready(registry + ".ready");
  if (!ready) {
    std::cerr << "the holder could not write its ready file\n";
    return kHolderRefusedRegistry;
  }
  ready << "ready\n";
  ready.close();
  for (;;) {
    std::this_thread::sleep_for(std::chrono::hours(1));
  }
}
#endif

void CreateAndVerifyCatalog(MetadataStore& store, CatalogInfo& created) {
  REQUIRE((store.DropCatalog("analytics") == WriteResult::NotFound));

  REQUIRE((store.CreateCatalog("analytics", "/data/analytics", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", created) == WriteResult::Changed));
  REQUIRE((created.id > 0));
  REQUIRE((created.location == "/data/analytics"));
  REQUIRE((created.storage == CatalogStorage::Local));
  REQUIRE((created.ownership == CatalogOwnership::Managed));
  REQUIRE((created.ReadOnly() == false));
  REQUIRE((created.deleted == false));
  REQUIRE(!created.created_at.empty());
  REQUIRE(!created.updated_at.empty());
}

void FetchAndListCatalog(MetadataStore& store, const CatalogInfo& created) {
  CatalogInfo fetched;
  REQUIRE(store.GetCatalog("analytics", fetched));
  REQUIRE((fetched.id == created.id));
  REQUIRE((fetched.name == "analytics"));
  REQUIRE((fetched.storage == CatalogStorage::Local));
  REQUIRE((fetched.ownership == CatalogOwnership::Managed));
  REQUIRE((fetched.created_at == created.created_at));
  REQUIRE((store.GetCatalog("missing", fetched) == false));

  CatalogInfo duplicate;
  REQUIRE(
      (store.CreateCatalog("analytics", "/data/other", CatalogStorage::Local,
                           CatalogOwnership::Managed, "", duplicate) == WriteResult::Duplicate));

  auto catalogs = store.ListCatalogs();
  REQUIRE((catalogs.size() == 1));
  REQUIRE((catalogs[0].name == "analytics"));
}

void VerifyCatalogTombstone(MetadataStore& store, const CatalogInfo& created) {
  REQUIRE((store.DropCatalog("analytics") == WriteResult::Changed));
  REQUIRE(store.ListCatalogs().empty());
  CatalogInfo fetched;
  REQUIRE((store.GetCatalog("analytics", fetched) == false));
  CatalogInfo dropped;
  REQUIRE(store.GetDeletedCatalog("analytics", dropped));
  REQUIRE((dropped.id == created.id));
  REQUIRE(dropped.deleted);
  REQUIRE(dropped.purge_started_at.empty());
  REQUIRE((dropped.created_at == created.created_at));
  const auto all_catalogs = store.ListAllCatalogs();
  REQUIRE((all_catalogs.size() == 1));
  REQUIRE((all_catalogs[0].name == "analytics"));
  REQUIRE(all_catalogs[0].deleted);
  REQUIRE((all_catalogs[0].created_at == created.created_at));

  CatalogInfo taken;
  REQUIRE((store.CreateCatalog("analytics", "/data/analytics", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", taken) == WriteResult::Duplicate));
  REQUIRE((store.GetDeletedCatalog("missing", taken) == false));
  REQUIRE((store.GetDeletedCatalog("analytics", taken)));
}

void DropAndRestoreCatalog(MetadataStore& store, const CatalogInfo& created) {
  VerifyCatalogTombstone(store, created);
  CatalogInfo restored;
  REQUIRE((store.RestoreCatalog("analytics", std::nullopt, restored) == WriteResult::Changed));
  REQUIRE(!restored.deleted);
  REQUIRE(restored.purge_started_at.empty());
  REQUIRE((restored.id == created.id));
  REQUIRE((restored.ownership == CatalogOwnership::Managed));
  REQUIRE((restored.created_at == created.created_at));

  REQUIRE((store.RestoreCatalog("analytics", std::nullopt, restored) == WriteResult::Duplicate));

  REQUIRE((store.DropCatalog("analytics") == WriteResult::Changed));
  CatalogInfo renamed;
  REQUIRE((store.RestoreCatalog("analytics", std::string("analytics_restored"), renamed) ==
           WriteResult::Changed));
  REQUIRE((renamed.id == created.id));
  REQUIRE((renamed.name == "analytics_restored"));
  CatalogInfo fetched;
  REQUIRE(store.GetCatalog("analytics_restored", fetched));
  REQUIRE((store.GetDeletedCatalog("analytics", renamed) == false));
  REQUIRE((store.DropCatalog("analytics_restored") == WriteResult::Changed));
  REQUIRE((store.RestoreCatalog("analytics_restored", std::string("analytics"), renamed) ==
           WriteResult::Changed));
  REQUIRE((renamed.name == "analytics"));
  REQUIRE(store.GetCatalog("analytics", fetched));
}

void RunCatalogLifecycle(MetadataStore& store) {
  Stamp("catalog lifecycle");
  CatalogInfo created;
  CreateAndVerifyCatalog(store, created);
  FetchAndListCatalog(store, created);
  DropAndRestoreCatalog(store, created);
}

void VerifyCatalogLookupByTombstoneAndRestore(MetadataStore& store, const CatalogInfo& created) {
  REQUIRE((store.DropCatalog("lookup_by_id") == WriteResult::Changed));
  CatalogInfo tombstoned;
  REQUIRE((store.GetCatalogById(created.id, tombstoned) == false));

  CatalogInfo restored;
  REQUIRE((store.RestoreCatalog("lookup_by_id", std::nullopt, restored) == WriteResult::Changed));
  REQUIRE((restored.id == created.id));
  CatalogInfo reread;
  REQUIRE(store.GetCatalogById(created.id, reread));
  REQUIRE((reread.name == "lookup_by_id"));

  REQUIRE((store.DropCatalog("lookup_by_id") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("lookup_by_id") == WriteResult::Changed));
}

void RunCatalogLookupById(MetadataStore& store) {
  Stamp("catalog lookup by id");
  CatalogInfo created;
  REQUIRE((store.CreateCatalog("lookup_by_id", "/data/lookup", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", created) == WriteResult::Changed));

  CatalogInfo found;
  REQUIRE(store.GetCatalogById(created.id, found));
  REQUIRE((found.id == created.id));
  REQUIRE((found.name == "lookup_by_id"));
  REQUIRE((found.location == "/data/lookup"));

  CatalogInfo unknown;
  REQUIRE((store.GetCatalogById(int64_t{-1}, unknown) == false));

  VerifyCatalogLookupByTombstoneAndRestore(store, created);
}

void SaturateTableVersion(const std::filesystem::path& path) {
  duckdb::DuckDB registry(path.string());
  duckdb::Connection connection(registry);
  auto saturated = connection.Query("UPDATE hyleon_table SET version = 9223372036854775807");
  REQUIRE((saturated != nullptr));
  REQUIRE((!saturated->HasError()));
}

struct WriteFailureIds {
  int64_t table = 0;
  int64_t other_table = 0;
  int64_t schema = 0;
};

void RequireSaturatedVersionRenameIsReported(MetadataStore& store, int64_t table_id) {
  constexpr int64_t kSaturatedVersion = 9223372036854775807;
  REQUIRE_THROWS_AS(store.RenameTable(table_id, "renamed", kSaturatedVersion),
                    ::hyleon::metadata::MetadataError);
  std::string rename_failure;
  try {
    store.RenameTable(table_id, "renamed", kSaturatedVersion);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    rename_failure = error.what();
  }
  REQUIRE((rename_failure.find("metadata:") == 0));
  REQUIRE((rename_failure.find("could not be cleaned up") == std::string::npos));
}

void RequireSaturatedVersionWritesAreRejected(MetadataStore& store, const WriteFailureIds& ids) {
  constexpr int64_t kSaturatedVersion = 9223372036854775807;
  REQUIRE_THROWS_AS(
      store.MoveTable(ids.table, ids.schema, "/data/overflow/renamed.lance", kSaturatedVersion),
      ::hyleon::metadata::MetadataError);
  REQUIRE_THROWS_AS(
      store.SwapTables(ids.table, ids.other_table, kSaturatedVersion, kSaturatedVersion),
      ::hyleon::metadata::MetadataError);
}

void RequireStoreAcceptsNewWork(MetadataStore& store) {
  CatalogInfo continued;
  REQUIRE((store.CreateCatalog("after_failure", "/data/after", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", continued) == WriteResult::Changed));
  SchemaInfo continued_schema;
  REQUIRE((store.CreateSchema(continued.id, "public", "public", continued_schema) ==
           WriteResult::Changed));
  TableInfo continued_table;
  REQUIRE((store.CreateTable(continued_schema.id, "events", "/data/after/events.lance", "s1",
                             continued_table) == WriteResult::Changed));
  REQUIRE((store.DropCatalog("after_failure") == WriteResult::Changed));
}

void RequireWriteFailuresKeepTheStoreUsable(const MetadataConfig& config,
                                            const WriteFailureIds& ids) {
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  RequireSaturatedVersionRenameIsReported(*store, ids.table);
  RequireSaturatedVersionWritesAreRejected(*store, ids);
  TableInfo still_registered;
  REQUIRE((store->GetTableById(ids.table, still_registered)));
  REQUIRE((still_registered.name == "events"));
  RequireStoreAcceptsNewWork(*store);
}

void RunWriteFailureIsNotAVersionConflict() {
  Stamp("write failure");
  const auto path = ScratchPath("hyleon_metadata_write_failure_test.duckdb");
  RemoveScratchDatabase(path);

  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = path.string();

  int64_t table_id = 0;
  int64_t other_table_id = 0;
  int64_t schema_id = 0;
  {
    auto store = ::hyleon::metadata::CreateMetadataStore(config);
    store->Initialize();
    CatalogInfo catalog;
    REQUIRE((store->CreateCatalog("overflow", "/data/overflow", CatalogStorage::Local,
                                  CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
    SchemaInfo schema;
    REQUIRE((store->CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
    TableInfo table;
    REQUIRE((store->CreateTable(schema.id, "events", "/data/overflow/events.lance", "s1", table) ==
             WriteResult::Changed));
    TableInfo other;
    REQUIRE((store->CreateTable(schema.id, "other", "/data/overflow/other.lance", "s1", other) ==
             WriteResult::Changed));
    table_id = table.id;
    other_table_id = other.id;
    schema_id = schema.id;
  }

  SaturateTableVersion(path);

  RequireWriteFailuresKeepTheStoreUsable(config,
                                         WriteFailureIds{table_id, other_table_id, schema_id});

  RemoveScratchDatabase(path);
}

void VerifyChurnDoesNotDisturbSwap(MetadataStore& store, const SchemaInfo& schema) {
  TableInfo replacement;
  REQUIRE((store.CreateTable(schema.id, "third", "/data/rollback/third.lance", "s1", replacement) ==
           WriteResult::Changed));
  REQUIRE((store.RenameTable(replacement.id, "third-renamed", replacement.version) ==
           TableUpdateResult::Updated));
  REQUIRE((store.MoveTable(replacement.id, schema.id, "/data/rollback/third-renamed.lance",
                           replacement.version + 1) == TableUpdateResult::Updated));
  REQUIRE((store.DropTable(schema.id, "third-renamed") == WriteResult::Changed));
}

void VerifyFailedSwapKeepsTables(MetadataStore& store, const SchemaInfo& schema,
                                 const TableInfo& first, const TableInfo& second) {
  TableInfo after;
  REQUIRE(store.GetTableById(first.id, after));
  REQUIRE((after.name == "first"));
  REQUIRE((after.version == first.version));
  REQUIRE(store.GetTable(schema.id, "first", after));

  VerifyChurnDoesNotDisturbSwap(store, schema);
  REQUIRE((store.SwapTables(first.id, second.id, first.version, second.version) ==
           TableUpdateResult::Updated));
  REQUIRE(store.GetTable(schema.id, "second", after));
  REQUIRE((after.id == first.id));
  REQUIRE((store.DropCatalog("rollback") == WriteResult::Changed));
}

void RunFailedSwapRollsBack(MetadataStore& store) {
  Stamp("failed swap");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("rollback", "/data/rollback", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo first;
  REQUIRE((store.CreateTable(schema.id, "first", "/data/rollback/first.lance", "s1", first) ==
           WriteResult::Changed));
  TableInfo second;
  REQUIRE((store.CreateTable(schema.id, "second", "/data/rollback/second.lance", "s1", second) ==
           WriteResult::Changed));

  REQUIRE((store.SwapTables(first.id, first.id, first.version, first.version) ==
           TableUpdateResult::VersionConflict));

  VerifyFailedSwapKeepsTables(store, schema, first, second);
}

void VerifyTransactionFailureMessageMerging() {
  using ::hyleon::metadata::kMetadataTransactionName;
  using ::hyleon::metadata::MergeTransactionFailure;

  const std::string original = "metadata: cannot rename table: out of range";
  const std::string cleanup = "ROLLBACK failed: the connection is gone";
  const std::string merged =
      MergeTransactionFailure(original, kMetadataTransactionName, cleanup, "40001");
  REQUIRE((merged.rfind(original, 0) == 0));
  REQUIRE((merged.find("could not be cleaned up: " + cleanup) != std::string::npos));
  REQUIRE((merged.size() > original.size() + cleanup.size()));
  REQUIRE((MergeTransactionFailure(original, kMetadataTransactionName, "", "40001") == original));
}

void VerifyTransactionStateRecoveryAndNames() {
  using ::hyleon::metadata::MetadataTransactionNeedsRecovery;
  using ::hyleon::metadata::MetadataTransactionState;
  using ::hyleon::metadata::MetadataTransactionStateName;

  REQUIRE(!MetadataTransactionNeedsRecovery(MetadataTransactionState::Idle));
  REQUIRE(MetadataTransactionNeedsRecovery(MetadataTransactionState::Active));
  REQUIRE(MetadataTransactionNeedsRecovery(MetadataTransactionState::Failed));
  REQUIRE(MetadataTransactionNeedsRecovery(MetadataTransactionState::Unknown));
  REQUIRE((std::string(MetadataTransactionStateName(MetadataTransactionState::Idle)) == "idle"));
  REQUIRE(
      (std::string(MetadataTransactionStateName(MetadataTransactionState::Active)) == "active"));
  REQUIRE(
      (std::string(MetadataTransactionStateName(MetadataTransactionState::Failed)) == "failed"));
  REQUIRE(
      (std::string(MetadataTransactionStateName(MetadataTransactionState::Unknown)) == "unknown"));
}

void VerifyDescribeCurrentException() {
  using ::hyleon::metadata::DescribeCurrentException;

  std::string described;
  try {
    throw std::runtime_error("the transaction body failed");
  } catch (...) {
    described = DescribeCurrentException();
  }
  REQUIRE((described == "the transaction body failed"));

  struct UndescribedThrown {};
  std::string undescribed;
  try {
    throw UndescribedThrown{};
  } catch (...) {
    undescribed = DescribeCurrentException();
  }
  REQUIRE((undescribed == "metadata: the transaction body failed"));
}

void VerifyMergedTransactionFailure() {
  using ::hyleon::common::FailureReport;
  using ::hyleon::metadata::kDuckdbTransactionName;
  using ::hyleon::metadata::kMetadataTransactionName;
  using ::hyleon::metadata::kPostgresTransactionName;
  using ::hyleon::metadata::MergeTransactionFailure;

  const FailureReport original{
      "metadata: cannot commit the metadata transaction: "
      "Failed to commit: database is locked",
      "40001"};
  const FailureReport cleanup{
      "the metadata transaction could not be cleaned up: "
      "ROLLBACK failed: the connection is gone",
      "08006"};

  const FailureReport merged =
      MergeTransactionFailure(original, kMetadataTransactionName, cleanup, original.sqlstate);
  REQUIRE((merged.message.rfind(original.message, 0) == 0));
  REQUIRE((merged.message.find(cleanup.message) != std::string::npos));
  REQUIRE((merged.sqlstate == "40001"));

  const FailureReport rebuilt =
      MergeTransactionFailure(original, kPostgresTransactionName, cleanup, cleanup.sqlstate);
  REQUIRE((rebuilt.message.find("the postgres transaction could not be cleaned up") !=
           std::string::npos));
  REQUIRE((rebuilt.sqlstate == "08006"));

  const FailureReport only_cleanup =
      MergeTransactionFailure(FailureReport{}, kDuckdbTransactionName, cleanup, cleanup.sqlstate);
  REQUIRE((only_cleanup.message ==
           "the duckdb transaction could not be cleaned up: " + cleanup.message));
  REQUIRE((only_cleanup.sqlstate == "08006"));

  const FailureReport no_cleanup = MergeTransactionFailure(original, kMetadataTransactionName,
                                                           FailureReport{}, original.sqlstate);
  REQUIRE((no_cleanup.message == original.message));
  REQUIRE((no_cleanup.sqlstate == "40001"));
}

void RunTransactionFailureReporting() {
  VerifyTransactionFailureMessageMerging();
  VerifyMergedTransactionFailure();
  VerifyTransactionStateRecoveryAndNames();
  VerifyDescribeCurrentException();
}

void VerifyTransactionFailureSqlstate() {
  using ::hyleon::metadata::kRollbackStatement;
  using ::hyleon::metadata::TransactionFailureSqlstate;
  using ::hyleon::metadata::TransactionStatementFailure;

  REQUIRE((kRollbackStatement == "ROLLBACK"));
  REQUIRE((TransactionStatementFailure(kRollbackStatement, "40001", "could not serialize access") ==
           "ROLLBACK failed: could not serialize access (SQLSTATE 40001)"));
  REQUIRE((TransactionFailureSqlstate("40001") == "40001"));
  REQUIRE((TransactionFailureSqlstate("the connection reports no error detail") ==
           ::hyleon::common::kInternalError));
  REQUIRE((TransactionFailureSqlstate("") == ::hyleon::common::kInternalError));

  VerifyMergedTransactionFailure();

  const ::hyleon::metadata::MetadataError plain("metadata: the registry is unreachable");
  REQUIRE(plain.sqlstate().empty());
  const ::hyleon::metadata::MetadataError attributed("metadata: the registry is unreachable",
                                                     "57P01");
  REQUIRE((attributed.sqlstate() == "57P01"));
  REQUIRE((std::string(attributed.what()) == "metadata: the registry is unreachable"));
}

void CreateStagingSchema(MetadataStore& store, const CatalogInfo& catalog, SchemaInfo& schema) {
  REQUIRE((store.CreateSchema(catalog.id, "staging", "staging", schema) == WriteResult::Changed));
  REQUIRE((schema.id > 0));
  REQUIRE((store.CreateSchema(catalog.id, "staging", "staging", schema) == WriteResult::Duplicate));
  REQUIRE(store.GetSchema(catalog.id, "staging", schema));
  SchemaInfo other;
  REQUIRE((store.GetSchema(catalog.id, "missing", other) == false));
}

void CreateStagingTable(MetadataStore& store, const SchemaInfo& schema, TableInfo& table) {
  REQUIRE((store.CreateTable(schema.id, "events", "/data/analytics/staging/events.lance",
                             "snapshot-1", table) == WriteResult::Changed));
  REQUIRE((table.id > 0));
  REQUIRE((table.snapshot_id == "snapshot-1"));
  REQUIRE(
      (store.CreateTable(schema.id, "events", "/duplicate", "", table) == WriteResult::Duplicate));
  REQUIRE(store.GetTable(schema.id, "events", table));
  REQUIRE((table.location == "/data/analytics/staging/events.lance"));
}

void AdvanceStagingTableSnapshot(MetadataStore& store, const SchemaInfo& schema, TableInfo& table) {
  const auto table_version = table.version;
  REQUIRE(
      (store.UpdateTableSnapshot(table.id, "snapshot-2", table_version) == WriteResult::Changed));
  REQUIRE(
      (store.UpdateTableSnapshot(table.id, "snapshot-3", table_version) == WriteResult::Unchanged));
  REQUIRE(store.GetTable(schema.id, "events", table));
  REQUIRE((table.snapshot_id == "snapshot-2"));
  REQUIRE((table.version == table_version + 1));
}

void CreateStagingSchemaAndTable(MetadataStore& store, const CatalogInfo& catalog,
                                 SchemaInfo& schema, TableInfo& table) {
  CreateStagingSchema(store, catalog, schema);
  CreateStagingTable(store, schema, table);
  AdvanceStagingTableSnapshot(store, schema, table);
}

void UpsertAndVerifyStatistics(MetadataStore& store, StatisticsInfo& statistics) {
  statistics.snapshot_id = "snapshot-2";
  statistics.row_count = 42;
  statistics.columns_json = R"({"id":{"null_count":0,"min":1,"max":42}})";
  store.UpsertStatistics(statistics);

  statistics.row_count = 43;
  statistics.columns_json = R"({"id":{"null_count":1,"min":1,"max":43}})";
  store.UpsertStatistics(statistics);
  statistics.snapshot_id = "snapshot-3";
  statistics.row_count = 44;
  store.UpsertStatistics(statistics);

  auto for_table = store.ListStatistics(statistics.table_id);
  REQUIRE((for_table.size() == 2));
  bool found_snapshot = false;
  for (const auto& row : for_table) {
    if (row.snapshot_id != "snapshot-2") {
      continue;
    }
    REQUIRE((row.row_count == 43));
    REQUIRE((row.columns_json.find("\"null_count\"") != std::string::npos));
    found_snapshot = true;
  }
  REQUIRE(found_snapshot);
}

void VerifyDroppedTableTombstone(MetadataStore& store, const SchemaInfo& schema,
                                 const StatisticsInfo& statistics) {
  REQUIRE((store.DropTable(schema.id, "events") == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.GetTable(schema.id, "events", table) == false));
  TableInfo dropped;
  REQUIRE(store.GetDeletedTable(schema.id, "events", dropped));
  REQUIRE((dropped.id == statistics.table_id));
  REQUIRE((store.ListStatistics(dropped.id).size() == 2));
}

void VerifyTableRestoreKeepsStatistics(MetadataStore& store, const SchemaInfo& schema,
                                       int64_t dropped_id) {
  TableInfo restored;
  REQUIRE((store.RestoreTable(schema.id, "events", std::nullopt, restored) ==
           TableUpdateResult::Updated));
  REQUIRE((restored.id == dropped_id));
  REQUIRE((restored.location == "/data/analytics/staging/events.lance"));
  REQUIRE((store.ListStatistics(restored.id).size() == 2));
  REQUIRE((store.RestoreTable(schema.id, "events", std::nullopt, restored) ==
           TableUpdateResult::NameTaken));
}

void VerifyDropIsNotRestoredOnRecreate(MetadataStore& store, const SchemaInfo& schema,
                                       int64_t dropped_id, TableInfo& recreated_table) {
  REQUIRE((store.DropTable(schema.id, "events") == WriteResult::Changed));
  REQUIRE((store.CreateTable(schema.id, "events", "/data/analytics/staging/events.lance",
                             "snapshot-4", recreated_table) == WriteResult::Duplicate));
  REQUIRE((store.PurgeTable(schema.id, "events") == WriteResult::Changed));
  REQUIRE((store.CreateTable(schema.id, "events", "/data/analytics/staging/events.lance",
                             "snapshot-4", recreated_table) == WriteResult::Changed));
  REQUIRE((recreated_table.id != dropped_id));
  REQUIRE(store.ListStatistics(recreated_table.id).empty());
  TableInfo dropped;
  REQUIRE((store.GetDeletedTable(schema.id, "events", dropped) == false));
}

void VerifyDropRestoreAndRecreate(MetadataStore& store, const SchemaInfo& schema,
                                  const StatisticsInfo& statistics, TableInfo& recreated_table) {
  VerifyDroppedTableTombstone(store, schema, statistics);
  VerifyTableRestoreKeepsStatistics(store, schema, statistics.table_id);
  VerifyDropIsNotRestoredOnRecreate(store, schema, statistics.table_id, recreated_table);
}

void VerifySchemaDropAndRestore(MetadataStore& store, const CatalogInfo& catalog,
                                const SchemaInfo& schema, const TableInfo& recreated_table,
                                SchemaInfo& recreated) {
  REQUIRE((store.DropSchema(catalog.id, "staging") == WriteResult::Changed));
  REQUIRE((store.DropSchema(catalog.id, "staging") == WriteResult::Unchanged));
  SchemaInfo other;
  REQUIRE((store.GetSchema(catalog.id, "staging", other) == false));
  REQUIRE(store.ListTables(schema.id).empty());
  SchemaInfo dropped;
  REQUIRE(store.GetDeletedSchema(catalog.id, "staging", dropped));
  REQUIRE((dropped.id == schema.id));
  REQUIRE(dropped.deleted);
  REQUIRE(dropped.purge_started_at.empty());

  REQUIRE(
      (store.CreateSchema(catalog.id, "staging", "staging", recreated) == WriteResult::Duplicate));

  REQUIRE((store.RestoreSchema(catalog.id, "staging", std::nullopt, recreated) ==
           WriteResult::Changed));
  REQUIRE((recreated.id == schema.id));
  REQUIRE(!recreated.deleted);
  TableInfo restored_table;
  REQUIRE(store.GetTable(schema.id, "events", restored_table));
  REQUIRE((restored_table.id == recreated_table.id));
  REQUIRE(store.ListStatistics(recreated_table.id).empty());

  REQUIRE((store.RestoreSchema(catalog.id, "staging", std::nullopt, recreated) ==
           WriteResult::Duplicate));

  REQUIRE((store.DropSchema(catalog.id, "staging") == WriteResult::Changed));
  SchemaInfo renamed;
  REQUIRE((store.RestoreSchema(catalog.id, "staging", std::string("staging_restored"), renamed) ==
           WriteResult::Changed));
  REQUIRE((renamed.id == schema.id));
  REQUIRE((renamed.name == "staging_restored"));
  REQUIRE((store.DropSchema(catalog.id, "staging_restored") == WriteResult::Changed));
  REQUIRE((store.PurgeSchema(catalog.id, "staging_restored") == WriteResult::Changed));
  REQUIRE((store.GetDeletedSchema(catalog.id, "staging_restored", renamed) == false));
}

void VerifyCatalogDropPurgesNestedTables(MetadataStore& store, const CatalogInfo& catalog) {
  const int64_t catalog_id = catalog.id;
  SchemaInfo nested_schema;
  REQUIRE((store.CreateSchema(catalog_id, "nested_schema", "nested_schema", nested_schema) ==
           WriteResult::Changed));
  TableInfo nested;
  REQUIRE(
      (store.CreateTable(nested_schema.id, "nested", "/data/analytics/nested_schema/nested.lance",
                         "snapshot-5", nested) == WriteResult::Changed));
  IndexInfo nested_index;
  const IndexInfo nested_prototype = IndexOn(nested.id, "nested_by_id", "BTREE");
  REQUIRE((store.CreateIndex(nested_prototype, nested_index) == WriteResult::Changed));
  StatisticsInfo nested_statistics;
  nested_statistics.table_id = nested.id;
  nested_statistics.snapshot_id = "snapshot-5";
  nested_statistics.row_count = 7;
  store.UpsertStatistics(nested_statistics);
  REQUIRE((store.DropCatalog("analytics") == WriteResult::Changed));
  REQUIRE((store.ListStatistics(nested.id).size() == 1));
  REQUIRE((store.ListIndexes(nested.id).empty()));
  REQUIRE((store.PurgeCatalog("analytics") == WriteResult::Changed));
  REQUIRE(store.ListStatistics(nested.id).empty());
  IndexInfo purged_index;
  REQUIRE((store.GetIndexById(nested_index.id, purged_index) == false));
  CatalogInfo dropped;
  REQUIRE((store.GetDeletedCatalog("analytics", dropped) == false));
  REQUIRE((store.PurgeCatalog("analytics") == WriteResult::NotFound));
}

void RunSchemaAndTableLifecycle(MetadataStore& store) {
  Stamp("schema and table lifecycle");
  CatalogInfo catalog;
  REQUIRE(store.GetCatalog("analytics", catalog));
  SchemaInfo schema;
  TableInfo table;
  CreateStagingSchemaAndTable(store, catalog, schema, table);

  StatisticsInfo statistics;
  statistics.table_id = table.id;
  UpsertAndVerifyStatistics(store, statistics);

  TableInfo recreated_table;
  VerifyDropRestoreAndRecreate(store, schema, statistics, recreated_table);

  SchemaInfo recreated;
  VerifySchemaDropAndRestore(store, catalog, schema, recreated_table, recreated);
  VerifyCatalogDropPurgesNestedTables(store, catalog);
}

void VerifyRenamedTableReplacesTheOldName(MetadataStore& store, const SchemaInfo& left,
                                          const TableInfo& first, TableInfo& renamed) {
  REQUIRE(store.GetTable(left.id, "renamed", renamed));
  REQUIRE((renamed.id == first.id));
  REQUIRE((renamed.location == "left/first.lance"));
  TableInfo stale;
  REQUIRE((store.GetTable(left.id, "first", stale) == false));
  REQUIRE((stale.id == 0));
  REQUIRE(stale.name.empty());
}

void VerifyTableListAndRename(MetadataStore& store, const SchemaInfo& left, const TableInfo& first,
                              const TableInfo& second, TableInfo& renamed) {
  auto tables = store.ListTables(left.id);
  REQUIRE((tables.size() == 2));
  REQUIRE((tables[0].name == "first"));
  REQUIRE((tables[1].name == "second"));

  REQUIRE((store.RenameTable(first.id, "renamed", first.version - 1) ==
           TableUpdateResult::VersionConflict));
  REQUIRE((store.RenameTable(first.id, "renamed", first.version) == TableUpdateResult::Updated));
  REQUIRE(
      (store.RenameTable(second.id, "renamed", second.version) == TableUpdateResult::NameTaken));
  VerifyRenamedTableReplacesTheOldName(store, left, first, renamed);
}

void VerifyMovedTableLookupById(MetadataStore& store, const SchemaInfo& right,
                                const TableInfo& first) {
  TableInfo moved;
  REQUIRE(store.GetTableById(first.id, moved));
  REQUIRE((store.DropTable(right.id, "renamed") == WriteResult::Changed));
  TableInfo by_id;
  REQUIRE(store.GetTableById(first.id, by_id));
  REQUIRE((by_id.name == "renamed"));
}

void VerifyTableMoveAndDrop(MetadataStore& store, const SchemaInfo& left, const SchemaInfo& right,
                            const TableInfo& first, const TableInfo& renamed) {
  REQUIRE((store.MoveTable(renamed.id, right.id, "left/first.lance", renamed.version - 1) ==
           TableUpdateResult::VersionConflict));
  REQUIRE((store.MoveTable(renamed.id, right.id, "left/first.lance", renamed.version) ==
           TableUpdateResult::Updated));
  TableInfo moved;
  REQUIRE(store.GetTable(right.id, "renamed", moved));
  REQUIRE((moved.id == first.id));
  REQUIRE((moved.location == "left/first.lance"));
  REQUIRE((store.GetTable(left.id, "renamed", moved) == false));

  VerifyMovedTableLookupById(store, right, first);
  REQUIRE((store.DropCatalog("identity") == WriteResult::Changed));
}

void VerifyTableResolutionByPathAndId(MetadataStore& store) {
  Stamp("table resolution");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("resolution", "/data/resolution", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s1", table) ==
           WriteResult::Changed));

  ::hyleon::metadata::ResolvedTableEntry by_name;
  REQUIRE(
      ::hyleon::metadata::ResolveCatalogTable(store, "resolution", "public", "events", by_name));
  REQUIRE((by_name.catalog.id == catalog.id));
  REQUIRE((by_name.schema.id == schema.id));
  REQUIRE((by_name.table.id == table.id));
  REQUIRE((by_name.table.location == "public/events.lance"));

  ::hyleon::metadata::ResolvedTableEntry by_id;
  REQUIRE(::hyleon::metadata::ResolveTableById(store, table.id, by_id));
  REQUIRE((by_id.catalog.id == catalog.id));
  REQUIRE((by_id.schema.id == schema.id));
  REQUIRE((by_id.table.id == table.id));
  REQUIRE((by_id.table.snapshot_id == "s1"));

  ::hyleon::metadata::ResolvedTableEntry missing;
  REQUIRE((::hyleon::metadata::ResolveCatalogTable(store, "resolution", "public", "absent",
                                                   missing) == false));
  REQUIRE((::hyleon::metadata::ResolveCatalogTable(store, "resolution", "absent", "events",
                                                   missing) == false));
  REQUIRE((::hyleon::metadata::ResolveTableById(store, table.id + 1000, missing) == false));

  REQUIRE((store.DropCatalog("resolution") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("resolution") == WriteResult::Changed));
}

void RunTableIdentity(MetadataStore& store) {
  Stamp("table identity");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("identity", "/data/identity", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo left;
  SchemaInfo right;
  REQUIRE((store.CreateSchema(catalog.id, "left", "left", left) == WriteResult::Changed));
  REQUIRE((store.CreateSchema(catalog.id, "right", "right", right) == WriteResult::Changed));

  TableInfo first;
  REQUIRE(
      (store.CreateTable(left.id, "first", "left/first.lance", "", first) == WriteResult::Changed));
  TableInfo second;
  REQUIRE((store.CreateTable(left.id, "second", "left/second.lance", "", second) ==
           WriteResult::Changed));

  TableInfo renamed;
  VerifyTableListAndRename(store, left, first, second, renamed);
  VerifyTableMoveAndDrop(store, left, right, first, renamed);
}

void RunTableFragmentsCache(MetadataStore& store) {
  Stamp("table fragments cache");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("fragments_cache", "/data/fragments_cache", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s1", table) ==
           WriteResult::Changed));
  REQUIRE(table.catalog_fragments_json.empty());
  REQUIRE((table.fragments_version == 0));
  const auto data = std::string(R"([{"fragment_id":1,"num_rows":2,"disk_bytes":3}])");
  REQUIRE((store.UpdateTableCatalogFragments(table.id, data, 7, 0) == WriteResult::Changed));
  TableInfo cached;
  REQUIRE(store.GetTableById(table.id, cached));
  REQUIRE((cached.catalog_fragments_json == data));
  REQUIRE((cached.fragments_version == 7));
  REQUIRE((cached.version == table.version));
  REQUIRE((store.UpdateTableCatalogFragments(table.id, "[]", 8, 6) == WriteResult::Unchanged));
  TableInfo after_conflict;
  REQUIRE(store.GetTableById(table.id, after_conflict));
  REQUIRE((after_conflict.catalog_fragments_json == data));
  REQUIRE((after_conflict.fragments_version == 7));
  REQUIRE((store.UpdateTableCatalogFragments(table.id, "[]", 8, after_conflict.fragments_version) ==
           WriteResult::Changed));
  REQUIRE((store.UpdateTableCatalogFragments(int64_t{-1}, "[]", 1, 0) == WriteResult::NotFound));
  REQUIRE((store.RenameTable(table.id, "renamed", table.version) == TableUpdateResult::Updated));
  TableInfo renamed;
  REQUIRE(store.GetTable(schema.id, "renamed", renamed));
  REQUIRE((renamed.catalog_fragments_json == "[]"));
  REQUIRE((renamed.fragments_version == 8));
  REQUIRE((store.DropTable(schema.id, "renamed") == WriteResult::Changed));
  TableInfo dropped;
  REQUIRE(store.GetDeletedTable(schema.id, "renamed", dropped));
  REQUIRE((dropped.catalog_fragments_json == "[]"));
  REQUIRE((dropped.fragments_version == 8));
  REQUIRE((store.RestoreTable(schema.id, "renamed", std::nullopt, renamed) ==
           TableUpdateResult::Updated));
  REQUIRE((renamed.catalog_fragments_json == "[]"));
  REQUIRE((renamed.fragments_version == 8));
  REQUIRE((store.DropCatalog("fragments_cache") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("fragments_cache") == WriteResult::Changed));
}

size_t FunctionRowsNamed(::hyleon::metadata::MetadataStore& store, const char* name) {
  size_t rows = 0;
  for (const auto& function : store.ListFunctions()) {
    rows += function.name == name ? 1 : 0;
  }
  return rows;
}

void VerifyFunctionDisabledFlag(::hyleon::metadata::MetadataStore& store) {
  ::hyleon::metadata::FunctionInfo read;
  REQUIRE((store.SetFunctionDisabled("hyleon_udf_add", true) == WriteResult::Changed));
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE(read.disabled);
  REQUIRE((FunctionRowsNamed(store, "hyleon_udf_add") == 1));

  ::hyleon::metadata::FunctionInfo declared;
  declared.name = "hyleon_udf_add";
  declared.argument_types = "INTEGER";
  declared.return_type = "INTEGER";
  declared.library = "hyleon_test_udf";
  declared.content_digest = "content-two";
  declared.disabled = false;
  REQUIRE((store.UpsertFunction(declared) == WriteResult::Changed));
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE(!read.disabled);
}

void RunFunctionUpsertLifecycle(::hyleon::metadata::MetadataStore& store) {
  ::hyleon::metadata::FunctionInfo declared;
  declared.name = "hyleon_udf_add";
  declared.argument_types = "INTEGER";
  declared.return_type = "INTEGER";
  declared.library = "hyleon_test_udf";
  declared.content_digest = "content-one";
  REQUIRE((store.UpsertFunction(declared) == WriteResult::Changed));

  ::hyleon::metadata::FunctionInfo read;
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE((read.library == "hyleon_test_udf"));
  REQUIRE((read.content_digest == "content-one"));
  REQUIRE(!read.disabled);
  const std::string created_at = read.created_at;

  declared.content_digest = "content-two";
  REQUIRE((store.UpsertFunction(declared) == WriteResult::Changed));
  REQUIRE((FunctionRowsNamed(store, "hyleon_udf_add") == 1));
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE((read.content_digest == "content-two"));
  REQUIRE((read.created_at == created_at));

  VerifyFunctionDisabledFlag(store);
}

void VerifyFunctionRestoreErrorSetAndClear(::hyleon::metadata::MetadataStore& store) {
  ::hyleon::metadata::FunctionInfo read;
  REQUIRE((store.SetFunctionRestoreError("hyleon_udf_add", "the library is gone") ==
           WriteResult::Changed));
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE((read.restore_error == "the library is gone"));
  REQUIRE((store.SetFunctionRestoreError("hyleon_udf_add", "") == WriteResult::Changed));
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE(read.restore_error.empty());
}

void VerifyAbsentFunctionIsRefusedAndCreated(::hyleon::metadata::MetadataStore& store) {
  ::hyleon::metadata::FunctionInfo read;
  REQUIRE((store.GetFunction("no_such_function", read) == false));
  REQUIRE((store.SetFunctionDisabled("no_such_function", true) == WriteResult::NotFound));
  REQUIRE((store.SetFunctionRestoreError("no_such_function", "the library is gone") ==
           WriteResult::NotFound));

  ::hyleon::metadata::FunctionInfo absent;
  absent.name = "hyleon_udf_absent";
  absent.argument_types = "INTEGER";
  absent.return_type = "INTEGER";
  absent.library = "hyleon_test_udf";
  absent.content_digest = "content-absent";
  REQUIRE((store.UpsertFunction(absent) == WriteResult::Changed));
  REQUIRE((FunctionRowsNamed(store, "hyleon_udf_absent") == 1));
  REQUIRE(store.GetFunction("hyleon_udf_absent", read));
  REQUIRE((read.content_digest == "content-absent"));
}

void VerifyDisablingAnAlreadyDisabledFunctionIsNotAChange(
    ::hyleon::metadata::MetadataStore& store) {
  ::hyleon::metadata::FunctionInfo read;
  REQUIRE((store.SetFunctionDisabled("hyleon_udf_add", true) == WriteResult::Changed));
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE(read.disabled);
  REQUIRE((store.SetFunctionDisabled("hyleon_udf_add", true) == WriteResult::Unchanged));
  REQUIRE((store.SetFunctionDisabled("no_such_function", true) == WriteResult::NotFound));
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE(read.disabled);
}

void VerifyRewritingTheSameRestoreErrorIsNotAChange(::hyleon::metadata::MetadataStore& store) {
  ::hyleon::metadata::FunctionInfo read;
  REQUIRE((store.SetFunctionRestoreError("hyleon_udf_add", "the library is gone") ==
           WriteResult::Changed));
  REQUIRE((store.SetFunctionRestoreError("hyleon_udf_add", "the library is gone") ==
           WriteResult::Unchanged));
  REQUIRE((store.SetFunctionRestoreError("no_such_function", "the library is gone") ==
           WriteResult::NotFound));
  REQUIRE(store.GetFunction("hyleon_udf_add", read));
  REQUIRE((read.restore_error == "the library is gone"));
}

void VerifyRewritingTheSameValueIsNotAChange(::hyleon::metadata::MetadataStore& store) {
  VerifyDisablingAnAlreadyDisabledFunctionIsNotAChange(store);
  VerifyRewritingTheSameRestoreErrorIsNotAChange(store);
}

void RunFunctionRestoreErrorAndAbsentRow(::hyleon::metadata::MetadataStore& store) {
  VerifyFunctionRestoreErrorSetAndClear(store);
  VerifyAbsentFunctionIsRefusedAndCreated(store);
  VerifyRewritingTheSameValueIsNotAChange(store);
}

void RunFunctionRegistry(::hyleon::metadata::MetadataStore& store) {
  RunFunctionUpsertLifecycle(store);
  RunFunctionRestoreErrorAndAbsentRow(store);
}

void SeedFunctionRowForConflict(const std::filesystem::path& path) {
  duckdb::DuckDB registry(path.string());
  duckdb::Connection connection(registry);
  auto created = connection.Query(::hyleon::metadata::MetadataSchemaDdl(MetadataBackend::Duckdb));
  REQUIRE((created != nullptr));
  REQUIRE((!created->HasError()));
  auto seeded = connection.Query(
      "INSERT INTO hyleon_function (name, argument_types, return_type, library, content_digest, "
      "disabled, restore_error, created_at, updated_at) VALUES ('hyleon_udf_seeded', 'INTEGER', "
      "'INTEGER', 'hyleon_test_udf', 'content-seeded', false, '', '2026-01-01T00:00:00Z', "
      "'2026-01-01T00:00:00Z')");
  REQUIRE((seeded != nullptr));
  REQUIRE((!seeded->HasError()));
}

void VerifySeededFunctionRowIsReplaced(::hyleon::metadata::MetadataStore& store,
                                       const std::string& created_at) {
  ::hyleon::metadata::FunctionInfo read;
  REQUIRE(store.GetFunction("hyleon_udf_seeded", read));
  REQUIRE((read.content_digest == "content-replacement"));
  REQUIRE((read.created_at == created_at));
  size_t rows = 0;
  for (const auto& function : store.ListFunctions()) {
    rows += function.name == "hyleon_udf_seeded" ? 1 : 0;
  }
  REQUIRE((rows == 1));

  REQUIRE((store.SetFunctionDisabled("hyleon_udf_seeded", true) == WriteResult::Changed));
  REQUIRE(store.GetFunction("hyleon_udf_seeded", read));
  REQUIRE(read.disabled);
  REQUIRE((store.SetFunctionRestoreError("no_such_function", "the library is gone") ==
           WriteResult::NotFound));
  REQUIRE((store.SetFunctionDisabled("no_such_function", true) == WriteResult::NotFound));
}

void RunPreseededFunctionConflict() {
  Stamp("preseeded function conflict");
  const auto path = ScratchPath("hyleon_metadata_function_conflict_test.duckdb");
  const std::string seeded_created_at = "2026-01-01T00:00:00Z";
  RemoveScratchDatabase(path);

  SeedFunctionRowForConflict(path);

  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = path.string();
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  store->Initialize();

  ::hyleon::metadata::FunctionInfo replacement;
  replacement.name = "hyleon_udf_seeded";
  replacement.argument_types = "INTEGER";
  replacement.return_type = "INTEGER";
  replacement.library = "hyleon_test_udf";
  replacement.content_digest = "content-replacement";
  REQUIRE((store->UpsertFunction(replacement) == WriteResult::Changed));

  VerifySeededFunctionRowIsReplaced(*store, seeded_created_at);

  store.reset();
  RemoveScratchDatabase(path);
}

void RunPostgresCleanup(MetadataStore& store) {
  for (const auto& catalog : store.ListAllCatalogs()) {
    if (!catalog.deleted) {
      switch (store.DropCatalog(catalog.name)) {
        case WriteResult::Changed:
        case WriteResult::NotFound:
          break;
        case WriteResult::Unchanged:
        case WriteResult::Duplicate:
          FAIL("the cleanup could not drop the live catalog " + catalog.name);
      }
    }
    switch (store.PurgeCatalog(catalog.name)) {
      case WriteResult::Changed:
        break;
      case WriteResult::NotFound:
        FAIL("the cleanup found no dropped catalog to purge for " + catalog.name);
      case WriteResult::Unchanged:
      case WriteResult::Duplicate:
        FAIL("the cleanup could not purge the dropped catalog " + catalog.name);
    }
  }
  REQUIRE(store.ListAllCatalogs().empty());
  for (const auto& membership : store.ListRoleMembers()) {
    REQUIRE((store.RevokeRole(membership.role_id, membership.member_id) == WriteResult::Changed));
  }
  for (const auto& role : store.ListRoles()) {
    for (const auto& privilege : store.ListPrivilegesForRole(role.id)) {
      REQUIRE((store.RevokePrivilege(privilege.object_type, privilege.object_id, privilege.role_id,
                                     privilege.privilege) == WriteResult::Changed));
    }
  }
  for (const auto& role : store.ListRoles()) {
    switch (store.DropRole(role.name)) {
      case WriteResult::Changed:
      case WriteResult::NotFound:
        break;
      case WriteResult::Unchanged:
      case WriteResult::Duplicate:
        FAIL("the cleanup could not drop the role " + role.name);
    }
  }
  REQUIRE(store.ListRoles().empty());
}

void CreateSnapshotTable(MetadataStore& store, SchemaInfo& schema, TableInfo& table,
                         int64_t& version_before) {
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("snapshots", "/data/snapshots", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  REQUIRE((store.CreateTable(schema.id, "events", "/data/snapshots/events.lance", "snapshot-1",
                             table) == WriteResult::Changed));
  version_before = table.version;

  StatisticsInfo pinned;
  pinned.table_id = table.id;
  pinned.snapshot_id = "snapshot-1";
  pinned.row_count = 10;
  store.UpsertStatistics(pinned);
}

void VerifyStaleSnapshotUpdateRejected(MetadataStore& store, const SchemaInfo& schema,
                                       TableInfo& table, int64_t version_before) {
  REQUIRE((store.UpdateTableSnapshot(table.id, "snapshot-3", version_before) ==
           WriteResult::Unchanged));
  REQUIRE(store.GetTable(schema.id, "events", table));
  REQUIRE((table.snapshot_id == "snapshot-2"));
  REQUIRE((table.version == version_before + 1));
}

void VerifySnapshotUpdate(MetadataStore& store, const SchemaInfo& schema, TableInfo& table,
                          int64_t version_before) {
  REQUIRE(
      (store.UpdateTableSnapshot(table.id, "snapshot-2", version_before) == WriteResult::Changed));
  REQUIRE(store.GetTable(schema.id, "events", table));
  REQUIRE((table.snapshot_id == "snapshot-2"));
  REQUIRE((table.version == version_before + 1));

  auto statistics = store.ListStatistics(table.id);
  REQUIRE((statistics.size() == 1));
  REQUIRE((statistics[0].snapshot_id == "snapshot-1"));
  REQUIRE((statistics[0].row_count == 10));

  VerifyStaleSnapshotUpdateRejected(store, schema, table, version_before);
}

void VerifySnapshotReplacement(MetadataStore& store, const SchemaInfo& schema, TableInfo& table) {
  REQUIRE((store.ListStatistics(table.id).size() == 1));
  TableInfo replacement;
  REQUIRE((store.ReplaceTable(schema.id, "events", "/data/snapshots/events.lance", "snapshot-9",
                              replacement) == WriteResult::Changed));
  REQUIRE((replacement.id != table.id));
  REQUIRE((replacement.snapshot_id == "snapshot-9"));
  REQUIRE(store.ListStatistics(table.id).empty());
  REQUIRE(store.ListStatistics(replacement.id).empty());
  REQUIRE((store.GetTableById(table.id, replacement) == false));
  REQUIRE((store.DropCatalog("snapshots") == WriteResult::Changed));
}

void RunSnapshotSemantics(MetadataStore& store) {
  Stamp("snapshot semantics");
  SchemaInfo schema;
  TableInfo table;
  int64_t version_before = 0;
  CreateSnapshotTable(store, schema, table, version_before);
  VerifySnapshotUpdate(store, schema, table, version_before);
  VerifySnapshotReplacement(store, schema, table);
}

void CollectStatisticsForSnapshot(MetadataStore& store, int64_t table_id,
                                  const std::string& snapshot_id, int64_t row_count) {
  StatisticsInfo statistics;
  statistics.table_id = table_id;
  statistics.snapshot_id = snapshot_id;
  statistics.row_count = row_count;
  statistics.columns_json = "[]";
  statistics.collected_at = "2026-01-01T00:00:00Z";
  store.UpsertStatistics(statistics);
}

void AdvanceAndCollectStatistics(MetadataStore& store, int64_t table_id,
                                 const std::string& snapshot_id, int64_t& pointer_version,
                                 int64_t row_count) {
  REQUIRE(
      (store.UpdateTableSnapshot(table_id, snapshot_id, pointer_version) == WriteResult::Changed));
  pointer_version++;
  CollectStatisticsForSnapshot(store, table_id, snapshot_id, row_count);
}

int64_t CountStatisticsRowsForSnapshot(MetadataStore& store, int64_t table_id,
                                       const std::string& snapshot_id) {
  int64_t count = 0;
  for (const auto& row : store.ListStatistics(table_id)) {
    if (row.snapshot_id == snapshot_id) {
      count++;
    }
  }
  return count;
}

std::string VersionSnapshotId(int64_t version) {
  auto digits = std::to_string(version);
  digits.insert(0, 12 - digits.size(), '0');
  return "lance-version:" + digits;
}

void VerifyRetentionWindowEviction(MetadataStore& store, int64_t table_id, int64_t bound);

void VerifyStatisticsRetentionWindow(MetadataStore& store, const TableInfo& table) {
  constexpr int64_t kBound = ::hyleon::metadata::kStatisticsRetentionPerTable;
  int64_t pointer_version = table.version;
  for (int64_t index = 0; index < kBound; index++) {
    const std::string snapshot_id = "s0" + std::to_string(index);
    AdvanceAndCollectStatistics(store, table.id, snapshot_id, pointer_version, 100 + index);
    REQUIRE((store.ListStatistics(table.id).size() == static_cast<size_t>(index + 1)));
  }

  AdvanceAndCollectStatistics(store, table.id, "a-current", pointer_version, 7);

  VerifyRetentionWindowEviction(store, table.id, kBound);
}

void VerifyRetentionWindowEviction(MetadataStore& store, int64_t table_id, int64_t bound) {
  const auto rows = store.ListStatistics(table_id);
  REQUIRE((rows.size() == static_cast<size_t>(bound)));
  bool current_kept = false;
  bool evicted_read_back = false;
  for (const auto& row : rows) {
    if (row.snapshot_id == "a-current") {
      current_kept = true;
      REQUIRE((row.row_count == 7));
    }
    if (row.snapshot_id == "s00") {
      evicted_read_back = true;
    }
    REQUIRE((row.row_count != 100));
  }
  REQUIRE(current_kept);
  REQUIRE((evicted_read_back == false));
  REQUIRE((CountStatisticsRowsForSnapshot(store, table_id, "s00") == 0));
  REQUIRE((CountStatisticsRowsForSnapshot(store, table_id, "never-analyzed") == 0));
}

void VerifyPaddedStatisticsRetention(MetadataStore& store, const SchemaInfo& schema) {
  constexpr int64_t kBound = ::hyleon::metadata::kStatisticsRetentionPerTable;
  constexpr int64_t kAnalyses = 3 * kBound;
  TableInfo padded;
  REQUIRE((store.CreateTable(schema.id, "padded", "/data/retention/padded.lance", "p0", padded) ==
           WriteResult::Changed));
  int64_t padded_version = padded.version;
  int64_t written = 0;
  for (int64_t version = 1; version <= kAnalyses; version++) {
    const std::string snapshot_id = VersionSnapshotId(version);
    REQUIRE((store.UpdateTableSnapshot(padded.id, snapshot_id, padded_version) ==
             WriteResult::Changed));
    padded_version++;
    CollectStatisticsForSnapshot(store, padded.id, snapshot_id, 1000 + version);
    written = version;
    const auto kept = static_cast<size_t>(version < kBound ? version : kBound);
    REQUIRE((store.ListStatistics(padded.id).size() == kept));
  }
  const auto retained = store.ListStatistics(padded.id);
  REQUIRE((retained.size() == static_cast<size_t>(kBound)));
  REQUIRE((retained.front().snapshot_id == VersionSnapshotId(written)));
  REQUIRE((retained.front().row_count == 1000 + written));
  REQUIRE((retained.back().snapshot_id == VersionSnapshotId(written - kBound + 1)));
  REQUIRE(
      (CountStatisticsRowsForSnapshot(store, padded.id, VersionSnapshotId(written - kBound)) == 0));
}

void VerifyStatisticsRetentionIsolation(MetadataStore& store, const SchemaInfo& schema,
                                        const TableInfo& table) {
  constexpr int64_t kBound = ::hyleon::metadata::kStatisticsRetentionPerTable;
  TableInfo other;
  REQUIRE((store.CreateTable(schema.id, "other", "/data/retention/other.lance", "o0", other) ==
           WriteResult::Changed));
  for (int64_t index = 0; index < kBound; index++) {
    const std::string snapshot_id = "o" + std::to_string(index);
    REQUIRE((store.UpdateTableSnapshot(other.id, snapshot_id, other.version + index) ==
             WriteResult::Changed));
    CollectStatisticsForSnapshot(store, other.id, snapshot_id, index);
  }
  REQUIRE((store.ListStatistics(other.id).size() == static_cast<size_t>(kBound)));
  REQUIRE((store.ListStatistics(table.id).size() == static_cast<size_t>(kBound)));
}

void RunStatisticsRetention(MetadataStore& store) {
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("retention", "/data/retention", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "/data/retention/events.lance", "s00", table) ==
           WriteResult::Changed));

  VerifyStatisticsRetentionWindow(store, table);
  VerifyPaddedStatisticsRetention(store, schema);
  VerifyStatisticsRetentionIsolation(store, schema, table);
}

void VerifyLiveTableIsNotPurged(MetadataStore& store, const SchemaInfo& schema) {
  REQUIRE(store.ListDroppedTables(schema.id).empty());
  REQUIRE((store.PurgeTable(schema.id, "live") == WriteResult::NotFound));
  TableInfo still_live;
  REQUIRE(store.GetTable(schema.id, "live", still_live));
}

void VerifyDroppedTableTombstoneIsListed(MetadataStore& store, const SchemaInfo& schema,
                                         const TableInfo& dropped) {
  REQUIRE((store.DropTable(schema.id, "dropped") == WriteResult::Changed));
  const auto tombstones = store.ListDroppedTables(schema.id);
  REQUIRE((tombstones.size() == 1));
  REQUIRE((tombstones[0].id == dropped.id));
  REQUIRE((tombstones[0].location == "staging/dropped.lance"));
  REQUIRE(tombstones[0].deleted);
  REQUIRE(tombstones[0].purge_started_at.empty());
  TableInfo tombstone;
  REQUIRE(store.GetDeletedTable(schema.id, "dropped", tombstone));
  REQUIRE((tombstone.id == dropped.id));
  TableInfo taken;
  REQUIRE((store.CreateTable(schema.id, "dropped", "staging/dropped.lance", "snapshot-3", taken) ==
           WriteResult::Duplicate));
  REQUIRE((store.ListTables(schema.id).size() == 1));
  REQUIRE((store.ListStatistics(dropped.id).size() == 1));
}

void VerifyPurgedTableIsGone(MetadataStore& store, const SchemaInfo& schema, int64_t dropped_id) {
  REQUIRE((store.BeginPurgeTable(schema.id, "dropped") == WriteResult::Changed));
  TableInfo marked;
  REQUIRE(store.GetDeletedTable(schema.id, "dropped", marked));
  REQUIRE(!marked.purge_started_at.empty());
  REQUIRE((store.BeginPurgeTable(schema.id, "dropped") == WriteResult::Unchanged));
  REQUIRE((store.PurgeTable(schema.id, "dropped") == WriteResult::Changed));
  TableInfo gone;
  REQUIRE((store.GetDeletedTable(schema.id, "dropped", gone) == false));
  REQUIRE(store.ListDroppedTables(schema.id).empty());
  REQUIRE(store.ListStatistics(dropped_id).empty());
  TableInfo restored;
  REQUIRE((store.RestoreTable(schema.id, "dropped", std::nullopt, restored) ==
           TableUpdateResult::NotFound));
  REQUIRE((store.PurgeTable(schema.id, "dropped") == WriteResult::NotFound));
  REQUIRE((store.PurgeTable(schema.id, "never_registered") == WriteResult::NotFound));
}

void VerifyDroppedTablePurge(MetadataStore& store, const SchemaInfo& schema,
                             const TableInfo& dropped) {
  VerifyDroppedTableTombstoneIsListed(store, schema, dropped);
  VerifyPurgedTableIsGone(store, schema, dropped.id);

  TableInfo recreated;
  REQUIRE((store.CreateTable(schema.id, "dropped", "staging/dropped.lance", "snapshot-3",
                             recreated) == WriteResult::Changed));
  REQUIRE((recreated.id != dropped.id));
}

void VerifySchemaTombstoneKeepsTables(MetadataStore& store, const CatalogInfo& catalog,
                                      const SchemaInfo& other);

void VerifyDroppedSchemaTombstones(MetadataStore& store, const CatalogInfo& catalog,
                                   const SchemaInfo& schema) {
  SchemaInfo other;
  REQUIRE((store.CreateSchema(catalog.id, "other", "other", other) == WriteResult::Changed));
  TableInfo other_table;
  REQUIRE(
      (store.CreateTable(other.id, "t", "other/t.lance", "", other_table) == WriteResult::Changed));
  REQUIRE((store.DropTable(other.id, "t") == WriteResult::Changed));
  REQUIRE((store.ListDroppedTables(other.id).size() == 1));
  REQUIRE(store.ListDroppedTables(schema.id).empty());

  REQUIRE((store.DropSchema(catalog.id, "other") == WriteResult::Changed));
  VerifySchemaTombstoneKeepsTables(store, catalog, other);
}

void VerifySchemaTombstoneKeepsTables(MetadataStore& store, const CatalogInfo& catalog,
                                      const SchemaInfo& other) {
  SchemaInfo gone;
  REQUIRE((store.GetSchema(catalog.id, "other", gone) == false));
  const auto dropped_schemas = store.ListDroppedSchemas(catalog.id);
  REQUIRE((dropped_schemas.size() == 1));
  REQUIRE((dropped_schemas[0].id == other.id));
  REQUIRE((store.ListDroppedTables(dropped_schemas[0].id).size() == 1));
  REQUIRE((dropped_schemas[0].name != "staging"));
}

void VerifyMissingTableResetsTheOutParameter(MetadataStore& store) {
  TableInfo table;
  table.id = 4242;
  table.name = "stale";
  REQUIRE((store.GetTable(int64_t{-1}, "absent", table) == false));
  REQUIRE((table.id == 0));
  REQUIRE(table.name.empty());
}

void VerifyMissingCatalogResetsTheOutParameter(MetadataStore& store) {
  CatalogInfo catalog;
  catalog.id = 4242;
  catalog.name = "stale";
  REQUIRE((store.GetCatalog("absent", catalog) == false));
  REQUIRE((catalog.id == 0));
  REQUIRE(catalog.name.empty());
}

void VerifyMissingSchemaResetsTheOutParameter(MetadataStore& store) {
  SchemaInfo schema;
  schema.id = 4242;
  schema.name = "stale";
  REQUIRE((store.GetSchema(int64_t{-1}, "absent", schema) == false));
  REQUIRE((schema.id == 0));
  REQUIRE(schema.name.empty());
}

void VerifyMissingFunctionResetsTheOutParameter(MetadataStore& store) {
  ::hyleon::metadata::FunctionInfo function;
  function.name = "stale";
  REQUIRE((store.GetFunction("absent", function) == false));
  REQUIRE(function.name.empty());
}

void VerifyReadsLeaveNoStaleRowInTheOutParameter(MetadataStore& store) {
  VerifyMissingTableResetsTheOutParameter(store);
  VerifyMissingCatalogResetsTheOutParameter(store);
  VerifyMissingSchemaResetsTheOutParameter(store);
  VerifyMissingFunctionResetsTheOutParameter(store);
}

void VerifySnapshotUpdateTellsAConflictFromADroppedTable(MetadataStore& store) {
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("snapshot_branches", "/data/branches", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s1", table) ==
           WriteResult::Changed));

  REQUIRE((store.UpdateTableSnapshot(table.id, "s2", table.version - 1) == WriteResult::Unchanged));
  REQUIRE((store.UpdateTableSnapshot(int64_t{-1}, "s2", table.version) == WriteResult::NotFound));
  REQUIRE((store.UpdateTableSnapshot(table.id, "s2", table.version) == WriteResult::Changed));

  REQUIRE((store.DropTable(schema.id, "events") == WriteResult::Changed));
  REQUIRE((store.UpdateTableSnapshot(table.id, "s3", table.version + 1) == WriteResult::NotFound));
  REQUIRE((store.DropCatalog("snapshot_branches") == WriteResult::Changed));
}

void RunDroppedTablePurge(MetadataStore& store) {
  Stamp("dropped table purge");

  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("purge_lake", "/data/purge", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "staging", "staging", schema) == WriteResult::Changed));

  TableInfo live;
  REQUIRE((store.CreateTable(schema.id, "live", "staging/live.lance", "snapshot-1", live) ==
           WriteResult::Changed));
  TableInfo dropped;
  REQUIRE((store.CreateTable(schema.id, "dropped", "staging/dropped.lance", "snapshot-2",
                             dropped) == WriteResult::Changed));
  StatisticsInfo statistics;
  statistics.table_id = dropped.id;
  statistics.snapshot_id = "snapshot-2";
  statistics.row_count = 3;
  store.UpsertStatistics(statistics);

  VerifyLiveTableIsNotPurged(store, schema);
  VerifyDroppedTablePurge(store, schema, dropped);
  VerifyDroppedSchemaTombstones(store, catalog, schema);

  REQUIRE((store.DropCatalog("purge_lake") == WriteResult::Changed));
}

void CreateInterruptedCascadeRegistry(const MetadataConfig& config, int64_t& table_id,
                                      int64_t& live_schema_id) {
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  store->Initialize();
  CatalogInfo catalog;
  REQUIRE((store->CreateCatalog("interrupted", "/data/interrupted", CatalogStorage::Local,
                                CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store->CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  live_schema_id = schema.id;
  TableInfo table;
  REQUIRE((store->CreateTable(schema.id, "events", "/data/interrupted/events.lance", "s1", table) ==
           WriteResult::Changed));
  StatisticsInfo statistics;
  statistics.table_id = table.id;
  statistics.snapshot_id = "s1";
  statistics.row_count = 3;
  store->UpsertStatistics(statistics);
  table_id = table.id;
}

void TombstoneInterruptedCatalog(const std::filesystem::path& path) {
  duckdb::DuckDB registry(path.string());
  duckdb::Connection connection(registry);
  auto tombstone = connection.Prepare(::hyleon::metadata::kDeleteCatalog);
  REQUIRE((tombstone != nullptr));
  REQUIRE((tombstone->Execute(::hyleon::metadata::NowIso8601(), duckdb::Value("interrupted"))));
}

void VerifyInterruptedCascadeIsCompleted(const MetadataConfig& config, int64_t table_id,
                                         int64_t live_schema_id) {
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  store->Initialize();
  REQUIRE((store->ListCatalogs().empty()));
  REQUIRE((store->ListStatistics(table_id).size() == 1));

  REQUIRE((store->DropCatalog("interrupted") == WriteResult::Unchanged));
  SchemaInfo tombstoned_schema;
  REQUIRE((store->GetSchemaById(live_schema_id, tombstoned_schema) == false));
  REQUIRE((store->ListStatistics(table_id).size() == 1));
}

void RunInterruptedCascade() {
  const auto path = ScratchPath("hyleon_metadata_interrupted_cascade_test.duckdb");
  RemoveScratchDatabase(path);

  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = path.string();

  int64_t table_id = 0;
  int64_t live_schema_id = 0;
  CreateInterruptedCascadeRegistry(config, table_id, live_schema_id);
  REQUIRE((table_id > 0));

  TombstoneInterruptedCatalog(path);

  VerifyInterruptedCascadeIsCompleted(config, table_id, live_schema_id);

  RemoveScratchDatabase(path);
}

void RunConcurrentAccess(MetadataStore& store) {
  Stamp("concurrent access");
  constexpr int kThreads = 8;
  constexpr int kRounds = 3;
  std::vector<int> failures_per_thread(kThreads, 0);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int index = 0; index < kThreads; index++) {
    threads.emplace_back([&store, index, &failures_per_thread]() {
      const std::string catalog_name = "concurrent_" + std::to_string(index);
      for (int round = 0; round < kRounds; round++) {
        CatalogInfo catalog;
        if (store.CreateCatalog(catalog_name, "/data/concurrent", CatalogStorage::Local,
                                CatalogOwnership::Managed, "", catalog) != WriteResult::Changed) {
          failures_per_thread[index]++;
          continue;
        }
        SchemaInfo schema;
        if (store.CreateSchema(catalog.id, "public", "public", schema) != WriteResult::Changed) {
          failures_per_thread[index]++;
          continue;
        }
        TableInfo table;
        if (store.CreateTable(schema.id, "events", "/data/concurrent/events.lance", "s1", table) !=
            WriteResult::Changed) {
          failures_per_thread[index]++;
          continue;
        }
        StatisticsInfo statistics;
        statistics.table_id = table.id;
        statistics.snapshot_id = "s1";
        statistics.row_count = round;
        store.UpsertStatistics(statistics);
        if (store.ListStatistics(table.id).size() != 1) {
          failures_per_thread[index]++;
        }
        (void)store.ListCatalogs();
        if (store.DropCatalog(catalog_name) != WriteResult::Changed) {
          failures_per_thread[index]++;
        }
        if (store.PurgeCatalog(catalog_name) != WriteResult::Changed) {
          failures_per_thread[index]++;
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  for (int index = 0; index < kThreads; index++) {
    REQUIRE((failures_per_thread[index] == 0));
  }
  for (const auto& catalog : store.ListCatalogs()) {
    REQUIRE((catalog.name.rfind("concurrent_", 0) != 0));
  }
}

std::filesystem::path ScratchDatabase(const std::string& name) {
  const auto path = ScratchPath(name);
  RemoveScratchDatabase(path);
  return path;
}

MetadataConfig DuckdbConfigFor(const std::filesystem::path& path) {
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = path.string();
  return config;
}

void SeedBatchCatalog(::hyleon::metadata::MetadataStore& store, int catalog_index,
                      std::vector<::hyleon::metadata::CatalogInfo>& catalogs) {
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("batch_catalog_" + std::to_string(catalog_index),
                               "/data/batch_catalog_" + std::to_string(catalog_index),
                               CatalogStorage::Local, CatalogOwnership::Managed, "",
                               catalog) == WriteResult::Changed));
  catalogs.push_back(catalog);
}

void SeedBatchSchema(::hyleon::metadata::MetadataStore& store, int64_t catalog_id,
                     int schema_index) {
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog_id, "schema_" + std::to_string(schema_index),
                              "schema_" + std::to_string(schema_index),
                              schema) == WriteResult::Changed));
}

void SeedBatchTables(::hyleon::metadata::MetadataStore& store, int64_t schema_id) {
  constexpr int kTables = 10;
  for (int table_index = 0; table_index < kTables; table_index++) {
    TableInfo table;
    REQUIRE((store.CreateTable(schema_id, "table_" + std::to_string(table_index),
                               "table_" + std::to_string(table_index) + ".lance", "",
                               table) == WriteResult::Changed));
  }
}

void SeedBatchRegistry(::hyleon::metadata::MetadataStore& store,
                       std::vector<::hyleon::metadata::CatalogInfo>& catalogs) {
  constexpr int kCatalogs = 2;
  constexpr int kSchemas = 4;
  for (int catalog_index = 0; catalog_index < kCatalogs; catalog_index++) {
    SeedBatchCatalog(store, catalog_index, catalogs);
    for (int schema_index = 0; schema_index < kSchemas; schema_index++) {
      SeedBatchSchema(store, catalogs.back().id, schema_index);
    }
  }
  for (const auto& schema : store.ListSchemas(catalogs.front().id)) {
    SeedBatchTables(store, schema.id);
  }
  for (const auto& schema : store.ListSchemas(catalogs.back().id)) {
    SeedBatchTables(store, schema.id);
  }
}

std::size_t RequireTablesListedByTree(::hyleon::metadata::MetadataStore& store,
                                      const ::hyleon::metadata::CatalogTree& tree,
                                      int64_t schema_id) {
  std::size_t listed = 0;
  for (const auto& table : store.ListTables(schema_id)) {
    const auto* const found = tree.FindTable(schema_id, table.name);
    REQUIRE((found != nullptr));
    if (found == nullptr) {
      continue;
    }
    REQUIRE((found->location == table.location));
    REQUIRE((found->version == table.version));
    REQUIRE((found->snapshot_id == table.snapshot_id));
    listed++;
  }
  return listed;
}

std::size_t RequireTreeMatchesCatalog(::hyleon::metadata::MetadataStore& store,
                                      int64_t catalog_id) {
  const auto tree = store.ListCatalogTrees(false, false);
  std::size_t table_count = 0;
  for (const auto& schema : store.ListSchemas(catalog_id)) {
    REQUIRE((tree.FindSchema(schema.name) != nullptr));
    table_count += RequireTablesListedByTree(store, tree, schema.id);
  }
  return table_count;
}

void SeedCacheRegistry(::hyleon::metadata::MetadataStore& store, SchemaInfo& schema) {
  constexpr int kTables = 16;
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("cache_catalog", "/data/cache", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  REQUIRE((store.CreateSchema(catalog.id, "cache_schema", "cache_schema", schema) ==
           WriteResult::Changed));
  for (int index = 0; index < kTables; index++) {
    TableInfo table;
    REQUIRE((store.CreateTable(schema.id, "cache_table_" + std::to_string(index),
                               "cache_table_" + std::to_string(index) + ".lance", "",
                               table) == WriteResult::Changed));
  }
}

void RequireEveryTableReads(int iterations, const SchemaInfo& schema,
                            ::hyleon::metadata::MetadataStore& store) {
  constexpr int kTables = 16;
  for (int round = 0; round < iterations; round++) {
    for (int index = 0; index < kTables; index++) {
      TableInfo table;
      REQUIRE(store.GetTable(schema.id, "cache_table_" + std::to_string(index), table));
    }
  }
}

void RunStatementCacheIsUsed() {
  const auto path = ScratchDatabase("hyleon_metadata_cache_test.duckdb");
  auto store = ::hyleon::metadata::CreateMetadataStore(DuckdbConfigFor(path));
  store->Initialize();
  SchemaInfo schema;
  SeedCacheRegistry(*store, schema);
  ::hyleon::metadata::MetadataStatementCounters::Enable();
  ::hyleon::metadata::MetadataStatementCounters::Reset();
  RequireEveryTableReads(1, schema, *store);
  const auto first = ::hyleon::metadata::MetadataStatementCounters::Read();
  REQUIRE((first.statements == 0));
  REQUIRE((first.prepares == 0));
  REQUIRE((first.reuse == 16));
  ::hyleon::metadata::MetadataStatementCounters::Reset();
  RequireEveryTableReads(1, schema, *store);
  const auto second = ::hyleon::metadata::MetadataStatementCounters::Read();
  REQUIRE((second.statements == 0));
  REQUIRE((second.prepares == 0));
  REQUIRE((second.reuse == 16));
  RemoveScratchDatabase(path);
}

void RunCatalogTreeFlattensTraversal() {
  const auto path = ScratchDatabase("hyleon_metadata_tree_test.duckdb");
  auto store = ::hyleon::metadata::CreateMetadataStore(DuckdbConfigFor(path));
  store->Initialize();
  std::vector<CatalogInfo> catalogs;
  SeedBatchRegistry(*store, catalogs);
  REQUIRE((catalogs.size() == 2));
  constexpr std::size_t kSchemasPerCatalog = 4;
  constexpr std::size_t kTablesPerCatalog = 40;
  ::hyleon::metadata::MetadataStatementCounters::Reset();
  (void)store->ListCatalogTrees(false, false);
  ::hyleon::metadata::MetadataStatementCounters::Enable();
  ::hyleon::metadata::MetadataStatementCounters::Reset();
  REQUIRE((RequireTreeMatchesCatalog(*store, catalogs.front().id) == kTablesPerCatalog));
  const auto counted = ::hyleon::metadata::MetadataStatementCounters::Read();
  INFO("statements " << counted.statements << " prepares " << counted.prepares << " reuse "
                     << counted.reuse);
  REQUIRE((counted.statements <= 2));
  REQUIRE((counted.prepares <= 2));
  const auto dropped = store->ListCatalogTrees(true, true);
  REQUIRE((dropped.catalogs.size() == catalogs.size()));
  REQUIRE((dropped.schemas.size() == 2 * kSchemasPerCatalog));
  REQUIRE((dropped.tables.empty()));
  RemoveScratchDatabase(path);
}

void RunUniqueViolationPredicate() {
  REQUIRE(::hyleon::metadata::IsUniqueConstraintViolation(
      "Duplicate key \"name: analytics\" violates unique constraint."));
  REQUIRE(::hyleon::metadata::IsUniqueConstraintViolation(
      "duplicate key value violates unique constraint \"hyleon_catalog_name_key\""));
  REQUIRE(::hyleon::metadata::IsUniqueConstraintViolation(
      "Duplicate key \"id: 1\" violates primary key constraint."));
  REQUIRE(::hyleon::metadata::IsUniqueConstraintViolation(
      "Constraint Error: PRIMARY KEY or UNIQUE constraint violation: duplicate key \"tx\""));
  REQUIRE(!::hyleon::metadata::IsUniqueConstraintViolation(
      "NOT NULL constraint failed: hyleon_table.name"));
  REQUIRE(!::hyleon::metadata::IsUniqueConstraintViolation(
      "CHECK constraint failed: hyleon_metadata_version"));
  REQUIRE(!::hyleon::metadata::IsUniqueConstraintViolation(
      "Violates foreign key constraint because key \"x\" does not exist"));
  REQUIRE(!::hyleon::metadata::IsUniqueConstraintViolation("IO Error: No such file or directory"));
}

void CheckIntegerConversionAcceptedValues() {
  using ::hyleon::metadata::ParseMetadataInteger;

  REQUIRE((ParseMetadataInteger("0", "a test row") == 0));
  REQUIRE((ParseMetadataInteger("42", "a test row") == 42));
  REQUIRE((ParseMetadataInteger("-7", "a test row") == -7));
  REQUIRE((ParseMetadataInteger("9223372036854775807", "a test row") == INT64_MAX));
  REQUIRE((ParseMetadataInteger("-9223372036854775808", "a test row") == INT64_MIN));
}

void CheckIntegerConversionRejectedValues() {
  using ::hyleon::metadata::ParseMetadataInteger;

  for (const char* const text : {"", "abc", "12x", "1.5", " 42", "9223372036854775808"}) {
    REQUIRE_THROWS_AS(ParseMetadataInteger(text, "a test row"), ::hyleon::metadata::MetadataError);
  }
}

void CheckIntegerConversionMessage() {
  using ::hyleon::metadata::ParseMetadataInteger;

  std::string message;
  try {
    ParseMetadataInteger("abc", "the table version of hyleon_table");
  } catch (const ::hyleon::metadata::MetadataError& error) {
    message = error.what();
  }
  REQUIRE((message.find("metadata:") == 0));
  REQUIRE((message.find("the table version of hyleon_table") != std::string::npos));
  REQUIRE((message.find("abc") != std::string::npos));
}

void RunIntegerConversionAgreement() {
  std::cout << "  integer conversion" << '\n';
  CheckIntegerConversionAcceptedValues();
  CheckIntegerConversionRejectedValues();
  CheckIntegerConversionMessage();
}

void RunSwapVersionConflict(MetadataStore& store) {
  std::cout << "  swap version conflict" << '\n';
  Stamp("swap version conflict");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("swap_conflict", "/data/swap_conflict", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo first;
  REQUIRE((store.CreateTable(schema.id, "first", "/data/swap_conflict/first.lance", "s1", first) ==
           WriteResult::Changed));
  TableInfo second;
  REQUIRE((store.CreateTable(schema.id, "second", "/data/swap_conflict/second.lance", "s1",
                             second) == WriteResult::Changed));
  const int64_t before_swap = store.CurrentCommitTsn();
  REQUIRE((store.SwapTables(first.id, second.id, first.version, second.version) ==
           TableUpdateResult::Updated));
  const int64_t after_swap = store.CurrentCommitTsn();
  TableInfo swapped;
  REQUIRE(store.LookupCatalogTable(schema.id, "first", after_swap, swapped));
  REQUIRE((swapped.id == second.id));
  REQUIRE((swapped.location == "/data/swap_conflict/second.lance"));
  REQUIRE(store.LookupCatalogTable(schema.id, "second", after_swap, swapped));
  REQUIRE((swapped.id == first.id));
  REQUIRE((swapped.location == "/data/swap_conflict/first.lance"));
  REQUIRE(store.LookupCatalogTable(schema.id, "first", before_swap, swapped));
  REQUIRE((swapped.id == first.id));
  REQUIRE(store.LookupCatalogTable(schema.id, "second", before_swap, swapped));
  REQUIRE((swapped.id == second.id));
  REQUIRE((store.SwapTables(first.id, second.id, first.version, second.version) ==
           TableUpdateResult::VersionConflict));
  TableInfo reread;
  REQUIRE(store.GetTableById(first.id, reread));
  REQUIRE((reread.version == first.version + 2));
  REQUIRE((store.SwapTables(first.id, second.id, first.version, second.version + 1) ==
           TableUpdateResult::VersionConflict));
  REQUIRE((store.DropCatalog("swap_conflict") == WriteResult::Changed));
  const int64_t dropped_at = store.CurrentCommitTsn();
  REQUIRE(!store.LookupCatalogTable(schema.id, "first", dropped_at, swapped));
  REQUIRE(!store.LookupCatalogTable(schema.id, "second", dropped_at, swapped));
  SchemaInfo gone;
  REQUIRE(!store.LookupCatalogSchema(catalog.id, "public", dropped_at, gone));
  std::vector<TableInfo> listed;
  store.ListCatalogTables(schema.id, dropped_at, listed);
  REQUIRE(listed.empty());

  CatalogInfo restored_catalog;
  REQUIRE((store.RestoreCatalog("swap_conflict", std::nullopt, restored_catalog) ==
           WriteResult::Changed));
  const int64_t restored_at = store.CurrentCommitTsn();
  TableInfo restored;
  REQUIRE(store.LookupCatalogTable(schema.id, "first", restored_at, restored));
  REQUIRE((restored.id == second.id));
  REQUIRE(store.LookupCatalogTable(schema.id, "second", restored_at, restored));
  REQUIRE((restored.id == first.id));
  SchemaInfo restored_schema;
  REQUIRE(store.LookupCatalogSchema(catalog.id, "public", restored_at, restored_schema));
  REQUIRE((restored_schema.id == schema.id));
  REQUIRE((store.DropCatalog("swap_conflict") == WriteResult::Changed));
}

std::string OpenSchemaRegistry(StaleSchemaRegistry& stale, const std::function<void()>& write) {
  write();
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = stale.path.string();
  try {
    auto store = ::hyleon::metadata::CreateMetadataStore(config);
    store->Initialize();
  } catch (const ::hyleon::metadata::MetadataError& error) {
    return {error.what()};
  }
  return {};
}

void VerifyNewerSchemaVersionIsRefused(StaleSchemaRegistry& stale) {
  const std::string newer = OpenSchemaRegistry(stale, [&] { stale.Write(999); });
  REQUIRE(!newer.empty());
  REQUIRE((newer.find("999") != std::string::npos));
  REQUIRE((newer.find("newer") != std::string::npos));
  const auto newer_registry = ReadRegistryState(stale.path);
  REQUIRE((newer_registry.hyleon_tables == 1));
  REQUIRE((newer_registry.hyleon_sequences == 0));
  REQUIRE(newer_registry.version_table_present);
  REQUIRE((newer_registry.schema_version == 999));
}

void VerifyOlderSchemaVersionIsRefused(StaleSchemaRegistry& stale) {
  const std::string older = OpenSchemaRegistry(stale, [&] { stale.Write(0); });
  REQUIRE(!older.empty());
  REQUIRE((older.find("records schema version 0") != std::string::npos));
  REQUIRE((older.find("no migration") != std::string::npos));
  const auto older_registry = ReadRegistryState(stale.path);
  REQUIRE((older_registry.hyleon_tables == 1));
  REQUIRE((older_registry.hyleon_sequences == 0));
  REQUIRE(older_registry.version_table_present);
  REQUIRE((older_registry.schema_version == 0));
}

void VerifyRejectedSchemaVersions(StaleSchemaRegistry& stale) {
  VerifyNewerSchemaVersionIsRefused(stale);
  VerifyOlderSchemaVersionIsRefused(stale);
}

void VerifySchemaVersionFourMigrated(StaleSchemaRegistry& stale) {
  REQUIRE(OpenSchemaRegistry(stale, [&] { stale.Write(4); }).empty());
  const auto migrated = ReadRegistryState(stale.path);
  REQUIRE((migrated.hyleon_tables == 20));
  REQUIRE((migrated.hyleon_sequences == 8));
  REQUIRE((migrated.schema_version == 11));
}

void VerifyVersionFiveLayoutMigrated(StaleSchemaRegistry& stale) {
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = stale.path.string();
  stale.WriteVersionFiveLayout();
  {
    auto store = ::hyleon::metadata::CreateMetadataStore(config);
    store->Initialize();
    CatalogInfo catalog;
    REQUIRE((store->CreateCatalog("migrated", "/data/migrated", CatalogStorage::Local,
                                  CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
    SchemaInfo schema;
    REQUIRE((store->CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
    TableInfo table;
    REQUIRE((store->CreateTable(schema.id, "events", "public/events.lance", "s1", table) ==
             WriteResult::Changed));
    REQUIRE((table.statistics_retention == 0));
    IndexInfo created_index;
    const IndexInfo prototype = IndexOn(table.id, "events_by_id", "BTREE");
    REQUIRE((store->CreateIndex(prototype, created_index) == WriteResult::Changed));
    REQUIRE((store->DropCatalog("migrated") == WriteResult::Changed));
    REQUIRE((store->PurgeCatalog("migrated") == WriteResult::Changed));
  }
  const auto migrated = ReadRegistryState(stale.path);
  REQUIRE((migrated.hyleon_tables == 20));
  REQUIRE((migrated.hyleon_sequences == 8));
  REQUIRE((migrated.schema_version == 11));
  duckdb::DuckDB database(stale.path.string());
  duckdb::Connection connection(database);
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM duckdb_columns() WHERE table_name = 'hyleon_table' "
                  "AND column_name IN ('statistics_retention', 'purge_started_at', "
                  "'dataset_version', 'fragments_json', 'catalog_fragments_json', "
                  "'fragments_version')") == 6));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM duckdb_columns() WHERE table_name = 'hyleon_catalog' "
                  "AND column_name = 'purge_started_at'") == 1));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM duckdb_columns() WHERE table_name = 'hyleon_schema' "
                  "AND column_name = 'purge_started_at'") == 1));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM duckdb_columns() WHERE table_name = 'hyleon_table' "
                  "AND column_name IN ('dataset_version', 'fragments_json', "
                  "'catalog_fragments_json', 'fragments_version')") == 4));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM duckdb_columns() WHERE table_name = 'hyleon_index' "
                  "AND column_name IN ('dataset_version', 'metadata_json', "
                  "'covered_fragments_json', 'uncovered_fragments_json')") == 4));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.columns WHERE "
                  "table_name = 'hyleon_table' AND column_name IN ('statistics_retention', "
                  "'purge_started_at', 'dataset_version', 'fragments_json', "
                  "'catalog_fragments_json', 'fragments_version') "
                  "AND is_nullable = 'NO'") == 6));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.columns WHERE "
                  "table_name = 'hyleon_table' AND column_name IN ('fragments_json', "
                  "'catalog_fragments_json', 'fragments_version') "
                  "AND column_default IS NOT NULL") == 3));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.columns WHERE "
                  "table_name = 'hyleon_catalog' AND column_name = 'purge_started_at' "
                  "AND is_nullable = 'NO'") == 1));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.columns WHERE "
                  "table_name = 'hyleon_schema' AND column_name = 'purge_started_at' "
                  "AND is_nullable = 'NO'") == 1));
}

void VerifyVersionSixLayoutMigrated(StaleSchemaRegistry& stale) {
  REQUIRE(OpenSchemaRegistry(stale, [&] { stale.WriteVersionSixLayout(); }).empty());
  const auto migrated = ReadRegistryState(stale.path);
  REQUIRE((migrated.hyleon_tables == 20));
  REQUIRE((migrated.hyleon_sequences == 8));
  REQUIRE((migrated.schema_version == 11));
  {
    duckdb::DuckDB database(stale.path.string());
    duckdb::Connection connection(database);
    REQUIRE((Scalar(connection,
                    "SELECT count(*) FROM duckdb_columns() WHERE table_name = 'hyleon_table' "
                    "AND column_name IN ('dataset_version', 'fragments_json', "
                    "'catalog_fragments_json', 'fragments_version')") == 4));
    REQUIRE((Scalar(connection,
                    "SELECT count(*) FROM duckdb_columns() WHERE table_name = 'hyleon_index' "
                    "AND column_name IN ('dataset_version', 'metadata_json', "
                    "'covered_fragments_json', 'uncovered_fragments_json')") == 4));
    REQUIRE((Scalar(connection,
                    "SELECT count(*) FROM information_schema.columns WHERE "
                    "table_name IN ('hyleon_table', 'hyleon_index') AND column_name IN ("
                    "'dataset_version', 'fragments_json', 'catalog_fragments_json', "
                    "'fragments_version', 'metadata_json', "
                    "'covered_fragments_json', 'uncovered_fragments_json') "
                    "AND is_nullable = 'NO'") == 8));
  }
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = stale.path.string();
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  store->Initialize();
  CatalogInfo catalog;
  REQUIRE(store->GetCatalogById(1, catalog));
  REQUIRE((catalog.name == "legacy"));
  TableInfo table;
  REQUIRE(store->GetTableById(1, table));
  REQUIRE((table.name == "events"));
  REQUIRE((table.dataset_version == 0));
  REQUIRE(table.fragments_json.empty());
  IndexInfo index;
  REQUIRE(store->GetIndex("legacy_by_id", index));
  REQUIRE((index.id == 1));
  REQUIRE((index.dataset_version == 0));
  REQUIRE(index.metadata_json.empty());
  REQUIRE(index.covered_fragments_json.empty());
  REQUIRE(index.uncovered_fragments_json.empty());
  REQUIRE((store->UpdateTableFragments(table.id, 9, R"([{"fragment_id":1}])", table.version) ==
           WriteResult::Changed));
  REQUIRE((store->UpdateIndexMetadata(index.id, 3, 128, "{}", 9, R"({"segments":[]})", "[1]", "[]",
                                      index.version) == WriteResult::Changed));
}

void VerifyVersionEightLayoutMigrated(StaleSchemaRegistry& stale) {
  REQUIRE(OpenSchemaRegistry(stale, [&] { stale.WriteVersionEightLayout(); }).empty());
  const auto migrated = ReadRegistryState(stale.path);
  REQUIRE((migrated.hyleon_tables == 20));
  REQUIRE((migrated.hyleon_sequences == 8));
  REQUIRE((migrated.schema_version == 11));
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = stale.path.string();
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  store->Initialize();
  CatalogInfo catalog;
  REQUIRE(store->GetCatalog("legacy", catalog));
  SchemaInfo schema;
  REQUIRE(store->GetSchema(catalog.id, "public", schema));
  TableInfo table;
  REQUIRE(store->GetTable(schema.id, "events", table));
  IndexInfo index;
  REQUIRE(store->GetIndexById(1, index));
  REQUIRE((index.name == "legacy_by_id"));
  IndexInfo historical;
  REQUIRE(store->GetIndexAtSnapshot("legacy_by_id", 0, historical));
  REQUIRE((store->ListIndexes(table.id).size() == 1));
}

void VerifyVersionTenLayoutMigrated(StaleSchemaRegistry& stale) {
  REQUIRE(OpenSchemaRegistry(stale, [&] { stale.WriteVersionTenLayout(); }).empty());
  const auto migrated = ReadRegistryState(stale.path);
  REQUIRE((migrated.hyleon_tables == 20));
  REQUIRE((migrated.hyleon_sequences == 8));
  REQUIRE((migrated.schema_version == 11));
  {
    duckdb::DuckDB database(stale.path.string());
    duckdb::Connection connection(database);
    REQUIRE((Scalar(connection,
                    "SELECT count(*) FROM information_schema.columns WHERE "
                    "table_name IN ('hyleon_catalog', 'hyleon_schema', 'hyleon_table') "
                    "AND column_name = 'owner_id'") == 3));
    REQUIRE((Scalar(connection,
                    "SELECT count(*) FROM information_schema.tables WHERE table_name IN "
                    "('hyleon_role', 'hyleon_role_member', 'hyleon_privilege')") == 3));
  }
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = stale.path.string();
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  store->Initialize();
  CatalogInfo catalog;
  REQUIRE(store->GetCatalog("legacy10", catalog));
  REQUIRE((catalog.owner_id == 0));
  SchemaInfo schema;
  REQUIRE(store->GetSchema(catalog.id, "public", schema));
  REQUIRE((schema.owner_id == 0));
  TableInfo table;
  REQUIRE(store->GetTable(schema.id, "events", table));
  REQUIRE((table.owner_id == 0));
  RoleInfo role;
  role.name = "legacy_owner";
  role.superuser = true;
  role.can_login = true;
  REQUIRE((store->CreateRole(role) == WriteResult::Changed));
  REQUIRE((store->ClaimUnownedObjects(role.id) == 3));
  CatalogInfo owned_catalog;
  REQUIRE(store->GetCatalog("legacy10", owned_catalog));
  REQUIRE((owned_catalog.owner_id == role.id));
  SchemaInfo owned_schema;
  REQUIRE(store->GetSchema(owned_catalog.id, "public", owned_schema));
  REQUIRE((owned_schema.owner_id == role.id));
  TableInfo owned_table;
  REQUIRE(store->GetTable(owned_schema.id, "events", owned_table));
  REQUIRE((owned_table.owner_id == role.id));
}

void VerifyMissingVersionColumnAdopted(StaleSchemaRegistry& stale) {
  REQUIRE(OpenSchemaRegistry(stale, [&] { stale.WriteWithoutVersion(); }).empty());
  const auto adopted = ReadRegistryState(stale.path);
  REQUIRE((adopted.hyleon_tables == 20));
  REQUIRE((adopted.hyleon_sequences == 8));
  REQUIRE((adopted.schema_version == 11));
}

void VerifyMissingVersionTableRefused(StaleSchemaRegistry& stale) {
  const std::string orphaned = OpenSchemaRegistry(stale, [&] { stale.WriteWithoutVersionTable(); });
  REQUIRE(!orphaned.empty());
  REQUIRE((orphaned.find("hyleon_metadata_version") != std::string::npos));
  const auto orphaned_registry = ReadRegistryState(stale.path);
  REQUIRE((orphaned_registry.hyleon_tables == 1));
  REQUIRE((orphaned_registry.hyleon_sequences == 0));
  REQUIRE(!orphaned_registry.version_table_present);
}

void VerifyFreshRegistryMigrated(StaleSchemaRegistry& stale) {
  REQUIRE(OpenSchemaRegistry(stale, [&] { stale.WriteFresh(); }).empty());
  const auto fresh = ReadRegistryState(stale.path);
  REQUIRE((fresh.hyleon_tables == 20));
  REQUIRE((fresh.hyleon_sequences == 8));
  REQUIRE((fresh.schema_version == 11));
}

void VerifyLegacyVersionNineMigrated(StaleSchemaRegistry& stale) {
  REQUIRE(OpenSchemaRegistry(stale, [&] { stale.WriteLegacyVersionNineLayout(); }).empty());
  const auto migrated = ReadRegistryState(stale.path);
  REQUIRE((migrated.hyleon_tables == 20));
  REQUIRE((migrated.hyleon_sequences == 8));
  REQUIRE((migrated.schema_version == 11));
  {
    duckdb::DuckDB database(stale.path.string());
    duckdb::Connection connection(database);
    REQUIRE((Scalar(connection,
                    "SELECT count(*) FROM duckdb_tables() "
                    "WHERE substr(table_name, 1, 6) = 'alloy_' "
                    "AND database_name = current_database() "
                    "AND schema_name = current_schema()") == 0));
    REQUIRE((Scalar(connection,
                    "SELECT count(*) FROM duckdb_sequences() "
                    "WHERE substr(sequence_name, 1, 6) = 'alloy_' "
                    "AND database_name = current_database() "
                    "AND schema_name = current_schema()") == 0));
  }
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = stale.path.string();
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  store->Initialize();
  CatalogInfo legacy;
  REQUIRE(store->GetCatalog("legacy", legacy));
  SchemaInfo schema;
  REQUIRE(store->GetSchema(legacy.id, "public", schema));
  TableInfo table;
  REQUIRE(store->GetTable(schema.id, "events", table));
  REQUIRE((table.location == "/data/legacy/events"));
  CatalogInfo next;
  REQUIRE((store->CreateCatalog("after_migration", "/data/after", CatalogStorage::Local,
                                CatalogOwnership::Managed, "", next) == WriteResult::Changed));
  REQUIRE((next.id > legacy.id));
}

void VerifyAcceptedSchemaVersions(StaleSchemaRegistry& stale) {
  VerifySchemaVersionFourMigrated(stale);
  VerifyVersionFiveLayoutMigrated(stale);
  VerifyVersionSixLayoutMigrated(stale);
  VerifyVersionEightLayoutMigrated(stale);
  VerifyLegacyVersionNineMigrated(stale);
  VerifyVersionTenLayoutMigrated(stale);
  VerifyMissingVersionColumnAdopted(stale);
  VerifyMissingVersionTableRefused(stale);
  VerifyFreshRegistryMigrated(stale);
}

void RunSchemaVersionCheck() {
  StaleSchemaRegistry stale;
  VerifyRejectedSchemaVersions(stale);
  VerifyAcceptedSchemaVersions(stale);
  RemoveScratchDatabase(stale.path);
}

void WriteSecondSchema(const std::filesystem::path& path) {
  duckdb::DuckDB database(path.string());
  duckdb::Connection connection(database);
  connection.Query("CREATE SCHEMA registry_b");
  connection.Query(
      "CREATE TABLE registry_b.hyleon_metadata_version (id BIGINT, schema_version BIGINT, "
      "updated_at VARCHAR)");
  connection.Query(
      "INSERT INTO registry_b.hyleon_metadata_version VALUES (1, 5, '2020-01-01T00:00:00Z')");
  connection.Query("CREATE TABLE registry_b.hyleon_catalog (id BIGINT)");
}

void VerifySecondSchemaIsNotTheRegistry(const std::filesystem::path& path) {
  WriteSecondSchema(path);
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = path.string();
  std::string failure;
  try {
    auto store = ::hyleon::metadata::CreateMetadataStore(config);
    store->Initialize();
  } catch (const ::hyleon::metadata::MetadataError& error) {
    failure = error.what();
  }
  INFO(failure);
  REQUIRE(failure.empty());
  const auto state = ReadRegistryState(path);
  REQUIRE(state.version_table_present);
  REQUIRE((state.schema_version == 11));
  REQUIRE((state.hyleon_tables == 20));
  REQUIRE((state.hyleon_sequences == 8));
  duckdb::DuckDB database(path.string());
  duckdb::Connection connection(database);
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM duckdb_tables() WHERE schema_name = 'registry_b' "
                  "AND substr(table_name, 1, 7) = 'hyleon_'") == 2));
}

void VerifySecondCatalogIsNotTheRegistry(const std::filesystem::path& registry,
                                         const std::filesystem::path& attached) {
  duckdb::DuckDB database(registry.string());
  duckdb::Connection connection(database);
  connection.Query("ATTACH '" + attached.string() + "' AS registry_b");
  connection.Query(
      "CREATE TABLE registry_b.main.hyleon_metadata_version (id BIGINT, schema_version BIGINT, "
      "updated_at VARCHAR)");
  connection.Query("CREATE TABLE registry_b.main.hyleon_catalog (id BIGINT)");
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM duckdb_tables() WHERE database_name = 'registry_b' "
                  "AND substr(table_name, 1, 7) = 'hyleon_'") == 2));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.tables "
                  "WHERE table_name = 'hyleon_metadata_version'") == 1));
  const auto state = ::hyleon::metadata::ReadMetadataRegistryState(
      [&connection](const char* statement) { return Scalar(connection, statement); },
      [] { return ::hyleon::metadata::kNoMetadataSchemaVersion; });
  REQUIRE(!state.version_table_present);
  REQUIRE((state.hyleon_table_count == 0));
  REQUIRE_NOTHROW(::hyleon::metadata::CheckMetadataRegistryVersion(state));
}

void RunRegistryProbeScope() {
  const auto schema_registry = ScratchPath("hyleon_metadata_schema_scope_test.duckdb");
  const auto catalog_registry = ScratchPath("hyleon_metadata_catalog_scope_test.duckdb");
  const auto attached = ScratchPath("hyleon_metadata_attached_scope_test.duckdb");
  const std::array<std::filesystem::path, 3> paths = {schema_registry, catalog_registry, attached};
  for (const auto& path : paths) {
    RemoveScratchDatabase(path);
  }
  VerifySecondSchemaIsNotTheRegistry(schema_registry);
  VerifySecondCatalogIsNotTheRegistry(catalog_registry, attached);
  for (const auto& path : paths) {
    RemoveScratchDatabase(path);
  }
}

void RunLockedRegistryRefused() {
#if defined(__linux__)
  const auto path = ScratchPath("hyleon_metadata_locked_test.duckdb");
  HeldRegistry const holder(path);
  INFO(holder.Failure());
  REQUIRE(holder.Ready());
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = path.string();
  bool refused = false;
  std::string message;
  try {
    auto store = ::hyleon::metadata::CreateMetadataStore(config);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    message = error.what();
    refused = true;
  }
  REQUIRE(refused);
  REQUIRE((message.find("postgres") != std::string::npos));
  REQUIRE((message.find("exclusive lock") != std::string::npos));
  RemoveScratchDatabase(path);
#endif
}

void RunMissingDirectoryRefused() {
  const auto directory = ScratchPath("hyleon_metadata_missing_dir");
  std::filesystem::remove_all(directory);
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = (directory / "nested" / "meta.duckdb").string();
  bool refused = false;
  std::string message;
  try {
    auto store = ::hyleon::metadata::CreateMetadataStore(config);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    message = error.what();
    refused = true;
  } catch (const std::exception& error) {
    FAIL("a missing registry directory escaped as " << typeid(error).name() << ": "
                                                    << error.what());
  }
  REQUIRE(refused);
  REQUIRE((message.find("cannot open the DuckDB metadata database") != std::string::npos));
  REQUIRE((message.find("exclusive lock") != std::string::npos));
  std::filesystem::remove_all(directory);
}

void RunRegistryPathRequired() {
  MetadataConfig missing;
  missing.backend = MetadataBackend::Duckdb;
  bool refused_missing = false;
  std::string missing_message;
  try {
    auto store = ::hyleon::metadata::CreateMetadataStore(missing);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    missing_message = error.what();
    refused_missing = true;
  }
  REQUIRE(refused_missing);
  REQUIRE((missing_message.find("absolute path") != std::string::npos));

  MetadataConfig relative;
  relative.backend = MetadataBackend::Duckdb;
  relative.path = "hyleon_metadata.duckdb";
  bool refused_relative = false;
  std::string relative_message;
  try {
    auto store = ::hyleon::metadata::CreateMetadataStore(relative);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    relative_message = error.what();
    refused_relative = true;
  }
  REQUIRE(refused_relative);
  REQUIRE((relative_message.find("not absolute") != std::string::npos));
}

void RunSubtreeRestoreAndPurge(MetadataStore& store) {
  Stamp("subtree restore and purge");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("subtree", "/data/subtree", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s1", table) ==
           WriteResult::Changed));
  StatisticsInfo statistics;
  statistics.table_id = table.id;
  statistics.snapshot_id = "s1";
  statistics.row_count = 5;
  store.UpsertStatistics(statistics);
  IndexInfo created_index;
  const IndexInfo prototype = IndexOn(table.id, "events_by_id", "BTREE");
  REQUIRE((store.CreateIndex(prototype, created_index) == WriteResult::Changed));

  REQUIRE((store.DropCatalog("subtree") == WriteResult::Changed));
  CatalogInfo dropped;
  REQUIRE(store.GetDeletedCatalog("subtree", dropped));
  REQUIRE(dropped.deleted);
  REQUIRE(dropped.purge_started_at.empty());
  SchemaInfo dropped_schema;
  REQUIRE(store.GetDeletedSchema(catalog.id, "public", dropped_schema));
  REQUIRE((dropped_schema.id == schema.id));
  TableInfo tombstone;
  REQUIRE(store.GetDeletedTable(schema.id, "events", tombstone));
  REQUIRE((tombstone.id == table.id));
  REQUIRE((tombstone.location == "public/events.lance"));
  REQUIRE(store.ListIndexes(table.id).empty());
  REQUIRE((store.CreateCatalog("subtree", "/data/subtree", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", dropped) == WriteResult::Duplicate));
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", dropped_schema) ==
           WriteResult::Duplicate));
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s2", tombstone) ==
           WriteResult::Duplicate));

  CatalogInfo restored;
  REQUIRE((store.RestoreCatalog("subtree", std::string("subtree_restored"), restored) ==
           WriteResult::Changed));
  REQUIRE((restored.id == catalog.id));
  REQUIRE((restored.name == "subtree_restored"));
  REQUIRE((store.GetCatalog("subtree", restored) == false));
  CatalogInfo live;
  REQUIRE(store.GetCatalog("subtree_restored", live));
  SchemaInfo restored_schema;
  REQUIRE((store.RestoreSchema(live.id, "public", std::nullopt, restored_schema) ==
           WriteResult::Duplicate));
  REQUIRE(store.GetSchema(live.id, "public", restored_schema));
  REQUIRE((restored_schema.id == schema.id));
  TableInfo restored_table;
  REQUIRE(store.GetTable(schema.id, "events", restored_table));
  REQUIRE((restored_table.id == table.id));
  REQUIRE((store.ListStatistics(table.id).size() == 1));
  IndexInfo restored_index;
  REQUIRE(store.GetIndex("events_by_id", restored_index));
  REQUIRE((restored_index.id == created_index.id));
  REQUIRE((restored_index.table_id == table.id));

  REQUIRE((store.DropCatalog("subtree_restored") == WriteResult::Changed));
  CatalogInfo other;
  REQUIRE((store.CreateCatalog("other", "/data/other", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", other) == WriteResult::Changed));
  REQUIRE((store.RestoreCatalog("subtree_restored", std::string("other"), restored) ==
           WriteResult::Duplicate));
  REQUIRE((store.RestoreCatalog("absent", std::nullopt, restored) == WriteResult::NotFound));
  REQUIRE((store.BeginPurgeCatalog("subtree_restored") == WriteResult::Changed));
  REQUIRE(store.GetDeletedCatalog("subtree_restored", dropped));
  REQUIRE(!dropped.purge_started_at.empty());
  REQUIRE((store.BeginPurgeCatalog("subtree_restored") == WriteResult::Unchanged));
  REQUIRE((store.PurgeCatalog("subtree_restored") == WriteResult::Changed));
  REQUIRE((store.GetDeletedCatalog("subtree_restored", dropped) == false));
  REQUIRE(store.ListStatistics(table.id).empty());
  REQUIRE((store.GetIndexById(created_index.id, restored_index) == false));
  REQUIRE((store.GetDeletedSchema(catalog.id, "public", dropped_schema) == false));
  REQUIRE((store.GetDeletedTable(schema.id, "events", tombstone) == false));
  REQUIRE((store.PurgeCatalog("subtree_restored") == WriteResult::NotFound));
  REQUIRE((store.DropCatalog("other") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("other") == WriteResult::Changed));
}

void RunSchemaRestoreAndPurge(MetadataStore& store) {
  Stamp("schema restore and purge");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("schema_purge", "/data/schema_purge", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "s1", "s1", schema) == WriteResult::Changed));
  TableInfo first;
  REQUIRE((store.CreateTable(schema.id, "first", "s1/first.lance", "v1", first) ==
           WriteResult::Changed));
  TableInfo second;
  REQUIRE((store.CreateTable(schema.id, "second", "s1/second.lance", "v1", second) ==
           WriteResult::Changed));
  StatisticsInfo statistics;
  statistics.table_id = first.id;
  statistics.snapshot_id = "v1";
  statistics.row_count = 3;
  store.UpsertStatistics(statistics);
  IndexInfo created_index;
  const IndexInfo prototype = IndexOn(first.id, "first_by_id", "BTREE");
  REQUIRE((store.CreateIndex(prototype, created_index) == WriteResult::Changed));

  REQUIRE((store.DropTable(schema.id, "second") == WriteResult::Changed));
  REQUIRE((store.DropSchema(catalog.id, "s1") == WriteResult::Changed));
  SchemaInfo dropped;
  REQUIRE(store.GetDeletedSchema(catalog.id, "s1", dropped));
  REQUIRE((dropped.id == schema.id));
  REQUIRE((store.CreateSchema(catalog.id, "s1", "s1", dropped) == WriteResult::Duplicate));
  TableInfo taken;
  REQUIRE((store.CreateTable(schema.id, "first", "s1/first.lance", "v2", taken) ==
           WriteResult::Duplicate));

  SchemaInfo renamed;
  REQUIRE(
      (store.RestoreSchema(catalog.id, "s1", std::string("s2"), renamed) == WriteResult::Changed));
  REQUIRE((renamed.id == schema.id));
  REQUIRE((renamed.name == "s2"));
  REQUIRE((store.GetSchema(catalog.id, "s1", renamed) == false));
  TableInfo restored_first;
  REQUIRE(store.GetTable(schema.id, "first", restored_first));
  REQUIRE((restored_first.id == first.id));
  TableInfo restored_second;
  REQUIRE(store.GetTable(schema.id, "second", restored_second));
  REQUIRE((restored_second.id == second.id));
  REQUIRE((store.ListStatistics(first.id).size() == 1));
  IndexInfo restored_index;
  REQUIRE(store.GetIndex("first_by_id", restored_index));
  REQUIRE((restored_index.id == created_index.id));

  REQUIRE((store.DropSchema(catalog.id, "s2") == WriteResult::Changed));
  REQUIRE((store.BeginPurgeSchema(catalog.id, "s2") == WriteResult::Changed));
  REQUIRE(store.GetDeletedSchema(catalog.id, "s2", dropped));
  REQUIRE(!dropped.purge_started_at.empty());
  REQUIRE((store.BeginPurgeSchema(catalog.id, "s2") == WriteResult::Unchanged));
  REQUIRE((store.PurgeSchema(catalog.id, "s2") == WriteResult::Changed));
  REQUIRE((store.GetDeletedSchema(catalog.id, "s2", dropped) == false));
  REQUIRE(store.ListStatistics(first.id).empty());
  REQUIRE((store.GetIndexById(created_index.id, restored_index) == false));
  REQUIRE((store.GetDeletedTable(schema.id, "first", restored_first) == false));
  REQUIRE((store.GetDeletedTable(schema.id, "second", restored_second) == false));
  REQUIRE((store.PurgeSchema(catalog.id, "s2") == WriteResult::NotFound));
  REQUIRE((store.DropCatalog("schema_purge") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("schema_purge") == WriteResult::Changed));
}

void VerifyIndexFollowsTableLifecycle(MetadataStore& store, const SchemaInfo& schema,
                                      const TableInfo& first) {
  const auto before_create = store.CurrentCommitTsn();
  IndexInfo created;
  REQUIRE((store.CreateIndex(IndexOn(first.id, "idx_created", "BTREE"), created) ==
           WriteResult::Changed));
  const auto after_create = store.CurrentCommitTsn();
  REQUIRE((after_create > before_create));
  IndexInfo historical;
  REQUIRE(!store.GetIndexAtSnapshot("idx_created", before_create, historical));
  REQUIRE(store.GetIndexAtSnapshot("idx_created", after_create, historical));
  REQUIRE(store.ListIndexesAtSnapshot(first.id, before_create).empty());
  REQUIRE((store.ListIndexesAtSnapshot(first.id, after_create).size() == 1));
  REQUIRE((store.DropTable(schema.id, "first") == WriteResult::Changed));
  const auto after_drop = store.CurrentCommitTsn();
  REQUIRE(store.GetIndexAtSnapshot("idx_created", after_create, historical));
  REQUIRE(!store.GetIndexAtSnapshot("idx_created", after_drop, historical));
  REQUIRE((store.ListIndexesAtSnapshot(first.id, after_create).size() == 1));
  REQUIRE(store.ListIndexesAtSnapshot(first.id, after_drop).empty());
  IndexInfo absent;
  REQUIRE((store.GetIndex("idx_created", absent) == false));
  IndexInfo tombstone;
  REQUIRE(store.GetIndexById(created.id, tombstone));
  REQUIRE(tombstone.deleted);
  REQUIRE((store.ListIndexesForTable(first.id, false).empty()));
  REQUIRE((store.ListIndexesForTable(first.id, true).size() == 1));
  REQUIRE((store.ListDroppedIndexes(first.id).size() == 1));
  std::size_t tombstoned_named = 0;
  for (const auto& entry : store.ListIndexes(true)) {
    tombstoned_named += entry.name == "idx_created" ? 1 : 0;
  }
  REQUIRE((tombstoned_named == 1));
  TableInfo restored;
  REQUIRE((store.RestoreTable(schema.id, "first", std::nullopt, restored) ==
           TableUpdateResult::Updated));
  const auto after_restore = store.CurrentCommitTsn();
  REQUIRE(store.GetIndexAtSnapshot("idx_created", after_restore, historical));
  REQUIRE(!store.GetIndexAtSnapshot("idx_created", after_drop, historical));
  REQUIRE(store.GetIndex("idx_created", tombstone));
  REQUIRE((tombstone.deleted == false));
  REQUIRE(store.ListDroppedIndexes(first.id).empty());

  REQUIRE((store.DropTable(schema.id, "first") == WriteResult::Changed));
  REQUIRE((store.PurgeTable(schema.id, "first") == WriteResult::Changed));
  REQUIRE(store.GetIndexAtSnapshot("idx_created", after_restore, historical));
  REQUIRE(store.ListIndexes(first.id).empty());
  REQUIRE((store.ListIndexesForTable(first.id, true).empty()));
  REQUIRE((store.GetIndexById(created.id, tombstone) == false));
}

void VerifyIndexFollowsSchemaAndCatalogLifecycle(MetadataStore& store, const CatalogInfo& catalog,
                                                 const SchemaInfo& schema, const TableInfo& table) {
  const auto before_create = store.CurrentCommitTsn();
  IndexInfo created;
  REQUIRE((store.CreateIndex(IndexOn(table.id, "idx_lifecycle", "BTREE"), created) ==
           WriteResult::Changed));
  const auto after_create = store.CurrentCommitTsn();
  IndexInfo historical;
  REQUIRE(store.GetIndexAtSnapshot("idx_lifecycle", after_create, historical));
  REQUIRE(!store.GetIndexAtSnapshot("idx_lifecycle", before_create, historical));
  REQUIRE((store.DropSchema(catalog.id, schema.name) == WriteResult::Changed));
  const auto after_schema_drop = store.CurrentCommitTsn();
  REQUIRE(store.GetIndexAtSnapshot("idx_lifecycle", after_create, historical));
  REQUIRE(!store.GetIndexAtSnapshot("idx_lifecycle", after_schema_drop, historical));
  SchemaInfo restored_schema;
  REQUIRE((store.RestoreSchema(catalog.id, schema.name, std::nullopt, restored_schema) ==
           WriteResult::Changed));
  const auto after_schema_restore = store.CurrentCommitTsn();
  REQUIRE(store.GetIndexAtSnapshot("idx_lifecycle", after_schema_restore, historical));
  REQUIRE((store.ListIndexesAtSnapshot(table.id, after_schema_restore).size() == 1));
  REQUIRE((store.DropCatalog(catalog.name) == WriteResult::Changed));
  const auto after_catalog_drop = store.CurrentCommitTsn();
  REQUIRE(store.GetIndexAtSnapshot("idx_lifecycle", after_schema_restore, historical));
  REQUIRE(!store.GetIndexAtSnapshot("idx_lifecycle", after_catalog_drop, historical));
  CatalogInfo restored_catalog;
  REQUIRE(
      (store.RestoreCatalog(catalog.name, std::nullopt, restored_catalog) == WriteResult::Changed));
  const auto after_catalog_restore = store.CurrentCommitTsn();
  REQUIRE(store.GetIndexAtSnapshot("idx_lifecycle", after_catalog_restore, historical));
  REQUIRE((store.ListIndexesAtSnapshot(table.id, after_catalog_restore).size() == 1));
}

void RunIndexRegistry(MetadataStore& store) {
  Stamp("index registry");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("index_registry", "/data/index_registry", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo first;
  REQUIRE((store.CreateTable(schema.id, "first", "public/first.lance", "s1", first) ==
           WriteResult::Changed));
  TableInfo second;
  REQUIRE((store.CreateTable(schema.id, "second", "public/second.lance", "s1", second) ==
           WriteResult::Changed));

  IndexInfo created;
  IndexInfo prototype = IndexOn(first.id, "idx_created", "BTREE");
  prototype.params_json = R"({"n":1})";
  prototype.details_json = R"({"m":2})";
  REQUIRE((store.CreateIndex(prototype, created) == WriteResult::Changed));
  REQUIRE((created.id > 0));
  REQUIRE((created.table_id == first.id));
  REQUIRE((created.index_type == "BTREE"));
  REQUIRE((created.rows_indexed == 0));
  REQUIRE((created.size_bytes == 0));
  REQUIRE((created.deleted == false));
  REQUIRE((created.version == 1));
  REQUIRE(!created.created_at.empty());
  IndexInfo ignored;
  REQUIRE((store.CreateIndex(IndexOn(first.id, "idx_created", "BTREE"), ignored) ==
           WriteResult::Duplicate));
  REQUIRE((store.CreateIndex(IndexOn(second.id, "idx_created", "BTREE"), ignored) ==
           WriteResult::Duplicate));

  IndexInfo found;
  REQUIRE(store.GetIndex("idx_created", found));
  REQUIRE((found.id == created.id));
  REQUIRE((found.name == "idx_created"));
  REQUIRE((store.GetIndex("absent_index", found) == false));
  REQUIRE((found.id == 0));
  REQUIRE((found.name.empty()));
  REQUIRE((store.GetIndexById(int64_t{-1}, found) == false));
  REQUIRE((found.id == 0));
  REQUIRE((store.ListIndexes(first.id).size() == 1));
  REQUIRE((store.ListIndexes(second.id).empty()));
  REQUIRE((store.ListIndexesForTable(first.id, true).size() == 1));
  REQUIRE((store.ListIndexesForTable(first.id, false).size() == 1));
  REQUIRE(store.ListDroppedIndexes(first.id).empty());
  std::size_t live_named = 0;
  for (const auto& entry : store.ListIndexes()) {
    live_named += entry.name == "idx_created" ? 1 : 0;
  }
  REQUIRE((live_named == 1));
  std::size_t all_named = 0;
  for (const auto& entry : store.ListIndexes(true)) {
    all_named += entry.name == "idx_created" ? 1 : 0;
  }
  REQUIRE((all_named == 1));

  const auto before_update = store.CurrentCommitTsn();
  REQUIRE((store.UpdateIndex(created.id, 42, 1024, R"({"m":3})", created.version) ==
           WriteResult::Changed));
  const auto after_update = store.CurrentCommitTsn();
  REQUIRE((after_update > before_update));
  IndexInfo snapshot_index;
  REQUIRE(store.GetIndexAtSnapshot("idx_created", before_update, snapshot_index));
  REQUIRE((snapshot_index.rows_indexed == 0));
  REQUIRE(store.GetIndexAtSnapshot("idx_created", after_update, snapshot_index));
  REQUIRE((snapshot_index.rows_indexed == 42));
  REQUIRE((store.UpdateIndex(created.id, 1, 1, "{}", created.version) == WriteResult::Unchanged));
  REQUIRE(store.GetIndexById(created.id, found));
  REQUIRE((found.rows_indexed == 42));
  REQUIRE((found.size_bytes == 1024));
  REQUIRE((found.details_json == R"({"m":3})"));
  REQUIRE((found.version == created.version + 1));
  REQUIRE((store.UpdateIndex(created.id, 1, 1, "{}", found.version) == WriteResult::Changed));

  const int64_t live_version = found.version + 1;
  const auto before_drop = store.CurrentCommitTsn();
  REQUIRE((store.DropIndex(created.id, live_version - 1) == WriteResult::Unchanged));
  REQUIRE((store.DropIndex(created.id, live_version) == WriteResult::Changed));
  const auto after_drop = store.CurrentCommitTsn();
  REQUIRE(store.GetIndexAtSnapshot("idx_created", before_drop, snapshot_index));
  REQUIRE(!store.GetIndexAtSnapshot("idx_created", after_drop, snapshot_index));
  REQUIRE((store.GetIndexById(created.id, found) == false));
  REQUIRE((store.DropIndex(created.id, live_version) == WriteResult::NotFound));

  VerifyIndexFollowsTableLifecycle(store, schema, first);
  VerifyIndexFollowsSchemaAndCatalogLifecycle(store, catalog, schema, second);
  REQUIRE((store.DropCatalog("index_registry") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("index_registry") == WriteResult::Changed));
}

void RunPartitionWrites(MetadataStore& store) {
  Stamp("partition writes");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("partition_writes", "/data/partition_writes", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s1", table) ==
           WriteResult::Changed));

  PartitionSpecInfo spec;
  spec.table_id = table.id;
  spec.partition_column = "event_id";
  spec.partition_method = "RANGE";
  spec.spec_json = "{}";
  REQUIRE((store.CreatePartitionSpec(spec) == WriteResult::Changed));
  REQUIRE((store.CreatePartitionSpec(spec) == WriteResult::Duplicate));
  PartitionSpecInfo stored_spec;
  REQUIRE(store.GetPartitionSpec(table.id, stored_spec));
  REQUIRE((stored_spec.table_id == table.id));
  REQUIRE((stored_spec.partition_column == "event_id"));
  REQUIRE((stored_spec.partition_method == "RANGE"));

  PartitionInfo first;
  first.table_id = table.id;
  first.partition_name = "p0";
  first.lower_bound = 0;
  first.upper_bound = 100;
  first.location = "public/events/__partitions/p0";
  REQUIRE((store.AddPartition(first) == WriteResult::Changed));
  REQUIRE_THROWS_AS(store.AddPartition(first), ::hyleon::metadata::MetadataError);

  PartitionInfo overlapping = first;
  overlapping.partition_name = "p1";
  overlapping.lower_bound = 50;
  overlapping.upper_bound = 150;
  REQUIRE_THROWS_AS(store.AddPartition(overlapping), ::hyleon::metadata::MetadataError);

  PartitionInfo second;
  second.table_id = table.id;
  second.partition_name = "p1";
  second.lower_bound = 100;
  second.upper_bound = 200;
  second.location = "public/events/__partitions/p1";
  REQUIRE((store.AddPartition(second) == WriteResult::Changed));

  const auto listed = store.ListPartitions(table.id);
  REQUIRE((listed.size() == 2));
  REQUIRE((listed[0].partition_name == "p0"));
  REQUIRE((listed[1].partition_name == "p1"));

  REQUIRE((store.UpdatePartitionVersion(table.id, "p0", 1, 10, 2, 0) == WriteResult::Changed));
  REQUIRE((store.UpdatePartitionVersion(table.id, "p0", 2, 20, 3, 0) == WriteResult::Unchanged));
  PartitionInfo stored;
  REQUIRE(store.GetPartition(table.id, "p0", stored));
  REQUIRE((stored.dataset_version == 1));
  REQUIRE((stored.row_count == 10));
  REQUIRE((stored.fragment_count == 2));

  REQUIRE((store.DropCatalog("partition_writes") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("partition_writes") == WriteResult::Changed));
}

void RunTableFragments(MetadataStore& store) {
  Stamp("table fragments");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("table_fragments", "/data/table_fragments", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo created;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s1", created) ==
           WriteResult::Changed));
  REQUIRE((created.dataset_version == 0));
  REQUIRE(created.fragments_json.empty());

  const std::string fragments = R"([{"bytes":128,"fragment_id":1,"num_rows":4}])";
  REQUIRE((store.UpdateTableFragments(created.id, 5, fragments, created.version) ==
           WriteResult::Changed));
  REQUIRE(
      (store.UpdateTableFragments(created.id, 6, "[]", created.version) == WriteResult::Unchanged));

  TableInfo found;
  REQUIRE(store.GetTableById(created.id, found));
  REQUIRE((found.dataset_version == 5));
  REQUIRE((found.fragments_json == fragments));
  REQUIRE((found.snapshot_id == "s1"));
  REQUIRE((found.version == created.version + 1));
  REQUIRE(store.GetTable(schema.id, "events", found));
  REQUIRE((found.dataset_version == 5));
  REQUIRE((found.fragments_json == fragments));
  const auto listed = store.ListTables(schema.id);
  REQUIRE((listed.size() == 1));
  REQUIRE((listed.front().dataset_version == 5));
  REQUIRE((listed.front().fragments_json == fragments));

  const int64_t version = found.version;
  REQUIRE((store.UpdateTableFragments(created.id, 7, "[]", version - 1) == WriteResult::Unchanged));
  REQUIRE((store.UpdateTableFragments(int64_t{-1}, 7, "[]", version) == WriteResult::NotFound));
  REQUIRE((store.UpdateTableFragments(created.id, 7, "[]", version) == WriteResult::Changed));
  REQUIRE((store.DropTable(schema.id, "events") == WriteResult::Changed));
  REQUIRE((store.UpdateTableFragments(created.id, 8, "[]", version + 1) == WriteResult::NotFound));
  REQUIRE((store.DropCatalog("table_fragments") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("table_fragments") == WriteResult::Changed));
}

void RunIndexMetadataRegistry(MetadataStore& store) {
  Stamp("index metadata");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("index_metadata", "/data/index_metadata", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s1", table) ==
           WriteResult::Changed));

  IndexInfo created;
  REQUIRE((store.CreateIndex(IndexOn(table.id, "events_by_id", "BTREE"), created) ==
           WriteResult::Changed));
  REQUIRE((created.dataset_version == 0));
  REQUIRE(created.metadata_json.empty());
  REQUIRE(created.covered_fragments_json.empty());
  REQUIRE(created.uncovered_fragments_json.empty());

  IndexInfo prototype = IndexOn(table.id, "events_seeded", "BTREE");
  prototype.dataset_version = 4;
  prototype.metadata_json = R"({"segments":[]})";
  prototype.covered_fragments_json = "[1]";
  prototype.uncovered_fragments_json = "[2]";
  IndexInfo seeded;
  REQUIRE((store.CreateIndex(prototype, seeded) == WriteResult::Changed));
  REQUIRE((seeded.dataset_version == 4));
  REQUIRE((seeded.metadata_json == prototype.metadata_json));
  REQUIRE((seeded.covered_fragments_json == prototype.covered_fragments_json));
  REQUIRE((seeded.uncovered_fragments_json == prototype.uncovered_fragments_json));

  const std::string metadata = R"({"segments":[{"uuid":"s1"}]})";
  REQUIRE((store.UpdateIndexMetadata(created.id, 7, 4096, R"({"m":4})", 11, metadata, "[1,2]",
                                     "[3]", created.version) == WriteResult::Changed));
  REQUIRE((store.UpdateIndexMetadata(created.id, 8, 8192, "{}", 12, "{}", "[]", "[]",
                                     created.version) == WriteResult::Unchanged));

  IndexInfo found;
  REQUIRE(store.GetIndex("events_by_id", found));
  REQUIRE((found.id == created.id));
  REQUIRE((found.rows_indexed == 7));
  REQUIRE((found.size_bytes == 4096));
  REQUIRE((found.details_json == R"({"m":4})"));
  REQUIRE((found.dataset_version == 11));
  REQUIRE((found.metadata_json == metadata));
  REQUIRE((found.covered_fragments_json == "[1,2]"));
  REQUIRE((found.uncovered_fragments_json == "[3]"));
  REQUIRE((found.version == created.version + 1));

  REQUIRE(store.GetIndexById(created.id, found));
  REQUIRE((found.metadata_json == metadata));
  const auto listed = store.ListIndexes(table.id);
  REQUIRE((listed.size() == 2));
  bool listed_metadata = false;
  for (const auto& entry : listed) {
    if (entry.name == "events_by_id") {
      REQUIRE((entry.dataset_version == 11));
      REQUIRE((entry.metadata_json == metadata));
      REQUIRE((entry.covered_fragments_json == "[1,2]"));
      REQUIRE((entry.uncovered_fragments_json == "[3]"));
      listed_metadata = true;
    }
  }
  REQUIRE(listed_metadata);
  bool all_metadata = false;
  for (const auto& entry : store.ListIndexes()) {
    if (entry.name == "events_by_id") {
      REQUIRE((entry.dataset_version == 11));
      REQUIRE((entry.metadata_json == metadata));
      REQUIRE((entry.covered_fragments_json == "[1,2]"));
      REQUIRE((entry.uncovered_fragments_json == "[3]"));
      all_metadata = true;
    }
  }
  REQUIRE(all_metadata);
  bool including_metadata = false;
  for (const auto& entry : store.ListIndexes(true)) {
    if (entry.name == "events_by_id") {
      REQUIRE((entry.dataset_version == 11));
      REQUIRE((entry.metadata_json == metadata));
      REQUIRE((entry.covered_fragments_json == "[1,2]"));
      REQUIRE((entry.uncovered_fragments_json == "[3]"));
      including_metadata = true;
    }
  }
  REQUIRE(including_metadata);
  REQUIRE((store.ListIndexesForTable(table.id, false).size() == 2));
  REQUIRE((store.ListIndexesForTable(table.id, true).size() == 2));

  REQUIRE((store.UpdateIndex(created.id, 99, 2048, R"({"m":5})", found.version) ==
           WriteResult::Changed));
  REQUIRE(store.GetIndexById(created.id, found));
  REQUIRE((found.rows_indexed == 99));
  REQUIRE((found.size_bytes == 2048));
  REQUIRE((found.details_json == R"({"m":5})"));
  REQUIRE((found.dataset_version == 11));
  REQUIRE((found.metadata_json == metadata));
  REQUIRE((found.covered_fragments_json == "[1,2]"));
  REQUIRE((found.uncovered_fragments_json == "[3]"));

  REQUIRE((store.UpdateIndexMetadata(int64_t{-1}, 1, 1, "{}", 1, "{}", "[]", "[]", found.version) ==
           WriteResult::NotFound));
  REQUIRE((store.DropIndex(created.id, found.version) == WriteResult::Changed));
  REQUIRE((store.UpdateIndexMetadata(created.id, 1, 1, "{}", 1, "{}", "[]", "[]",
                                     found.version + 1) == WriteResult::NotFound));
  REQUIRE((store.DropCatalog("index_metadata") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("index_metadata") == WriteResult::Changed));
}

void RunReplaceTable(MetadataStore& store) {
  Stamp("replace table");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("replace", "/data/replace", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo live;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s1", live) ==
           WriteResult::Changed));
  StatisticsInfo statistics;
  statistics.table_id = live.id;
  statistics.snapshot_id = "s1";
  statistics.row_count = 9;
  store.UpsertStatistics(statistics);
  IndexInfo index;
  REQUIRE((store.CreateIndex(IndexOn(live.id, "replace_by_id", "BTREE"), index) ==
           WriteResult::Changed));

  TableInfo replaced;
  REQUIRE((store.ReplaceTable(schema.id, "events", "public/events.lance", "s2", replaced) ==
           WriteResult::Changed));
  REQUIRE((replaced.id != live.id));
  REQUIRE((replaced.snapshot_id == "s2"));
  REQUIRE(store.ListStatistics(live.id).empty());
  IndexInfo replaced_index;
  REQUIRE((store.GetIndexById(index.id, replaced_index) == false));
  REQUIRE((store.GetTableById(live.id, replaced) == false));
  REQUIRE(store.GetTable(schema.id, "events", replaced));
  REQUIRE((replaced.snapshot_id == "s2"));

  REQUIRE((store.DropTable(schema.id, "events") == WriteResult::Changed));
  TableInfo duplicate;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s3", duplicate) ==
           WriteResult::Duplicate));
  TableInfo after_drop;
  REQUIRE((store.ReplaceTable(schema.id, "events", "public/events.lance", "s3", after_drop) ==
           WriteResult::Changed));
  REQUIRE((after_drop.snapshot_id == "s3"));
  REQUIRE((store.GetDeletedTable(schema.id, "events", duplicate) == false));

  TableInfo fresh;
  REQUIRE((store.ReplaceTable(schema.id, "fresh", "public/fresh.lance", "", fresh) ==
           WriteResult::Changed));
  REQUIRE(store.GetTable(schema.id, "fresh", fresh));
  REQUIRE((store.DropCatalog("replace") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("replace") == WriteResult::Changed));
}

void RequireRetentionRejected(MetadataStore& store, int64_t table_id, int64_t retention) {
  std::string sqlstate;
  try {
    store.SetStatisticsRetention(table_id, retention, 1);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    sqlstate = error.sqlstate();
  }
  REQUIRE((sqlstate == "22023"));
}

void RunStatisticsRetentionParameter(MetadataStore& store) {
  Stamp("statistics retention parameter");
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("retention_param", "/data/retention_param", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "public/events.lance", "s0", table) ==
           WriteResult::Changed));
  REQUIRE((table.statistics_retention == 0));

  REQUIRE((store.SetStatisticsRetention(table.id, 0, table.version) == TableUpdateResult::Updated));
  TableInfo inherited;
  REQUIRE(store.GetTableById(table.id, inherited));
  REQUIRE((inherited.statistics_retention == 0));
  REQUIRE((inherited.version == table.version + 1));

  REQUIRE(
      (store.SetStatisticsRetention(table.id, 2, inherited.version) == TableUpdateResult::Updated));
  TableInfo updated;
  REQUIRE(store.GetTableById(table.id, updated));
  REQUIRE((updated.statistics_retention == 2));
  REQUIRE((updated.version == inherited.version + 1));
  REQUIRE((store.SetStatisticsRetention(table.id, 2, inherited.version) ==
           TableUpdateResult::VersionConflict));
  RequireRetentionRejected(store, table.id, -1);
  RequireRetentionRejected(store, table.id, 101);

  int64_t version = updated.version;
  for (int index = 0; index < 5; index++) {
    const std::string snapshot_id = "r" + std::to_string(index);
    REQUIRE((store.UpdateTableSnapshot(table.id, snapshot_id, version) == WriteResult::Changed));
    version++;
    StatisticsInfo statistics;
    statistics.table_id = table.id;
    statistics.snapshot_id = snapshot_id;
    statistics.row_count = index;
    store.UpsertStatistics(statistics, updated.statistics_retention);
    REQUIRE((store.ListStatistics(table.id).size() ==
             static_cast<std::size_t>(index + 1 < 2 ? index + 1 : 2)));
  }

  StatisticsInfo rejected;
  rejected.table_id = table.id;
  rejected.snapshot_id = "r9";
  bool rejected_zero = false;
  bool rejected_high = false;
  try {
    store.UpsertStatistics(rejected, 0);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    rejected_zero = error.sqlstate() == "22023";
  }
  try {
    store.UpsertStatistics(rejected, 101);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    rejected_high = error.sqlstate() == "22023";
  }
  REQUIRE(rejected_zero);
  REQUIRE(rejected_high);
  REQUIRE((store.DropCatalog("retention_param") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("retention_param") == WriteResult::Changed));
}

void VerifyDroppedReadsResetTheOutParameter(MetadataStore& store) {
  CatalogInfo catalog;
  catalog.id = 4242;
  catalog.name = "stale";
  REQUIRE((store.GetDeletedCatalog("absent", catalog) == false));
  REQUIRE((catalog.id == 0));
  REQUIRE(catalog.name.empty());

  SchemaInfo schema;
  schema.id = 4242;
  schema.name = "stale";
  REQUIRE((store.GetDeletedSchema(int64_t{-1}, "absent", schema) == false));
  REQUIRE((schema.id == 0));
  REQUIRE(schema.name.empty());

  IndexInfo index;
  index.id = 4242;
  index.name = "stale";
  REQUIRE((store.GetIndex("absent", index) == false));
  REQUIRE((index.id == 0));
  REQUIRE(index.name.empty());
  index.id = 4242;
  index.name = "stale";
  REQUIRE((store.GetIndexById(int64_t{-1}, index) == false));
  REQUIRE((index.id == 0));
  REQUIRE(index.name.empty());
}

void RunTransactionVisibility(MetadataStore& store) {
  Stamp("transaction visibility");
  constexpr int64_t table_id = 900000001;
  const int64_t snapshot_0 = store.CurrentCommitTsn();
  ::hyleon::metadata::TransactionParticipant const first{
      table_id, 1, 2, "/tmp/tx-visible/table", false, "", "base_write"};
  store.PrepareTransaction("transaction-visibility-1", snapshot_0, {first});
  int64_t version = 0;
  REQUIRE(store.VisibleDatasetVersion(table_id, snapshot_0, version));
  REQUIRE((version == 1));
  const int64_t commit_1 = store.CommitPreparedTransaction("transaction-visibility-1", {first});
  REQUIRE((commit_1 > snapshot_0));
  REQUIRE(store.VisibleDatasetVersion(table_id, commit_1, version));
  REQUIRE((version == 2));
  int64_t at_time = -1;
  REQUIRE(store.SnapshotAtTime(std::time(nullptr) + 3600, at_time));
  REQUIRE((at_time >= commit_1));
  ::hyleon::metadata::TransactionParticipant const stale{
      table_id, 1, 1, "/tmp/tx-visible/table", false, "", "base_write"};
  store.PrepareTransaction("transaction-visibility-stale", commit_1, {stale});
  REQUIRE_THROWS_AS(store.CommitPreparedTransaction("transaction-visibility-stale", {stale}),
                    ::hyleon::metadata::MetadataError);
  store.AbortPreparedTransaction("transaction-visibility-stale");
  ::hyleon::metadata::TransactionParticipant const append_a{
      table_id, 2, 2, "/tmp/tx-visible/table", true, "r1", "append_only"};
  store.PrepareTransaction("transaction-visibility-append-a", commit_1, {append_a});
  const int64_t commit_a =
      store.CommitPreparedTransaction("transaction-visibility-append-a", {append_a});
  REQUIRE((commit_a > commit_1));
  ::hyleon::metadata::TransactionParticipant const append_b{
      table_id, 2, 2, "/tmp/tx-visible/table", true, "r2", "append_only"};
  store.PrepareTransaction("transaction-visibility-append-b", commit_1, {append_b});
  const int64_t commit_b =
      store.CommitPreparedTransaction("transaction-visibility-append-b", {append_b});
  REQUIRE((commit_b > commit_a));
  std::vector<std::string> ranges;
  store.VisibleMemWalRanges(table_id, commit_b, ranges);
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r1") != ranges.end()));
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r2") != ranges.end()));
  ::hyleon::metadata::TransactionParticipant const mutating{
      table_id, 2, 2, "/tmp/tx-visible/table", true, "r3", "modify_existing"};
  store.PrepareTransaction("transaction-visibility-mutating", commit_1, {mutating});
  const int64_t mutating_commit =
      store.CommitPreparedTransaction("transaction-visibility-mutating", {mutating});
  REQUIRE((mutating_commit > commit_b));
  ::hyleon::metadata::TransactionParticipant const mutating_peer{
      table_id, 2, 2, "/tmp/tx-visible/table", true, "r4", "modify_existing"};
  store.PrepareTransaction("transaction-visibility-mutating-peer", commit_1, {mutating_peer});
  const int64_t mutating_peer_commit =
      store.CommitPreparedTransaction("transaction-visibility-mutating-peer", {mutating_peer});
  REQUIRE((mutating_peer_commit > mutating_commit));
  store.VisibleMemWalRanges(table_id, mutating_peer_commit, ranges);
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r3") != ranges.end()));
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r4") != ranges.end()));
  ::hyleon::metadata::TransactionParticipant const base{
      table_id, 2, 2, "/tmp/tx-visible/table", false, "", "base_write"};
  store.PrepareTransaction("transaction-visibility-base", commit_1, {base});
  REQUIRE_THROWS_AS(store.CommitPreparedTransaction("transaction-visibility-base", {base}),
                    ::hyleon::metadata::MetadataError);
  store.AbortPreparedTransaction("transaction-visibility-base");

  constexpr int64_t concurrent_table_id = 900000777;
  const int64_t concurrent_snapshot = store.CurrentCommitTsn();
  ::hyleon::metadata::TransactionParticipant const implicit_first{
      concurrent_table_id, 2, 2, "/tmp/tx-visible/concurrent", true, "implicit-r1",
      "modify_existing"};
  ::hyleon::metadata::TransactionParticipant const implicit_second{
      concurrent_table_id, 2, 2, "/tmp/tx-visible/concurrent", true, "implicit-r2",
      "modify_existing"};
  const int64_t implicit_first_commit = store.CommitImplicitTransaction(
      "transaction-visibility-implicit-first", concurrent_snapshot, {implicit_first});
  REQUIRE((implicit_first_commit > concurrent_snapshot));
  const int64_t implicit_second_commit = store.CommitImplicitTransaction(
      "transaction-visibility-implicit-second", concurrent_snapshot, {implicit_second});
  REQUIRE((implicit_second_commit > implicit_first_commit));
  std::vector<std::string> implicit_txids;
  std::vector<std::string> implicit_ranges;
  store.VisibleMemWalTransactions(concurrent_table_id, implicit_second_commit, implicit_txids);
  store.VisibleMemWalRanges(concurrent_table_id, implicit_second_commit, implicit_ranges);
  REQUIRE((std::find(implicit_txids.begin(), implicit_txids.end(),
                     "transaction-visibility-implicit-first") != implicit_txids.end()));
  REQUIRE((std::find(implicit_txids.begin(), implicit_txids.end(),
                     "transaction-visibility-implicit-second") != implicit_txids.end()));
  REQUIRE((std::find(implicit_ranges.begin(), implicit_ranges.end(), "implicit-r1") !=
           implicit_ranges.end()));
  REQUIRE((std::find(implicit_ranges.begin(), implicit_ranges.end(), "implicit-r2") !=
           implicit_ranges.end()));
  ::hyleon::metadata::TransactionParticipant const concurrent_base{
      concurrent_table_id, 2, 3, "/tmp/tx-visible/concurrent", false, "", "base_write"};
  store.PrepareTransaction("transaction-visibility-concurrent-base", implicit_second_commit,
                           {concurrent_base});
  REQUIRE((store.CommitPreparedTransaction("transaction-visibility-concurrent-base",
                                           {concurrent_base}) > implicit_second_commit));
  ::hyleon::metadata::TransactionParticipant const implicit_late{
      concurrent_table_id, 2, 2, "/tmp/tx-visible/concurrent", true, "implicit-r3",
      "modify_existing"};
  REQUIRE_THROWS_AS(store.CommitImplicitTransaction("transaction-visibility-implicit-late",
                                                    concurrent_snapshot, {implicit_late}),
                    ::hyleon::metadata::MetadataError);
  ::hyleon::metadata::TransactionParticipant const explicit_late{
      concurrent_table_id, 2, 2, "/tmp/tx-visible/concurrent", true, "explicit-r3",
      "modify_existing"};
  store.PrepareTransaction("transaction-visibility-explicit-late", concurrent_snapshot,
                           {explicit_late});
  REQUIRE_THROWS_AS(
      store.CommitPreparedTransaction("transaction-visibility-explicit-late", {explicit_late}),
      ::hyleon::metadata::MetadataError);
  store.AbortPreparedTransaction("transaction-visibility-explicit-late");
  std::this_thread::sleep_for(std::chrono::seconds(2));
  REQUIRE((store.GcWatermark(1) >= commit_b));
  REQUIRE((store.GcWatermark(0) == 0));
}

void RunMaintenanceCompactionVisibility(MetadataStore& store) {
  Stamp("maintenance compaction visibility");
  constexpr int64_t table_id = 900000002;
  const std::string path = "/tmp/tx-maint/table";
  store.RecordDatasetBaseline(table_id, 1, path);
  const int64_t snapshot_0 = store.CurrentCommitTsn();
  ::hyleon::metadata::TransactionParticipant const base{table_id, 1,  2,           path,
                                                        false,    "", "base_write"};
  store.PrepareTransaction("tx-maint-base", snapshot_0, {base});
  const int64_t base_commit = store.CommitPreparedTransaction("tx-maint-base", {base});
  ::hyleon::metadata::TransactionParticipant const append_before{
      table_id, 2, 2, path, true, "r-before", "append_only"};
  store.PrepareTransaction("tx-maint-append-before", base_commit, {append_before});
  ::hyleon::metadata::TransactionParticipant const maintenance{
      table_id, 2, 3, path, false, "", "base_write", true, base_commit};
  store.PrepareTransaction("gc-compact:maint-1", base_commit, {maintenance});
  const int64_t maintenance_commit =
      store.CommitPreparedTransaction("gc-compact:maint-1", {maintenance});
  REQUIRE((maintenance_commit > base_commit));
  const int64_t append_commit =
      store.CommitPreparedTransaction("tx-maint-append-before", {append_before});
  REQUIRE((append_commit > maintenance_commit));
  int64_t version = 0;
  REQUIRE(store.VisibleDatasetVersion(table_id, append_commit, version));
  REQUIRE((version == 3));
  std::vector<std::string> ranges;
  store.VisibleMemWalRanges(table_id, append_commit, ranges);
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r-before") != ranges.end()));
  std::vector<::hyleon::metadata::VisibleVersionRow> history;
  store.ListVisibleVersionHistory(table_id, history);
  bool saw_maintenance = false;
  for (const auto& row : history) {
    if (row.commit_tsn == maintenance_commit) {
      saw_maintenance =
          row.base_publication_kind == "maintenance" && row.maintenance_cutoff_tsn == base_commit;
    }
  }
  REQUIRE(saw_maintenance);
  const int64_t snapshot_1 = store.CurrentCommitTsn();
  ::hyleon::metadata::TransactionParticipant const modify{
      table_id, 3, 3, path, true, "r-modify", "modify_existing"};
  store.PrepareTransaction("tx-maint-modify", snapshot_1, {modify});
  REQUIRE((store.CommitPreparedTransaction("tx-maint-modify", {modify}) > append_commit));
  ::hyleon::metadata::TransactionParticipant const maintenance_conflict{
      table_id, 3, 4, path, false, "", "base_write", true, snapshot_1};
  store.PrepareTransaction("gc-compact:maint-conflict", snapshot_1, {maintenance_conflict});
  REQUIRE_THROWS_AS(
      store.CommitPreparedTransaction("gc-compact:maint-conflict", {maintenance_conflict}),
      ::hyleon::metadata::MetadataError);
  store.AbortPreparedTransaction("gc-compact:maint-conflict");
  const int64_t snapshot_2 = store.CurrentCommitTsn();
  ::hyleon::metadata::TransactionParticipant const append_late{
      table_id, 3, 3, path, true, "r-late", "append_only"};
  store.PrepareTransaction("tx-maint-append-late", snapshot_2, {append_late});
  ::hyleon::metadata::TransactionParticipant const logical_base{table_id, 3,  4,           path,
                                                                false,    "", "base_write"};
  store.PrepareTransaction("tx-maint-logical", snapshot_2, {logical_base});
  REQUIRE((store.CommitPreparedTransaction("tx-maint-logical", {logical_base}) > 0));
  REQUIRE_THROWS_AS(store.CommitPreparedTransaction("tx-maint-append-late", {append_late}),
                    ::hyleon::metadata::MetadataError);
  store.AbortPreparedTransaction("tx-maint-append-late");
  store.DeleteVisibilityThrough(table_id, base_commit, true);
  ranges.clear();
  store.VisibleMemWalRanges(table_id, store.CurrentCommitTsn(), ranges);
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r-before") != ranges.end()));
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r-modify") != ranges.end()));
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r-late") == ranges.end()));

  constexpr int64_t concurrent_table = 900000003;
  const std::string concurrent_path = "/tmp/tx-maint/concurrent";
  store.RecordDatasetBaseline(concurrent_table, 1, concurrent_path);
  ::hyleon::metadata::TransactionParticipant const concurrent_base{
      concurrent_table, 1, 2, concurrent_path, false, "", "base_write"};
  store.PrepareTransaction("tx-maint-concurrent-base", snapshot_0, {concurrent_base});
  const int64_t concurrent_base_commit =
      store.CommitPreparedTransaction("tx-maint-concurrent-base", {concurrent_base});
  ::hyleon::metadata::TransactionParticipant const concurrent_append{
      concurrent_table, 2, 2, concurrent_path, true, "r-concurrent", "append_only"};
  store.PrepareTransaction("tx-maint-concurrent-append", concurrent_base_commit,
                           {concurrent_append});
  ::hyleon::metadata::TransactionParticipant const concurrent_maintenance{
      concurrent_table,      2, 3, concurrent_path, false, "", "base_write", true,
      concurrent_base_commit};
  store.PrepareTransaction("gc-compact:maint-concurrent", concurrent_base_commit,
                           {concurrent_maintenance});
  const int64_t concurrent_append_commit =
      store.CommitPreparedTransaction("tx-maint-concurrent-append", {concurrent_append});
  const int64_t concurrent_maintenance_commit =
      store.CommitPreparedTransaction("gc-compact:maint-concurrent", {concurrent_maintenance});
  REQUIRE((concurrent_maintenance_commit > concurrent_append_commit));
  store.DeleteVisibilityThrough(concurrent_table, concurrent_base_commit, true);
  ranges.clear();
  store.VisibleMemWalRanges(concurrent_table, concurrent_maintenance_commit, ranges);
  REQUIRE((std::find(ranges.begin(), ranges.end(), "r-concurrent") != ranges.end()));
  REQUIRE(store.VisibleDatasetVersion(concurrent_table, concurrent_maintenance_commit, version));
  REQUIRE((version == 3));
}

void RunTransactionDdlAndGc(MetadataStore& store) {
  Stamp("transaction pending DDL and GC");
  switch (store.DropCatalog("txn_coord")) {
    case WriteResult::Changed:
    case WriteResult::Unchanged:
    case WriteResult::Duplicate:
    case WriteResult::NotFound:
      break;
  }
  switch (store.PurgeCatalog("txn_coord")) {
    case WriteResult::Changed:
    case WriteResult::Unchanged:
    case WriteResult::Duplicate:
    case WriteResult::NotFound:
      break;
  }
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("txn_coord", "/tmp/txn-coord", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  const int64_t snapshot = store.CurrentCommitTsn();
  store.EnsureTransaction("tx-coord-schema", snapshot);
  const int64_t schema_id = store.AllocateSchemaId();
  REQUIRE((schema_id > 0));
  SchemaInfo schema;
  REQUIRE(!store.GetSchema(catalog.id, "s1", schema));
  ::hyleon::metadata::DdlOperation create_schema;
  create_schema.action = "CREATE_SCHEMA";
  create_schema.schema_id = schema_id;
  create_schema.catalog_id = catalog.id;
  create_schema.name = "s1";
  create_schema.location = "s1";
  create_schema.owner_id = 41;
  const int64_t schema_commit =
      store.CommitPreparedTransaction("tx-coord-schema", {}, {create_schema});
  REQUIRE((schema_commit > 0));
  REQUIRE(store.GetSchema(catalog.id, "s1", schema));
  REQUIRE((schema.id == schema_id));
  REQUIRE((schema.owner_id == 41));
  store.EnsureTransaction("tx-coord-table", snapshot);
  const int64_t table_id = store.AllocateTableId();
  REQUIRE((table_id > 0));
  ::hyleon::metadata::DdlOperation create_table;
  create_table.action = "CREATE_TABLE";
  create_table.table_id = table_id;
  create_table.schema_id = schema.id;
  create_table.name = "t1";
  create_table.location = "t1.lance";
  create_table.path = "/tmp/txn-coord/t1.lance";
  create_table.dataset_version = 7;
  create_table.owner_id = 42;
  TableInfo table;
  REQUIRE(!store.GetTableById(table_id, table));
  REQUIRE((store.CommitPreparedTransaction("tx-coord-table", {}, {create_table}) > schema_commit));
  REQUIRE(store.GetTableById(table_id, table));
  REQUIRE((table.owner_id == 42));
  {
    store.EnsureTransaction("tx-coord-create-abort", snapshot);
    const int64_t orphan_id = store.AllocateTableId();
    ::hyleon::metadata::TransactionParticipant const orphan{
        orphan_id, 4, 4, "/tmp/txn-coord/orphan.lance", false, "", "base_write"};
    store.PrepareTableWrite("tx-coord-create-abort", snapshot, orphan);
    store.AbortPreparedTransaction("tx-coord-create-abort");
    std::vector<::hyleon::metadata::GcTask> orphan_tasks;
    store.ClaimGcTasks("orphan-owner", 100, 60, orphan_tasks);
    bool found_orphan_task = false;
    for (const auto& task : orphan_tasks) {
      if (task.kind == "dataset_path" && task.table_id == orphan_id &&
          task.path == "/tmp/txn-coord/orphan.lance") {
        found_orphan_task = true;
        store.DeleteGcTask(task.task_id, "orphan-owner");
      }
    }
    REQUIRE(found_orphan_task);
    int64_t orphan_version = 0;
    REQUIRE(!store.VisibleDatasetVersion(orphan_id, snapshot, orphan_version));
  }
  {
    TableInfo tombstone;
    REQUIRE((store.CreateTable(schema.id, "tombstone", "/tmp/txn-coord/tombstone.lance", "s1",
                               tombstone) == WriteResult::Changed));
    ::hyleon::metadata::TransactionParticipant const tombstone_write{
        tombstone.id, 1, 2, "/tmp/txn-coord/tombstone.lance", false, "", "base_write"};
    store.EnsureTransaction("tx-coord-tombstone-abort", snapshot);
    store.PrepareTableWrite("tx-coord-tombstone-abort", snapshot, tombstone_write);
    REQUIRE((store.DropTable(schema.id, "tombstone") == WriteResult::Changed));
    store.AbortPreparedTransaction("tx-coord-tombstone-abort");
    std::vector<::hyleon::metadata::GcTask> tombstone_tasks;
    store.ClaimGcTasks("tombstone-owner", 100, 60, tombstone_tasks);
    bool orphan_dataset_task = false;
    for (const auto& task : tombstone_tasks) {
      if (task.kind == "dataset_path" && task.table_id == tombstone.id) {
        orphan_dataset_task = true;
      }
      store.DeleteGcTask(task.task_id, "tombstone-owner");
    }
    REQUIRE_FALSE(orphan_dataset_task);
    int64_t tombstone_version = 0;
    REQUIRE(store.VisibleDatasetVersion(tombstone.id, snapshot, tombstone_version));
    REQUIRE((tombstone_version == 1));
    TableInfo dropped;
    REQUIRE(store.GetDeletedTable(schema.id, "tombstone", dropped));
  }
  int64_t version = 0;
  REQUIRE(store.VisibleDatasetVersion(table_id, snapshot, version));
  REQUIRE((version == 7));
  ::hyleon::metadata::TransactionParticipant const write{table_id, 7, 8, "/tmp/txn-coord/t1.lance",
                                                         false,    ""};
  store.PrepareTableWrite("tx-coord-write", snapshot, write);
  const int64_t write_commit = store.CommitPreparedTransaction("tx-coord-write", {write});
  REQUIRE((write_commit > schema_commit));
  REQUIRE(store.VisibleDatasetVersion(table_id, snapshot, version));
  REQUIRE((version == 7));
  REQUIRE(store.VisibleDatasetVersion(table_id, write_commit, version));
  REQUIRE((version == 8));
  ::hyleon::metadata::TransactionParticipant const reserve_a{
      table_id, 8, 8, "/tmp/txn-coord/t1.lance", false, "", "base_write"};
  ::hyleon::metadata::TransactionParticipant const reserve_b{
      table_id, 8, 8, "/tmp/txn-coord/t1.lance", false, "", "base_write"};
  store.PrepareTableWrite("tx-coord-reserve-a", write_commit, reserve_a);
  REQUIRE_THROWS_AS(store.PrepareTableWrite("tx-coord-reserve-b", write_commit, reserve_b),
                    ::hyleon::metadata::MetadataError);
  store.AbortPreparedTransaction("tx-coord-reserve-a");
  store.PrepareTableWrite("tx-coord-reserve-b", write_commit, reserve_b);
  store.AbortPreparedTransaction("tx-coord-reserve-b");
  {
    ::hyleon::metadata::TransactionParticipant const promote{
        table_id, 8, 8, "/tmp/txn-coord/t1.lance", false, "", "append_only"};
    ::hyleon::metadata::TransactionParticipant const reserve_c{
        table_id, 8, 8, "/tmp/txn-coord/t1.lance", false, "", "base_write"};
    store.PrepareTableWrite("tx-coord-promote", write_commit, promote);
    store.PrepareTableWrite("tx-coord-reserve-c", write_commit, reserve_c);
    REQUIRE_THROWS_AS(store.SetParticipantWriteMode("tx-coord-promote", table_id, "base_write"),
                      ::hyleon::metadata::MetadataError);
    store.AbortPreparedTransaction("tx-coord-reserve-c");
    store.SetParticipantWriteMode("tx-coord-promote", table_id, "base_write");
    store.AbortPreparedTransaction("tx-coord-promote");
  }
  ::hyleon::metadata::TransactionParticipant const stale{
      table_id, 7, 7, "/tmp/txn-coord/t1.lance", false, "", "base_write"};
  store.PrepareTableWrite("tx-coord-stale", write_commit, stale);
  REQUIRE_THROWS_AS(store.CommitPreparedTransaction("tx-coord-stale", {stale}),
                    ::hyleon::metadata::MetadataError);
  store.AbortPreparedTransaction("tx-coord-stale");
  ::hyleon::metadata::TransactionParticipant const hidden{
      table_id, 8, 9, "/tmp/txn-coord/t1.lance", false, "", "base_write"};
  store.PrepareTableWrite("tx-coord-abort", write_commit, hidden);
  store.UpdateTableWriteVersion("tx-coord-abort", table_id, 9);
  store.AbortPreparedTransaction("tx-coord-abort");
  std::vector<::hyleon::metadata::GcTask> tasks;
  store.ClaimGcTasks("gc-owner", 100, 60, tasks);
  bool found_version_task = false;
  for (const auto& task : tasks) {
    if (task.kind == "version" && task.table_id == table_id && task.dataset_version == 9) {
      found_version_task = true;
      store.DeleteGcTask(task.task_id, "gc-owner");
    }
  }
  REQUIRE(found_version_task);
  ::hyleon::metadata::TransactionParticipant memwal{
      table_id, 8, 8, "/tmp/txn-coord/t1.lance", true, "", "append_only"};
  store.PrepareTableWrite("tx-coord-memwal", write_commit, memwal);
  memwal.memwal_ranges = "shard-a,1,2|shard-a,1";
  const int64_t memwal_commit = store.CommitPreparedTransaction("tx-coord-memwal", {memwal});
  REQUIRE((memwal_commit > write_commit));
  std::vector<std::string> txids;
  store.VisibleMemWalTransactions(table_id, memwal_commit, txids);
  REQUIRE((std::find(txids.begin(), txids.end(), "tx-coord-memwal") != txids.end()));
  std::vector<std::string> ranges;
  store.VisibleMemWalRanges(table_id, memwal_commit, ranges);
  REQUIRE((std::find(ranges.begin(), ranges.end(), "shard-a,1,2|shard-a,1") != ranges.end()));
  txids.clear();
  store.VisibleMemWalTransactions(table_id, write_commit, txids);
  REQUIRE((std::find(txids.begin(), txids.end(), "tx-coord-memwal") == txids.end()));
  ::hyleon::metadata::TransactionParticipant const memwal_abort{
      table_id, 8, 8, "/tmp/txn-coord/t1.lance", true, "", "append_only"};
  store.PrepareTableWrite("tx-coord-memwal-abort", memwal_commit, memwal_abort);
  store.AbortPreparedTransaction("tx-coord-memwal-abort");
  tasks.clear();
  store.ClaimGcTasks("gc-owner", 100, 60, tasks);
  bool found_memwal_task = false;
  for (const auto& task : tasks) {
    if (task.kind == "memwal_tx:tx-coord-memwal-abort" && task.table_id == table_id) {
      found_memwal_task = true;
      store.FailGcTask(task.task_id, "gc-owner");
      std::vector<::hyleon::metadata::GcTask> retried;
      store.ClaimGcTasks("gc-owner", 100, 60, retried);
      bool still_pending = false;
      for (const auto& pending : retried) {
        if (pending.task_id == task.task_id && pending.attempts == 1) {
          still_pending = true;
        }
      }
      REQUIRE(still_pending);
      store.DeleteGcTask(task.task_id, "gc-owner");
    }
  }
  REQUIRE(found_memwal_task);
  store.EnsureTransaction("tx-coord-rename", memwal_commit);
  ::hyleon::metadata::DdlOperation rename_table;
  rename_table.action = "RENAME_TABLE";
  rename_table.table_id = table_id;
  rename_table.schema_id = schema.id;
  rename_table.name = "t1";
  rename_table.new_name = "t1_renamed";
  const int64_t rename_commit =
      store.CommitPreparedTransaction("tx-coord-rename", {}, {rename_table});
  REQUIRE((rename_commit > memwal_commit));
  TableInfo renamed;
  REQUIRE(store.GetTable(schema.id, "t1_renamed", renamed));
  REQUIRE((renamed.id == table_id));
  REQUIRE(!store.GetTable(schema.id, "t1", renamed));
  store.EnsureTransaction("tx-coord-index", rename_commit);
  ::hyleon::metadata::DdlOperation create_index;
  create_index.action = "CREATE_INDEX";
  create_index.table_id = table_id;
  create_index.name = "idx1";
  create_index.index_type = "BTREE";
  create_index.columns_json = "[\"a\"]";
  create_index.params_json = "{}";
  create_index.details_json = "{}";
  const int64_t index_commit =
      store.CommitPreparedTransaction("tx-coord-index", {}, {create_index});
  REQUIRE((index_commit > rename_commit));
  auto indexes = store.ListIndexes(table_id);
  REQUIRE((indexes.size() == 1));
  REQUIRE((indexes[0].name == "idx1"));
  IndexInfo historical_index;
  REQUIRE(store.GetIndexAtSnapshot("idx1", index_commit, historical_index));
  REQUIRE((historical_index.id == indexes[0].id));
  REQUIRE((store.ListIndexesAtSnapshot(table_id, index_commit).size() == 1));
  store.EnsureTransaction("tx-coord-drop-index-abort", index_commit);
  store.AbortPreparedTransaction("tx-coord-drop-index-abort");
  REQUIRE((store.ListIndexes(table_id).size() == 1));
  store.EnsureTransaction("tx-coord-drop-index", index_commit);
  ::hyleon::metadata::DdlOperation drop_index;
  drop_index.action = "DROP_INDEX";
  drop_index.table_id = table_id;
  drop_index.index_id = indexes[0].id;
  drop_index.index_version = indexes[0].version;
  const int64_t drop_index_commit =
      store.CommitPreparedTransaction("tx-coord-drop-index", {}, {drop_index});
  REQUIRE((drop_index_commit > index_commit));
  REQUIRE(store.GetIndexAtSnapshot("idx1", index_commit, historical_index));
  REQUIRE(!store.GetIndexAtSnapshot("idx1", drop_index_commit, historical_index));
  REQUIRE((store.ListIndexesAtSnapshot(table_id, index_commit).size() == 1));
  REQUIRE(store.ListIndexesAtSnapshot(table_id, drop_index_commit).empty());
  REQUIRE(store.ListIndexes(table_id).empty());
  store.EnsureTransaction("tx-coord-drop-table-abort", index_commit);
  store.AbortPreparedTransaction("tx-coord-drop-table-abort");
  REQUIRE(store.GetTable(schema.id, "t1_renamed", table));
  store.EnsureTransaction("tx-coord-drop-table", index_commit);
  ::hyleon::metadata::DdlOperation drop_table;
  drop_table.action = "DROP_TABLE";
  drop_table.table_id = table_id;
  drop_table.schema_id = schema.id;
  drop_table.name = "t1_renamed";
  const int64_t drop_table_commit =
      store.CommitPreparedTransaction("tx-coord-drop-table", {}, {drop_table});
  REQUIRE((drop_table_commit > index_commit));
  REQUIRE(!store.GetTable(schema.id, "t1_renamed", table));
  REQUIRE(store.GetDeletedTable(schema.id, "t1_renamed", table));
  store.RecordGcTask("dataset_path", table_id, "/tmp/txn-coord/gc", 0);
  tasks.clear();
  store.ClaimGcTasks("gc-owner", 100, 60, tasks);
  bool found_gc = false;
  for (const auto& task : tasks) {
    if (task.kind == "dataset_path" && task.table_id == table_id &&
        task.path == "/tmp/txn-coord/gc") {
      found_gc = true;
      store.DeleteGcTask(task.task_id, "gc-owner");
    }
  }
  REQUIRE(found_gc);
  REQUIRE((store.GcWatermark(0) >= 0));
  store.RecordGcTask("dataset_path", table_id, "/tmp/txn-coord/gc-owner", 0);
  std::vector<::hyleon::metadata::GcTask> owner_a_tasks;
  store.ClaimGcTasks("maintenance-owner-a", 100, 60, owner_a_tasks);
  int64_t owner_task_id = 0;
  for (const auto& task : owner_a_tasks) {
    if (task.kind == "dataset_path" && task.path == "/tmp/txn-coord/gc-owner") {
      owner_task_id = task.task_id;
    }
  }
  REQUIRE((owner_task_id > 0));
  std::vector<::hyleon::metadata::GcTask> owner_b_tasks;
  store.ClaimGcTasks("maintenance-owner-b", 100, 60, owner_b_tasks);
  for (const auto& task : owner_b_tasks) {
    REQUIRE((task.task_id != owner_task_id));
  }
  store.DeleteGcTask(owner_task_id, "maintenance-owner-a");
  store.EnsureTransaction("tx-coord-drop-schema", drop_table_commit);
  ::hyleon::metadata::DdlOperation drop_schema;
  drop_schema.action = "DROP_SCHEMA";
  drop_schema.catalog_id = catalog.id;
  drop_schema.schema_id = schema.id;
  drop_schema.name = "s1";
  REQUIRE((store.CommitPreparedTransaction("tx-coord-drop-schema", {}, {drop_schema}) >
           drop_table_commit));
  REQUIRE((store.DropCatalog("txn_coord") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("txn_coord") == WriteResult::Changed));
}

std::string RoleErrorSqlState(const std::function<void()>& action) {
  try {
    action();
  } catch (const MetadataError& error) {
    return error.sqlstate();
  }
  return {};
}

void RunRoleAndMembershipContract(MetadataStore& store) {
  Stamp("roles and memberships");
  RoleInfo admin;
  admin.name = "perm_admin";
  admin.superuser = true;
  admin.can_login = true;
  admin.password_verifier = "SCRAM-SHA-256$4096:salt$stored$server";
  REQUIRE((store.CreateRole(admin) == WriteResult::Changed));
  REQUIRE((admin.id > 0));
  REQUIRE((!admin.created_at.empty()));
  REQUIRE((admin.created_at == admin.updated_at));
  REQUIRE(admin.superuser);
  REQUIRE(admin.can_login);
  REQUIRE((admin.password_verifier == "SCRAM-SHA-256$4096:salt$stored$server"));
  RoleInfo duplicate;
  duplicate.name = "perm_admin";
  REQUIRE((store.CreateRole(duplicate) == WriteResult::Duplicate));

  RoleInfo analyst;
  analyst.name = "perm_analyst";
  analyst.can_login = true;
  REQUIRE((store.CreateRole(analyst) == WriteResult::Changed));
  REQUIRE(!analyst.superuser);
  REQUIRE(analyst.can_login);
  REQUIRE(analyst.password_verifier.empty());
  RoleInfo writer;
  writer.name = "perm_writer";
  REQUIRE((store.CreateRole(writer) == WriteResult::Changed));
  REQUIRE(!writer.superuser);
  REQUIRE(!writer.can_login);
  RoleInfo reader;
  reader.name = "perm_reader";
  REQUIRE((store.CreateRole(reader) == WriteResult::Changed));

  RoleInfo fetched;
  REQUIRE(store.GetRole("perm_analyst", fetched));
  REQUIRE((fetched.id == analyst.id));
  REQUIRE((fetched.name == "perm_analyst"));
  REQUIRE(fetched.can_login);
  REQUIRE(!store.GetRole("perm_missing", fetched));
  REQUIRE(store.GetRoleById(writer.id, fetched));
  REQUIRE((fetched.name == "perm_writer"));
  REQUIRE(!store.GetRoleById(987654, fetched));
  const auto roles = store.ListRoles();
  REQUIRE((roles.size() == 4));
  REQUIRE((roles[0].name == "perm_admin"));
  REQUIRE((roles[1].name == "perm_analyst"));
  REQUIRE((roles[2].name == "perm_reader"));
  REQUIRE((roles[3].name == "perm_writer"));

  RoleUpdate update;
  update.can_login = true;
  update.password_verifier = "verifier-1";
  RoleInfo altered;
  REQUIRE((store.AlterRole("perm_writer", update, altered) == WriteResult::Changed));
  REQUIRE(altered.can_login);
  REQUIRE((altered.password_verifier == "verifier-1"));
  REQUIRE(!altered.superuser);
  RoleUpdate promote;
  promote.superuser = true;
  promote.password_verifier = "verifier-2";
  REQUIRE((store.AlterRole("perm_writer", promote, altered) == WriteResult::Changed));
  REQUIRE(altered.superuser);
  REQUIRE((altered.password_verifier == "verifier-2"));
  REQUIRE(altered.can_login);
  RoleUpdate clear;
  clear.clear_password = true;
  clear.superuser = false;
  REQUIRE((store.AlterRole("perm_writer", clear, altered) == WriteResult::Changed));
  REQUIRE(altered.password_verifier.empty());
  REQUIRE(!altered.superuser);
  REQUIRE(altered.can_login);
  RoleUpdate noop;
  noop.superuser = false;
  noop.can_login = true;
  noop.clear_password = true;
  REQUIRE((store.AlterRole("perm_writer", noop, altered) == WriteResult::Unchanged));
  REQUIRE((store.AlterRole("perm_missing", update, altered) == WriteResult::NotFound));

  RoleMemberInfo membership;
  REQUIRE((store.GrantRole(writer.id, analyst.id, admin.id, membership) == WriteResult::Changed));
  REQUIRE((membership.id > 0));
  REQUIRE((membership.role_id == writer.id));
  REQUIRE((membership.member_id == analyst.id));
  REQUIRE((membership.grantor_id == admin.id));
  REQUIRE((store.GrantRole(writer.id, analyst.id, admin.id, membership) == WriteResult::Duplicate));
  const auto members = store.ListRoleMembers();
  REQUIRE((members.size() == 1));
  REQUIRE((members[0].role_id == writer.id));
  REQUIRE((members[0].member_id == analyst.id));
  const auto inherited = store.ListRoleMembersForMember(analyst.id);
  REQUIRE((inherited.size() == 1));
  REQUIRE((inherited[0].role_id == writer.id));
  REQUIRE(store.ListRoleMembersForMember(writer.id).empty());
  REQUIRE((store.GrantRole(999999, analyst.id, admin.id, membership) == WriteResult::NotFound));
  REQUIRE((store.GrantRole(writer.id, 999999, admin.id, membership) == WriteResult::NotFound));
  REQUIRE((store.GrantRole(writer.id, analyst.id, 999999, membership) == WriteResult::NotFound));
  REQUIRE((RoleErrorSqlState(
               [&] { store.GrantRole(analyst.id, analyst.id, admin.id, membership); }) == "2BP01"));
  REQUIRE((RoleErrorSqlState(
               [&] { store.GrantRole(analyst.id, writer.id, admin.id, membership); }) == "2BP01"));
  RoleMemberInfo reader_membership;
  REQUIRE((store.GrantRole(analyst.id, reader.id, admin.id, reader_membership) ==
           WriteResult::Changed));
  REQUIRE((store.RevokeRole(writer.id, analyst.id) == WriteResult::Changed));
  REQUIRE((store.RevokeRole(writer.id, analyst.id) == WriteResult::NotFound));
  REQUIRE((store.ListRoleMembers().size() == 1));
  REQUIRE((store.RevokeRole(analyst.id, reader.id) == WriteResult::Changed));
  REQUIRE(store.ListRoleMembers().empty());
}

void RunPrivilegeAndOwnershipContract(MetadataStore& store) {
  Stamp("privileges and ownership");
  RoleInfo admin;
  REQUIRE(store.GetRole("perm_admin", admin));
  RoleInfo analyst;
  REQUIRE(store.GetRole("perm_analyst", analyst));
  RoleInfo writer;
  REQUIRE(store.GetRole("perm_writer", writer));
  RoleInfo reader;
  REQUIRE(store.GetRole("perm_reader", reader));
  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("perm_catalog", "/data/perm", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog,
                               admin.id) == WriteResult::Changed));
  REQUIRE((catalog.owner_id == admin.id));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema, admin.id) ==
           WriteResult::Changed));
  REQUIRE((schema.owner_id == admin.id));
  SchemaInfo alt_schema;
  REQUIRE((store.CreateSchema(catalog.id, "alt", "alt", alt_schema, writer.id) ==
           WriteResult::Changed));
  REQUIRE((alt_schema.owner_id == writer.id));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "/data/perm/events.lance", "s1", table,
                             admin.id) == WriteResult::Changed));
  REQUIRE((table.owner_id == admin.id));

  const PrivilegeInfo privilege{"table", table.id, analyst.id, "SELECT", admin.id};
  REQUIRE((store.GrantPrivilege(privilege) == WriteResult::Changed));
  PrivilegeInfo duplicate = privilege;
  duplicate.grantor_id = writer.id;
  REQUIRE((store.GrantPrivilege(duplicate) == WriteResult::Unchanged));
  auto table_privileges = store.ListPrivileges("table", table.id);
  REQUIRE((table_privileges.size() == 1));
  REQUIRE((table_privileges[0].role_id == analyst.id));
  REQUIRE((table_privileges[0].privilege == "SELECT"));
  REQUIRE((table_privileges[0].grantor_id == admin.id));
  REQUIRE((store.GrantPrivilege({"schema", schema.id, analyst.id, "USAGE", admin.id}) ==
           WriteResult::Changed));
  REQUIRE((store.GrantPrivilege({"catalog", catalog.id, reader.id, "CONNECT", admin.id}) ==
           WriteResult::Changed));
  REQUIRE((store.GrantPrivilege({"table", table.id, analyst.id, "INSERT", admin.id}) ==
           WriteResult::Changed));
  REQUIRE((store.ListPrivilegesForRole(analyst.id).size() == 3));
  REQUIRE((store.ListPrivilegesForRole(reader.id).size() == 1));
  REQUIRE_THROWS_AS(store.ListPrivileges("database", 1), MetadataError);
  REQUIRE_THROWS_AS(store.RevokePrivilege("database", 1, analyst.id, "SELECT"), MetadataError);
  REQUIRE_THROWS_AS(store.DeletePrivilegesForObject("database", 1), MetadataError);
  REQUIRE((store.RevokePrivilege("table", table.id, analyst.id, "SELECT") == WriteResult::Changed));
  REQUIRE(
      (store.RevokePrivilege("table", table.id, analyst.id, "SELECT") == WriteResult::NotFound));
  REQUIRE((store.GrantPrivilege({"table", table.id, analyst.id, "UPDATE", admin.id}) ==
           WriteResult::Changed));
  REQUIRE((store.DeletePrivilegesForObject("table", table.id) == WriteResult::Changed));
  REQUIRE(store.ListPrivileges("table", table.id).empty());
  REQUIRE((store.DeletePrivilegesForObject("table", table.id) == WriteResult::Unchanged));

  REQUIRE((store.SetOwner("table", table.id, writer.id) == WriteResult::Changed));
  TableInfo owned;
  REQUIRE(store.GetTable(schema.id, "events", owned));
  REQUIRE((owned.owner_id == writer.id));
  REQUIRE((store.SetOwner("table", table.id, writer.id) == WriteResult::Unchanged));
  REQUIRE((store.SetOwner("table", 999999, writer.id) == WriteResult::NotFound));
  REQUIRE((store.SetOwner("schema", schema.id, writer.id) == WriteResult::Changed));
  REQUIRE((store.SetOwner("catalog", catalog.id, writer.id) == WriteResult::Changed));
  REQUIRE_THROWS_AS(store.SetOwner("database", catalog.id, writer.id), MetadataError);

  CatalogInfo unowned_catalog;
  REQUIRE((store.CreateCatalog("unowned_catalog", "/data/unowned", CatalogStorage::Local,
                               CatalogOwnership::Managed, "",
                               unowned_catalog) == WriteResult::Changed));
  REQUIRE((unowned_catalog.owner_id == 0));
  SchemaInfo unowned_schema;
  REQUIRE((store.CreateSchema(unowned_catalog.id, "public", "public", unowned_schema) ==
           WriteResult::Changed));
  REQUIRE((unowned_schema.owner_id == 0));
  TableInfo unowned_table;
  REQUIRE((store.CreateTable(unowned_schema.id, "events", "/data/unowned/events.lance", "s1",
                             unowned_table) == WriteResult::Changed));
  REQUIRE((unowned_table.owner_id == 0));
  REQUIRE((store.ClaimUnownedObjects(reader.id) == 3));
  REQUIRE(store.GetCatalog("unowned_catalog", unowned_catalog));
  REQUIRE((unowned_catalog.owner_id == reader.id));
  REQUIRE(store.GetSchema(unowned_catalog.id, "public", unowned_schema));
  REQUIRE((unowned_schema.owner_id == reader.id));
  REQUIRE(store.GetTable(unowned_schema.id, "events", unowned_table));
  REQUIRE((unowned_table.owner_id == reader.id));
  REQUIRE((store.ClaimUnownedObjects(reader.id) == 0));

  TableInfo replace_probe;
  REQUIRE((store.CreateTable(schema.id, "replace_me", "/data/perm/replace.lance", "s0",
                             replace_probe, admin.id) == WriteResult::Changed));
  REQUIRE((replace_probe.owner_id == admin.id));
  TableInfo replacement;
  REQUIRE((store.ReplaceTable(schema.id, "replace_me", "/data/perm/replace.lance", "s1",
                              replacement, reader.id) == WriteResult::Changed));
  REQUIRE((replacement.owner_id == reader.id));

  REQUIRE(
      (store.RenameTable(owned.id, "events_renamed", owned.version) == TableUpdateResult::Updated));
  TableInfo renamed;
  REQUIRE(store.GetTable(schema.id, "events_renamed", renamed));
  REQUIRE((renamed.owner_id == writer.id));
  REQUIRE((store.MoveTable(renamed.id, alt_schema.id, "/data/perm/moved.lance", renamed.version) ==
           TableUpdateResult::Updated));
  TableInfo moved;
  REQUIRE(store.GetTable(alt_schema.id, "events_renamed", moved));
  REQUIRE((moved.owner_id == writer.id));
  TableInfo other;
  REQUIRE((store.CreateTable(alt_schema.id, "second", "/data/perm/second.lance", "s1", other,
                             reader.id) == WriteResult::Changed));
  REQUIRE((other.owner_id == reader.id));
  REQUIRE((store.SwapTables(moved.id, other.id, moved.version, other.version) ==
           TableUpdateResult::Updated));
  TableInfo swapped;
  REQUIRE(store.GetTableById(moved.id, swapped));
  REQUIRE((swapped.owner_id == writer.id));
  REQUIRE(store.GetTableById(other.id, swapped));
  REQUIRE((swapped.owner_id == reader.id));

  REQUIRE((store.GrantPrivilege({"table", unowned_table.id, analyst.id, "SELECT", admin.id}) ==
           WriteResult::Changed));
  REQUIRE((store.DropTable(unowned_schema.id, "events") == WriteResult::Changed));
  REQUIRE((store.PurgeTable(unowned_schema.id, "events") == WriteResult::Changed));
  REQUIRE(store.ListPrivileges("table", unowned_table.id).empty());
  REQUIRE((store.DropCatalog("unowned_catalog") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("unowned_catalog") == WriteResult::Changed));
  REQUIRE((store.DropCatalog("perm_catalog") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("perm_catalog") == WriteResult::Changed));
  REQUIRE(store.ListPrivileges("catalog", catalog.id).empty());
  REQUIRE(store.ListPrivileges("schema", schema.id).empty());
}

void RunRoleDependencyContract(MetadataStore& store) {
  Stamp("role dependencies");
  RoleInfo admin;
  REQUIRE(store.GetRole("perm_admin", admin));
  RoleInfo catalog_owner;
  catalog_owner.name = "dep_catalog_owner";
  REQUIRE((store.CreateRole(catalog_owner) == WriteResult::Changed));
  RoleInfo schema_owner;
  schema_owner.name = "dep_schema_owner";
  REQUIRE((store.CreateRole(schema_owner) == WriteResult::Changed));
  RoleInfo table_owner;
  table_owner.name = "dep_table_owner";
  REQUIRE((store.CreateRole(table_owner) == WriteResult::Changed));
  CatalogInfo dep_catalog;
  REQUIRE((store.CreateCatalog("dep_catalog", "/data/dep", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", dep_catalog,
                               catalog_owner.id) == WriteResult::Changed));
  SchemaInfo dep_schema;
  REQUIRE((store.CreateSchema(dep_catalog.id, "public", "public", dep_schema, schema_owner.id) ==
           WriteResult::Changed));
  TableInfo dep_table;
  REQUIRE((store.CreateTable(dep_schema.id, "events", "/data/dep/events.lance", "s1", dep_table,
                             table_owner.id) == WriteResult::Changed));
  REQUIRE((RoleErrorSqlState([&] { store.DropRole("dep_catalog_owner"); }) == "2BP01"));
  REQUIRE((RoleErrorSqlState([&] { store.DropRole("dep_schema_owner"); }) == "2BP01"));
  REQUIRE((RoleErrorSqlState([&] { store.DropRole("dep_table_owner"); }) == "2BP01"));
  REQUIRE((store.DropCatalog("dep_catalog") == WriteResult::Changed));
  REQUIRE((RoleErrorSqlState([&] { store.DropRole("dep_catalog_owner"); }) == "2BP01"));
  REQUIRE((RoleErrorSqlState([&] { store.DropRole("dep_schema_owner"); }) == "2BP01"));
  REQUIRE((RoleErrorSqlState([&] { store.DropRole("dep_table_owner"); }) == "2BP01"));
  REQUIRE((store.PurgeCatalog("dep_catalog") == WriteResult::Changed));
  REQUIRE((store.DropRole("dep_catalog_owner") == WriteResult::Changed));
  REQUIRE((store.DropRole("dep_schema_owner") == WriteResult::Changed));
  REQUIRE((store.DropRole("dep_table_owner") == WriteResult::Changed));
  REQUIRE((store.DropRole("dep_catalog_owner") == WriteResult::NotFound));

  RoleInfo group;
  group.name = "dep_group";
  REQUIRE((store.CreateRole(group) == WriteResult::Changed));
  RoleInfo member;
  member.name = "dep_member";
  REQUIRE((store.CreateRole(member) == WriteResult::Changed));
  RoleInfo grantor;
  grantor.name = "dep_grantor";
  REQUIRE((store.CreateRole(grantor) == WriteResult::Changed));
  RoleMemberInfo membership;
  REQUIRE((store.GrantRole(group.id, member.id, grantor.id, membership) == WriteResult::Changed));
  REQUIRE((RoleErrorSqlState([&] { store.DropRole("dep_grantor"); }) == "2BP01"));
  REQUIRE((store.RevokeRole(group.id, member.id) == WriteResult::Changed));
  REQUIRE((store.DropRole("dep_grantor") == WriteResult::Changed));
  REQUIRE((store.DropRole("dep_member") == WriteResult::Changed));
  REQUIRE((store.DropRole("dep_group") == WriteResult::Changed));

  CatalogInfo grant_catalog;
  REQUIRE((store.CreateCatalog("dep_grant_catalog", "/data/dep-grant", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", grant_catalog,
                               admin.id) == WriteResult::Changed));
  RoleInfo privilege_grantor;
  privilege_grantor.name = "dep_privilege_grantor";
  REQUIRE((store.CreateRole(privilege_grantor) == WriteResult::Changed));
  RoleInfo grantee;
  grantee.name = "dep_grantee";
  REQUIRE((store.CreateRole(grantee) == WriteResult::Changed));
  REQUIRE((store.GrantPrivilege({"catalog", grant_catalog.id, grantee.id, "CONNECT",
                                 privilege_grantor.id}) == WriteResult::Changed));
  REQUIRE((RoleErrorSqlState([&] { store.DropRole("dep_privilege_grantor"); }) == "2BP01"));
  REQUIRE((store.RevokePrivilege("catalog", grant_catalog.id, grantee.id, "CONNECT") ==
           WriteResult::Changed));
  REQUIRE((store.DropRole("dep_privilege_grantor") == WriteResult::Changed));
  REQUIRE((store.DropRole("dep_grantee") == WriteResult::Changed));

  RoleInfo received;
  received.name = "dep_received";
  REQUIRE((store.CreateRole(received) == WriteResult::Changed));
  RoleInfo group_two;
  group_two.name = "dep_group_two";
  REQUIRE((store.CreateRole(group_two) == WriteResult::Changed));
  REQUIRE(
      (store.GrantRole(group_two.id, received.id, admin.id, membership) == WriteResult::Changed));
  REQUIRE((store.GrantPrivilege({"catalog", grant_catalog.id, received.id, "CREATE", admin.id}) ==
           WriteResult::Changed));
  REQUIRE((store.DropRole("dep_received") == WriteResult::Changed));
  REQUIRE(store.ListRoleMembersForMember(received.id).empty());
  REQUIRE(store.ListPrivilegesForRole(received.id).empty());
  REQUIRE((store.DropRole("dep_group_two") == WriteResult::Changed));
  REQUIRE((store.DropCatalog("dep_grant_catalog") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("dep_grant_catalog") == WriteResult::Changed));
}

void RunRoleMaintenanceContract(MetadataStore& store) {
  Stamp("role maintenance");
  RoleInfo old_role;
  old_role.name = "maint_old";
  REQUIRE((store.CreateRole(old_role) == WriteResult::Changed));
  RoleInfo new_role;
  new_role.name = "maint_new";
  REQUIRE((store.CreateRole(new_role) == WriteResult::Changed));
  RoleInfo grantee;
  grantee.name = "maint_grantee";
  REQUIRE((store.CreateRole(grantee) == WriteResult::Changed));
  RoleInfo group;
  group.name = "maint_group";
  REQUIRE((store.CreateRole(group) == WriteResult::Changed));

  RoleInfo renamed;
  REQUIRE((store.RenameRole("maint_old", "maint_renamed", renamed) == WriteResult::Changed));
  REQUIRE((renamed.id == old_role.id));
  REQUIRE((renamed.name == "maint_renamed"));
  REQUIRE(!store.GetRole("maint_old", renamed));
  REQUIRE(store.GetRole("maint_renamed", renamed));
  REQUIRE((store.RenameRole("maint_renamed", "maint_new", renamed) == WriteResult::Duplicate));
  REQUIRE((store.RenameRole("maint_missing", "maint_other", renamed) == WriteResult::NotFound));
  REQUIRE((store.RenameRole("maint_renamed", "maint_renamed", renamed) == WriteResult::Unchanged));

  CatalogInfo catalog;
  REQUIRE((store.CreateCatalog("maint_catalog", "/data/maint", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", catalog,
                               old_role.id) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store.CreateSchema(catalog.id, "public", "public", schema, old_role.id) ==
           WriteResult::Changed));
  TableInfo table;
  REQUIRE((store.CreateTable(schema.id, "events", "/data/maint/events.lance", "s1", table,
                             old_role.id) == WriteResult::Changed));
  REQUIRE((store.GrantPrivilege({"table", table.id, grantee.id, "SELECT", old_role.id}) ==
           WriteResult::Changed));
  RoleMemberInfo membership;
  REQUIRE((store.GrantRole(group.id, grantee.id, old_role.id, membership) == WriteResult::Changed));
  REQUIRE((store.ReassignOwned(old_role.id, new_role.id) == WriteResult::Changed));
  REQUIRE((store.ReassignOwned(old_role.id, new_role.id) == WriteResult::Unchanged));
  REQUIRE(store.GetCatalog("maint_catalog", catalog));
  REQUIRE((catalog.owner_id == new_role.id));
  REQUIRE(store.GetSchema(catalog.id, "public", schema));
  REQUIRE((schema.owner_id == new_role.id));
  REQUIRE(store.GetTable(schema.id, "events", table));
  REQUIRE((table.owner_id == new_role.id));
  auto privileges = store.ListPrivileges("table", table.id);
  REQUIRE((privileges.size() == 1));
  REQUIRE((privileges[0].grantor_id == new_role.id));
  auto members = store.ListRoleMembers();
  REQUIRE((members.size() == 1));
  REQUIRE((members[0].grantor_id == new_role.id));
  REQUIRE((store.DropRole("maint_renamed") == WriteResult::Changed));

  RoleInfo disposable;
  disposable.name = "maint_disposable";
  REQUIRE((store.CreateRole(disposable) == WriteResult::Changed));
  CatalogInfo owned_catalog;
  REQUIRE((store.CreateCatalog("maint_drop_catalog", "/data/maint-drop", CatalogStorage::Local,
                               CatalogOwnership::Managed, "", owned_catalog,
                               new_role.id) == WriteResult::Changed));
  SchemaInfo owned_schema;
  REQUIRE((store.CreateSchema(owned_catalog.id, "public", "public", owned_schema, new_role.id) ==
           WriteResult::Changed));
  TableInfo owned_table;
  REQUIRE((store.CreateTable(owned_schema.id, "events", "/data/maint-drop/events.lance", "s1",
                             owned_table, disposable.id) == WriteResult::Changed));
  REQUIRE((store.GrantPrivilege({"catalog", owned_catalog.id, grantee.id, "CONNECT",
                                 disposable.id}) == WriteResult::Changed));
  REQUIRE((store.DropOwned(disposable.id) == WriteResult::Changed));
  REQUIRE(store.GetCatalog("maint_drop_catalog", owned_catalog));
  REQUIRE((owned_catalog.owner_id == new_role.id));
  REQUIRE(!store.GetTableById(owned_table.id, owned_table));
  TableInfo versioned_table;
  REQUIRE(!store.LookupCatalogTable(owned_schema.id, "events", store.CurrentCommitTsn(),
                                    versioned_table));
  REQUIRE(store.ListPrivileges("catalog", owned_catalog.id).empty());
  REQUIRE((store.DropRole("maint_disposable") == WriteResult::Changed));

  RoleInfo schema_owner;
  schema_owner.name = "maint_schema_owner";
  REQUIRE((store.CreateRole(schema_owner) == WriteResult::Changed));
  SchemaInfo disposable_schema;
  REQUIRE((store.CreateSchema(owned_catalog.id, "owned_schema", "owned_schema", disposable_schema,
                              schema_owner.id) == WriteResult::Changed));
  TableInfo schema_table;
  REQUIRE((store.CreateTable(disposable_schema.id, "events", "/data/maint-drop/schema.lance", "s1",
                             schema_table, schema_owner.id) == WriteResult::Changed));
  REQUIRE((store.DropOwned(schema_owner.id) == WriteResult::Changed));
  REQUIRE(!store.GetSchema(owned_catalog.id, "owned_schema", disposable_schema));
  REQUIRE(!store.GetTableById(schema_table.id, schema_table));
  SchemaInfo versioned_schema;
  REQUIRE(!store.LookupCatalogSchema(owned_catalog.id, "owned_schema", store.CurrentCommitTsn(),
                                     versioned_schema));
  REQUIRE(store.GetCatalog("maint_drop_catalog", owned_catalog));
  REQUIRE((store.DropRole("maint_schema_owner") == WriteResult::Changed));

  RoleInfo received;
  received.name = "maint_received";
  REQUIRE((store.CreateRole(received) == WriteResult::Changed));
  REQUIRE((store.GrantPrivilege({"table", table.id, received.id, "SELECT", new_role.id}) ==
           WriteResult::Changed));
  REQUIRE((store.DropOwned(received.id) == WriteResult::Changed));
  REQUIRE(store.ListPrivilegesForRole(received.id).empty());
  REQUIRE(store.GetTableById(table.id, table));
  REQUIRE((store.DropRole("maint_received") == WriteResult::Changed));

  REQUIRE((store.DropCatalog("maint_catalog") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("maint_catalog") == WriteResult::Changed));
  REQUIRE((store.DropCatalog("maint_drop_catalog") == WriteResult::Changed));
  REQUIRE((store.PurgeCatalog("maint_drop_catalog") == WriteResult::Changed));
  REQUIRE((store.DropRole("maint_group") == WriteResult::Changed));
  REQUIRE((store.DropRole("maint_new") == WriteResult::Changed));
  REQUIRE((store.DropRole("maint_grantee") == WriteResult::Changed));
}

void RunRoleTransactionContract(MetadataStore& store) {
  Stamp("role session transaction");
  RoleInfo role;
  role.name = "session_tx_role";
  store.BeginSessionTransaction();
  REQUIRE((store.CreateRole(role) == WriteResult::Changed));
  RoleInfo found;
  REQUIRE(store.GetRole("session_tx_role", found));
  REQUIRE((found.name == "session_tx_role"));
  store.RollbackSessionTransaction();
  REQUIRE(!store.GetRole("session_tx_role", found));

  store.BeginSessionTransaction();
  RoleInfo committed;
  committed.name = "session_tx_role";
  REQUIRE((store.CreateRole(committed) == WriteResult::Changed));
  store.CommitSessionTransaction();
  REQUIRE(store.GetRole("session_tx_role", found));
  REQUIRE((store.DropRole("session_tx_role") == WriteResult::Changed));

  store.BeginSessionTransaction();
  RoleInfo kept;
  kept.name = "session_tx_role";
  REQUIRE((store.CreateRole(kept) == WriteResult::Changed));
  RoleInfo duplicate;
  duplicate.name = "session_tx_role";
  REQUIRE((store.CreateRole(duplicate) == WriteResult::Duplicate));
  REQUIRE_THROWS_AS(store.CommitSessionTransaction(), MetadataError);
  REQUIRE(!store.GetRole("session_tx_role", found));

  RoleInfo existing;
  existing.name = "session_tx_role";
  REQUIRE((store.CreateRole(existing) == WriteResult::Changed));
  store.BeginSessionTransaction();
  RoleInfo duplicate_existing;
  duplicate_existing.name = "session_tx_role";
  REQUIRE((store.CreateRole(duplicate_existing) == WriteResult::Duplicate));
  REQUIRE_THROWS_AS(store.CommitSessionTransaction(), MetadataError);
  REQUIRE(store.GetRole("session_tx_role", found));
  REQUIRE((store.DropRole("session_tx_role") == WriteResult::Changed));
}

void RunSuite(::hyleon::metadata::MetadataStore& store) {
  Stamp("initialize");
  store.Initialize();
  store.Initialize();
  Stamp("initial cleanup");
  RunPostgresCleanup(store);
  RunRoleAndMembershipContract(store);
  RunPrivilegeAndOwnershipContract(store);
  RunRoleDependencyContract(store);
  RunRoleMaintenanceContract(store);
  RunRoleTransactionContract(store);
  RunCatalogLifecycle(store);
  RunCatalogLookupById(store);
  RunSchemaAndTableLifecycle(store);
  RunSubtreeRestoreAndPurge(store);
  RunSchemaRestoreAndPurge(store);
  RunIndexRegistry(store);
  RunTableFragments(store);
  RunIndexMetadataRegistry(store);
  RunReplaceTable(store);
  RunStatisticsRetentionParameter(store);
  RunTableIdentity(store);
  VerifyTableResolutionByPathAndId(store);
  RunTableFragmentsCache(store);
  RunSwapVersionConflict(store);
  RunFailedSwapRollsBack(store);
  RunDroppedTablePurge(store);
  VerifyReadsLeaveNoStaleRowInTheOutParameter(store);
  VerifyDroppedReadsResetTheOutParameter(store);
  VerifySnapshotUpdateTellsAConflictFromADroppedTable(store);
  RunFunctionRegistry(store);
  RunSnapshotSemantics(store);
  RunStatisticsRetention(store);
  RunPartitionWrites(store);
  RunConcurrentAccess(store);
  RunTransactionVisibility(store);
  RunMaintenanceCompactionVisibility(store);
  RunTransactionDdlAndGc(store);
  Stamp("final cleanup");
  RunPostgresCleanup(store);
}

constexpr int kPostgresConnectAttempts = 60;
constexpr auto kPostgresConnectInterval = std::chrono::seconds(1);

std::string Seconds(double value) {
  std::ostringstream out;
  out << std::fixed << std::setprecision(1) << value;
  return out.str();
}

double ElapsedSeconds(std::chrono::steady_clock::time_point started) {
  const auto elapsed = std::chrono::steady_clock::now() - started;
  const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
  return static_cast<double>(milliseconds) / 1000.0;
}

std::string FirstLine(const std::string& message) {
  const auto newline = message.find('\n');
  return newline == std::string::npos ? message : message.substr(0, newline);
}

std::unique_ptr<MetadataStore> ConnectPostgres(const MetadataConfig& config) {
  const auto started = std::chrono::steady_clock::now();
  std::string last_error;
  for (int attempt = 1; attempt <= kPostgresConnectAttempts; ++attempt) {
    try {
      auto store = ::hyleon::metadata::CreateMetadataStore(config);
      if (attempt > 1) {
        std::cout << "  connected after " << Seconds(ElapsedSeconds(started)) << "s and " << attempt
                  << " attempts" << '\n';
      }
      return store;
    } catch (const std::exception& error) {
      last_error = error.what();
      if (attempt == kPostgresConnectAttempts) {
        break;
      }
      std::cerr << "  connect attempt " << attempt << '/' << kPostgresConnectAttempts
                << " failed after " << Seconds(ElapsedSeconds(started))
                << "s: " << FirstLine(last_error) << '\n';
      std::this_thread::sleep_for(kPostgresConnectInterval);
    }
  }
  std::ostringstream message;
  message << "the postgres service did not accept a connection within "
          << Seconds(ElapsedSeconds(started)) << "s (" << kPostgresConnectAttempts << " attempts, "
          << kPostgresConnectInterval.count() << "s apart); last error: " << last_error;
  throw std::runtime_error(message.str());
}

void SeedReadingsCatalog(MetadataStore& store) {
  switch (store.DropCatalog("readings")) {
    case WriteResult::Changed:
    case WriteResult::Unchanged:
    case WriteResult::Duplicate:
    case WriteResult::NotFound:
      break;
  }
  CatalogInfo created;
  REQUIRE((store.CreateCatalog("readings", "/data/readings", CatalogStorage::Remote,
                               CatalogOwnership::ReadWrite, "https://endpoint",
                               created) == WriteResult::Changed));
  REQUIRE((created.id > 0));
  CatalogInfo duplicate;
  REQUIRE((store.CreateCatalog("readings", "/data/other", CatalogStorage::Remote,
                               CatalogOwnership::ReadWrite, "https://endpoint",
                               duplicate) == WriteResult::Duplicate));
  CatalogInfo missing;
  REQUIRE(!store.GetCatalog("absent", missing));
}

void RunBackendsReadTheSameRows(const std::string& dsn) {
  std::cout << "  backends read the same rows" << '\n';
  const auto duckdb_path = ScratchPath("hyleon_metadata_readings_test.duckdb");
  std::filesystem::remove(duckdb_path);
  std::filesystem::remove(duckdb_path.string() + ".wal");
  MetadataConfig duckdb_config;
  duckdb_config.backend = MetadataBackend::Duckdb;
  duckdb_config.path = duckdb_path.string();

  auto duckdb_store = ::hyleon::metadata::CreateMetadataStore(duckdb_config);
  duckdb_store->Initialize();

  MetadataConfig postgres_config;
  postgres_config.backend = MetadataBackend::Postgres;
  postgres_config.dsn = dsn;
  auto postgres_store = ConnectPostgres(postgres_config);
  postgres_store->Initialize();

  auto read_catalog = [](MetadataStore& store) {
    CatalogInfo catalog;
    const bool found = store.GetCatalog("readings", catalog);
    REQUIRE(found);
    return std::make_tuple(catalog.name, catalog.location, catalog.storage, catalog.ownership,
                           catalog.endpoint, catalog.deleted, catalog.ReadOnly());
  };

  for (auto* store : {duckdb_store.get(), postgres_store.get()}) {
    SeedReadingsCatalog(*store);
  }

  REQUIRE((read_catalog(*duckdb_store) == read_catalog(*postgres_store)));

  for (auto* store : {duckdb_store.get(), postgres_store.get()}) {
    REQUIRE((store->DropCatalog("readings") == WriteResult::Changed));
    REQUIRE((store->DropCatalog("readings") == WriteResult::Unchanged));
  }
  std::filesystem::remove(duckdb_path);
  std::filesystem::remove(duckdb_path.string() + ".wal");
}

void RunPostgresCommitSerialization(const std::string& dsn) {
  std::cout << "  postgres commit serialization" << '\n';
  Stamp("postgres commit serialization");
  MetadataConfig config;
  config.backend = MetadataBackend::Postgres;
  config.dsn = dsn;
  config.pool_size = 4;
  auto store = ConnectPostgres(config);
  store->Initialize();
  switch (store->DropCatalog("pg_commit_race")) {
    case WriteResult::Changed:
    case WriteResult::Unchanged:
    case WriteResult::Duplicate:
    case WriteResult::NotFound:
      break;
  }

  CatalogInfo catalog;
  REQUIRE((store->CreateCatalog("pg_commit_race", "/data/pg_commit_race", CatalogStorage::Local,
                                CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store->CreateSchema(catalog.id, "public", "public", schema) == WriteResult::Changed));
  TableInfo table;
  REQUIRE((store->CreateTable(schema.id, "events", "/data/pg_commit_race/events.lance", "s1",
                              table) == WriteResult::Changed));
  const int64_t snapshot = store->CurrentCommitTsn();
  const int64_t base_version = table.version;
  ::hyleon::metadata::TransactionParticipant const first{
      table.id, base_version, base_version + 1, table.location, true, "range-a", "modify_existing"};
  ::hyleon::metadata::TransactionParticipant const second{
      table.id, base_version, base_version + 1, table.location, true, "range-b", "modify_existing"};
  store->PrepareTransaction("pg-commit-race-a", snapshot, {first});
  store->PrepareTransaction("pg-commit-race-b", snapshot, {second});

  PGconn* const locker = PQconnectdb(dsn.c_str());
  REQUIRE((locker != nullptr));
  REQUIRE((PQstatus(locker) == CONNECTION_OK));
  PGresult* result = PQexec(locker, "BEGIN");
  REQUIRE((PQresultStatus(result) == PGRES_COMMAND_OK));
  PQclear(result);
  result = PQexec(locker, "SELECT id FROM hyleon_timestamp_oracle WHERE id = 1 FOR UPDATE");
  REQUIRE((PQresultStatus(result) == PGRES_TUPLES_OK));
  REQUIRE((PQntuples(result) == 1));
  PQclear(result);

  std::atomic<int> succeeded{0};
  std::atomic<int> conflicts{0};
  std::atomic<int> failures{0};
  auto commit = [&](const char* txid,
                    const ::hyleon::metadata::TransactionParticipant& participant) {
    try {
      (void)store->CommitPreparedTransaction(txid, {participant});
      succeeded++;
    } catch (const MetadataError& error) {
      if (error.sqlstate() == "40001") {
        conflicts++;
      } else {
        failures++;
      }
    } catch (...) {
      failures++;
    }
  };
  std::thread first_thread(commit, "pg-commit-race-a", std::cref(first));
  std::thread second_thread(commit, "pg-commit-race-b", std::cref(second));

  PGconn* const observer = PQconnectdb(dsn.c_str());
  REQUIRE((observer != nullptr));
  REQUIRE((PQstatus(observer) == CONNECTION_OK));
  bool saw_two_waiters = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    PGresult* const waiting =
        PQexec(observer, "SELECT count(*) FROM pg_stat_activity WHERE wait_event_type = 'Lock'");
    const bool counted = PQresultStatus(waiting) == PGRES_TUPLES_OK && PQntuples(waiting) == 1;
    const int waiters = counted ? std::atoi(PQgetvalue(waiting, 0, 0)) : 0;
    PQclear(waiting);
    if (waiters >= 2) {
      saw_two_waiters = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  result = PQexec(locker, "COMMIT");
  const bool released = PQresultStatus(result) == PGRES_COMMAND_OK;
  PQclear(result);
  first_thread.join();
  second_thread.join();
  PQfinish(locker);
  PQfinish(observer);

  REQUIRE(saw_two_waiters);
  REQUIRE(released);
  REQUIRE((succeeded == 1));
  REQUIRE((conflicts == 1));
  REQUIRE((failures == 0));
  int64_t version = 0;
  REQUIRE(store->VisibleDatasetVersion(table.id, store->CurrentCommitTsn(), version));
  REQUIRE((version == base_version + 1));
  for (const char* const txid : {"pg-commit-race-a", "pg-commit-race-b"}) {
    try {
      (void)store->AbortPreparedTransaction(txid);
    } catch (const MetadataError&) {
    }
  }
  REQUIRE((store->DropCatalog("pg_commit_race") == WriteResult::Changed));
}

void CleanupPostgresRole(MetadataStore& store, const char* name) {
  RoleInfo found;
  if (store.GetRole(name, found)) {
    (void)store.DropRole(name);
  }
}

void RunPostgresSessionTransactionPinning(const std::string& dsn) {
  std::cout << "  postgres session transaction pinning" << '\n';
  Stamp("postgres session transaction pinning");
  MetadataConfig config;
  config.backend = MetadataBackend::Postgres;
  config.dsn = dsn;
  config.pool_size = 4;
  auto store = ConnectPostgres(config);
  store->Initialize();
  for (const char* const name : {"pg_pin_blocked", "pg_pin_session_a", "pg_pin_session_b"}) {
    CleanupPostgresRole(*store, name);
  }

  PGconn* const locker = PQconnectdb(dsn.c_str());
  REQUIRE((locker != nullptr));
  REQUIRE((PQstatus(locker) == CONNECTION_OK));
  PGresult* result = PQexec(locker, "BEGIN");
  REQUIRE((PQresultStatus(result) == PGRES_COMMAND_OK));
  PQclear(result);
  result = PQexec(locker, "LOCK TABLE hyleon_role IN ACCESS EXCLUSIVE MODE");
  REQUIRE((PQresultStatus(result) == PGRES_COMMAND_OK));
  PQclear(result);

  bool blocked_succeeded = false;
  std::thread blocker([&]() {
    try {
      RoleInfo blocked;
      blocked.name = "pg_pin_blocked";
      blocked_succeeded = store->CreateRole(blocked) == WriteResult::Changed;
    } catch (const std::exception&) {
    }
  });

  PGconn* const observer = PQconnectdb(dsn.c_str());
  REQUIRE((observer != nullptr));
  REQUIRE((PQstatus(observer) == CONNECTION_OK));
  bool saw_waiter = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    PGresult* const waiting = PQexec(observer,
                                     "SELECT count(*) FROM pg_stat_activity WHERE wait_event_type "
                                     "= 'Lock' AND state = 'active'");
    const bool counted = PQresultStatus(waiting) == PGRES_TUPLES_OK && PQntuples(waiting) == 1;
    const int waiters = counted ? std::atoi(PQgetvalue(waiting, 0, 0)) : 0;
    PQclear(waiting);
    if (waiters >= 1) {
      saw_waiter = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  REQUIRE(saw_waiter);

  store->BeginSessionTransaction();
  result = PQexec(locker, "ROLLBACK");
  REQUIRE((PQresultStatus(result) == PGRES_COMMAND_OK));
  PQclear(result);
  blocker.join();
  REQUIRE(blocked_succeeded);

  RoleInfo first;
  first.name = "pg_pin_session_a";
  REQUIRE((store->CreateRole(first) == WriteResult::Changed));
  RoleInfo second;
  second.name = "pg_pin_session_b";
  REQUIRE((store->CreateRole(second) == WriteResult::Changed));
  store->RollbackSessionTransaction();

  RoleInfo found;
  const bool found_a = store->GetRole("pg_pin_session_a", found);
  const bool found_b = store->GetRole("pg_pin_session_b", found);
  for (const char* const name : {"pg_pin_blocked", "pg_pin_session_a", "pg_pin_session_b"}) {
    CleanupPostgresRole(*store, name);
  }
  PQfinish(locker);
  PQfinish(observer);
  REQUIRE_FALSE(found_a);
  REQUIRE_FALSE(found_b);
}

}

#if defined(__linux__)
namespace hyleon::testing {

using HelperEntry = int (*)(const char* path);

void SetHelperEntry(HelperEntry entry);

namespace {

void RegisterHoldRegistryHelper() __attribute__((constructor));

void RegisterHoldRegistryHelper() {
  SetHelperEntry(&HoldRegistry);
}

}
}
#endif

TEST_CASE("a duplicate name is told apart from another constraint violation",
          "[metadata_store][metadata_store_misc]") {
  Stamp("unique violation");
  RunUniqueViolationPredicate();
}

TEST_CASE("a registry written by an older build is migrated or refused",
          "[metadata_store][metadata_store_registry]") {
  Stamp("schema version");
  RunSchemaVersionCheck();
}

TEST_CASE("the registry probe ignores other schemas and attached catalogs",
          "[metadata_store][metadata_store_registry]") {
  Stamp("registry probe scope");
  RunRegistryProbeScope();
}

TEST_CASE("a registry another process holds is refused",
          "[metadata_store][metadata_store_registry]") {
  Stamp("locked registry");
  RunLockedRegistryRefused();
}

TEST_CASE("a registry path inside a missing directory is refused",
          "[metadata_store][metadata_store_registry]") {
  Stamp("missing registry directory");
  RunMissingDirectoryRefused();
}

TEST_CASE("a file backed store requires a registry path",
          "[metadata_store][metadata_store_registry]") {
  Stamp("registry path");
  RunRegistryPathRequired();
}

TEST_CASE("the contract holds on the duckdb backend",
          "[metadata_store][metadata_store_contract_duckdb]") {
  const auto duckdb_path = ScratchPath("hyleon_metadata_store_test.duckdb");
  std::filesystem::remove(duckdb_path);
  std::filesystem::remove(duckdb_path.string() + ".wal");
  MetadataConfig config;
  config.backend = MetadataBackend::Duckdb;
  config.path = duckdb_path.string();
  Stamp("duckdb.start");
  auto store = ::hyleon::metadata::CreateMetadataStore(config);
  RunSuite(*store);
  Stamp("duckdb.end");
}

TEST_CASE("a seeded function row is replaced instead of raising",
          "[metadata_store][metadata_store_registry]") {
  RunPreseededFunctionConflict();
}

TEST_CASE("a backend write error is not reported as a version conflict",
          "[metadata_store][metadata_store_misc]") {
  RunWriteFailureIsNotAVersionConflict();
}

TEST_CASE("a text value that is not a decimal integer is a metadata error",
          "[metadata_store][metadata_store_registry]") {
  RunIntegerConversionAgreement();
}

TEST_CASE("a teardown failure is merged into the original transaction error",
          "[metadata_store][metadata_store_misc]") {
  Stamp("transaction failure reporting");
  RunTransactionFailureReporting();
  VerifyTransactionFailureSqlstate();
}

namespace {

struct RecordingSwapBackend {
  bool refuse_rollback = false;
  bool fatal_rollback = false;

  void Execute([[maybe_unused]] std::string_view statement) {}
  [[nodiscard]] static std::string TransactionBeginStatement() {
    return "BEGIN";
  }
  [[nodiscard]] static bool TryExecuteCommit([[maybe_unused]] std::string& failure) {
    return true;
  }
  [[nodiscard]] ::hyleon::common::FailureReport CleanupTransaction() const {
    if (fatal_rollback) {
      throw duckdb::InterruptException();
    }
    if (refuse_rollback) {
      return {"ROLLBACK failed: the connection is gone",
              std::string(::hyleon::common::kInternalError)};
    }
    return {};
  }
  static bool ReadTableById([[maybe_unused]] int64_t id,
                            [[maybe_unused]] ::hyleon::metadata::TableInfo& table) {
    return false;
  }
};

template <class Body>
void RunThrough(RecordingSwapBackend& backend, const Body& body) {
  try {
    body();
  } catch (...) {
    const std::exception_ptr thrown = std::current_exception();
    const ::hyleon::common::FailureReport original =
        ::hyleon::common::DescribeCaughtException("the body failed");
    const ::hyleon::common::FailureReport cleanup = backend.CleanupTransaction();
    if (::hyleon::common::IsFatalException(thrown)) {
      std::rethrow_exception(thrown);
    }
    if (!cleanup.message.empty()) {
      throw ::hyleon::metadata::MetadataError(
          ::hyleon::metadata::MergeTransactionFailure(
              original, ::hyleon::metadata::kMetadataTransactionName, cleanup, cleanup.sqlstate)
              .message);
    }
    throw;
  }
}

bool RethrewFatal(const std::function<void()>& run) {
  try {
    run();
  } catch (const duckdb::InterruptException&) {
    return true;
  } catch (const std::exception&) {
    return false;
  }
  return false;
}

bool KeptMetadataError(const std::function<void()>& run, std::string_view expected_detail) {
  try {
    run();
  } catch (const ::hyleon::metadata::MetadataError& error) {
    return std::string_view(error.what()).find(expected_detail) != std::string_view::npos;
  } catch (...) {
    return false;
  }
  return false;
}

}

TEST_CASE("a fatal exception in a metadata transaction body stays fatal",
          "[metadata_store][metadata_store_misc]") {
  INFO("the rollback succeeds");
  RecordingSwapBackend clean;
  REQUIRE(RethrewFatal([&] { RunThrough(clean, [] { throw duckdb::InterruptException(); }); }));

  INFO("the rollback fails");
  RecordingSwapBackend broken;
  broken.refuse_rollback = true;
  REQUIRE(RethrewFatal([&] { RunThrough(broken, [] { throw duckdb::InterruptException(); }); }));

  INFO("a non fatal failure still merges the rollback failure");
  RecordingSwapBackend merged;
  merged.refuse_rollback = true;
  REQUIRE(KeptMetadataError(
      [&] {
        RunThrough(merged, [] {
          throw ::hyleon::metadata::MetadataError("metadata: the swap lost a version");
        });
      },
      "ROLLBACK failed"));
}

TEST_CASE("a fatal failure inside the rollback stays fatal",
          "[metadata_store][metadata_store_misc]") {
  INFO("the rollback raises a fatal error");
  RecordingSwapBackend fatal_cleanup;
  fatal_cleanup.fatal_rollback = true;
  REQUIRE(RethrewFatal([&] {
    RunThrough(fatal_cleanup, [] { throw std::runtime_error("the statement stopped"); });
  }));

  INFO("a non fatal rollback failure is still translated");
  RecordingSwapBackend ordinary_cleanup;
  ordinary_cleanup.refuse_rollback = true;
  REQUIRE(KeptMetadataError(
      [&] {
        RunThrough(ordinary_cleanup, [] { throw std::runtime_error("metadata: out of range"); });
      },
      "could not be cleaned up: ROLLBACK failed"));
}

TEST_CASE("an interrupted cascade is completed by the next drop",
          "[metadata_store][metadata_store_misc]") {
  RunInterruptedCascade();
}

TEST_CASE("the contract holds on the postgres backend",
          "[metadata_store][metadata_store_contract_postgres]") {
  const std::optional<std::string> dsn = MetadataTestDsn();
  const bool postgres_required = MetadataTestRequiresPostgres();
  if (!dsn.has_value() || dsn->empty()) {
    if (postgres_required) {
      FAIL(
          "the postgres backend was required (metadata.require_postgres in test-config.toml) "
          "but metadata.dsn is not set");
    }
    WARN("set metadata.dsn in test-config.toml to exercise the postgres backend");
    return;
  }
  MetadataConfig config;
  config.backend = MetadataBackend::Postgres;
  config.dsn = *dsn;
  auto store = ConnectPostgres(config);
  Stamp("postgres.start");
  RunSuite(*store);
  Stamp("postgres.end");
}

TEST_CASE("the postgres backend serializes commits before conflict checks",
          "[metadata_store][metadata_store_contract_postgres]") {
  const std::optional<std::string> dsn = MetadataTestDsn();
  if (!dsn.has_value() || dsn->empty()) {
    WARN("set metadata.dsn in test-config.toml to exercise the postgres backend");
    return;
  }
  RunPostgresCommitSerialization(*dsn);
}

TEST_CASE("a postgres session transaction stays on one connection under pool contention",
          "[metadata_store][metadata_store_contract_postgres]") {
  const std::optional<std::string> dsn = MetadataTestDsn();
  if (!dsn.has_value() || dsn->empty()) {
    WARN("set metadata.dsn in test-config.toml to exercise the postgres backend");
    return;
  }
  RunPostgresSessionTransactionPinning(*dsn);
}

TEST_CASE("the duckdb backend prepares each statement once",
          "[metadata_store][metadata_store_misc]") {
  RunStatementCacheIsUsed();
}

TEST_CASE("the batch listing answers a whole catalog in one round trip",
          "[metadata_store][metadata_store_registry]") {
  RunCatalogTreeFlattensTraversal();
}

TEST_CASE("both backends read the same rows",
          "[metadata_store][metadata_store_contract_postgres]") {
  const std::optional<std::string> dsn = MetadataTestDsn();
  if (!dsn.has_value() || dsn->empty()) {
    WARN("set metadata.dsn in test-config.toml to exercise the postgres backend");
    return;
  }
  RunBackendsReadTheSameRows(*dsn);
}

TEST_CASE("a statement that fails to prepare keeps the engine's sqlstate",
          "[metadata_store][metadata_store_misc]") {
  duckdb::DuckDB database(nullptr);
  duckdb::Connection connection(database);
  auto prepared = connection.Prepare("SELECT no_such_column FROM no_such_table");
  REQUIRE(::hyleon::common::Failed(prepared.get()));
  const ::hyleon::common::FailureReport report = ::hyleon::common::DescribeFailure(prepared.get());
  REQUIRE(!report.message.empty());
  REQUIRE((report.message != "unknown error"));
  REQUIRE(!report.sqlstate.empty());
  REQUIRE((report.sqlstate != ::hyleon::common::kInternalError));
}

TEST_CASE("the metadata schema carries the permission tables",
          "[metadata_store][metadata_store_misc]") {
  duckdb::DuckDB database(nullptr);
  duckdb::Connection connection(database);
  auto created = connection.Query(::hyleon::metadata::MetadataSchemaDdl(MetadataBackend::Duckdb));
  REQUIRE((created != nullptr));
  REQUIRE((!created->HasError()));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.tables WHERE table_name IN "
                  "('hyleon_role', 'hyleon_role_member', 'hyleon_privilege')") == 3));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.columns WHERE table_name = "
                  "'hyleon_role' AND column_name IN ('id', 'name', 'superuser', 'can_login', "
                  "'password_verifier', 'created_at', 'updated_at')") == 7));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.columns WHERE table_name = "
                  "'hyleon_role_member' AND column_name IN ('id', 'role_id', 'member_id', "
                  "'grantor_id')") == 4));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.columns WHERE table_name = "
                  "'hyleon_privilege' AND column_name IN ('object_type', 'object_id', 'role_id', "
                  "'privilege', 'grantor_id')") == 5));
  REQUIRE((Scalar(connection,
                  "SELECT count(*) FROM information_schema.columns WHERE "
                  "table_name IN ('hyleon_catalog', 'hyleon_schema', 'hyleon_table') "
                  "AND column_name = 'owner_id'") == 3));
}

TEST_CASE("the metadata schema carries the partition tables",
          "[metadata_store][metadata_store_misc]") {
  duckdb::DuckDB database(nullptr);
  duckdb::Connection connection(database);
  auto created = connection.Query(::hyleon::metadata::MetadataSchemaDdl(MetadataBackend::Duckdb));
  REQUIRE((created != nullptr));
  REQUIRE((!created->HasError()));
  auto count = connection.Query(
      "SELECT count(*) FROM information_schema.tables WHERE table_name IN "
      "('hyleon_partitioned_table', 'hyleon_partition')");
  REQUIRE((count != nullptr));
  REQUIRE((!count->HasError()));
  REQUIRE((count->Collection().GetValue(0, 0).GetValue<int64_t>() == 2));
}

TEST_CASE("a partition specification needs a table, a column and RANGE",
          "[metadata_store][metadata_store_misc][partition]") {
  auto store = ::hyleon::metadata::CreateMetadataStore(
      DuckdbConfigFor(ScratchDatabase("partition_spec_validation")));
  store->Initialize();
  ::hyleon::metadata::PartitionSpecInfo valid;
  valid.table_id = 1;
  valid.partition_column = "event_id";
  valid.partition_method = "RANGE";
  REQUIRE_NOTHROW(::hyleon::metadata::ValidatePartitionSpec(valid));

  ::hyleon::metadata::PartitionSpecInfo no_table = valid;
  no_table.table_id = 0;
  ::hyleon::metadata::PartitionSpecInfo no_column = valid;
  no_column.partition_column = "";
  ::hyleon::metadata::PartitionSpecInfo wrong_method = valid;
  wrong_method.partition_method = "HASH";
  for (const auto* invalid : {&no_table, &no_column, &wrong_method}) {
    REQUIRE_THROWS_AS(::hyleon::metadata::ValidatePartitionSpec(*invalid),
                      ::hyleon::metadata::MetadataError);
    REQUIRE_THROWS_AS(store->CreatePartitionSpec(*invalid), ::hyleon::metadata::MetadataError);
  }
  std::string message;
  try {
    store->CreatePartitionSpec(wrong_method);
  } catch (const ::hyleon::metadata::MetadataError& error) {
    message = error.what();
  }
  REQUIRE((message == "metadata: invalid partition specification"));
}

TEST_CASE("duckdb partition commits publish versions optimistically",
          "[metadata_store][metadata_store_misc][partition]") {
  auto store = ::hyleon::metadata::CreateMetadataStore(
      DuckdbConfigFor(ScratchDatabase("partition_commit_version")));
  store->Initialize();
  CatalogInfo catalog;
  REQUIRE((store->CreateCatalog("partition_commit", "/tmp/partition_commit", CatalogStorage::Local,
                                CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store->CreateSchema(catalog.id, "public", "/tmp/partition_commit/public", schema) ==
           WriteResult::Changed));
  TableInfo table;
  REQUIRE((store->CreateTable(schema.id, "events", "/tmp/partition_commit/public/events", "",
                              table) == WriteResult::Changed));
  ::hyleon::metadata::PartitionSpecInfo spec;
  spec.table_id = table.id;
  spec.partition_column = "event_id";
  spec.partition_method = "RANGE";
  REQUIRE((store->CreatePartitionSpec(spec) == WriteResult::Changed));
  ::hyleon::metadata::PartitionInfo partition;
  partition.table_id = table.id;
  partition.partition_name = "p0";
  partition.lower_bound = 0;
  partition.upper_bound = 100;
  partition.location = "/tmp/partition_commit/public/events/__partitions/p0";
  REQUIRE((store->AddPartition(partition) == WriteResult::Changed));
  REQUIRE((store->UpdatePartitionVersion(table.id, "p0", 1, 10, 2, 0) == WriteResult::Changed));
  REQUIRE((store->UpdatePartitionVersion(table.id, "p0", 2, 20, 3, 0) == WriteResult::Unchanged));
}

TEST_CASE("partition commit coordinator cleans orphan on version conflict",
          "[metadata_store][metadata_store_misc][partition]") {
  auto store = ::hyleon::metadata::CreateMetadataStore(
      DuckdbConfigFor(ScratchDatabase("partition_commit_coordinator")));
  store->Initialize();
  CatalogInfo catalog;
  REQUIRE((store->CreateCatalog("coordinator", "/tmp/coordinator", CatalogStorage::Local,
                                CatalogOwnership::Managed, "", catalog) == WriteResult::Changed));
  SchemaInfo schema;
  REQUIRE((store->CreateSchema(catalog.id, "public", "/tmp/coordinator/public", schema) ==
           WriteResult::Changed));
  TableInfo table;
  REQUIRE((store->CreateTable(schema.id, "events", "/tmp/coordinator/public/events", "", table) ==
           WriteResult::Changed));
  ::hyleon::metadata::PartitionSpecInfo spec;
  spec.table_id = table.id;
  spec.partition_column = "event_id";
  spec.partition_method = "RANGE";
  REQUIRE((store->CreatePartitionSpec(spec) == WriteResult::Changed));
  ::hyleon::metadata::PartitionInfo partition;
  partition.table_id = table.id;
  partition.partition_name = "p0";
  partition.lower_bound = 0;
  partition.upper_bound = 100;
  partition.location = "/tmp/coordinator/public/events/__partitions/p0";
  REQUIRE((store->AddPartition(partition) == WriteResult::Changed));
  REQUIRE((store->UpdatePartitionVersion(table.id, "p0", 1, 1, 1, 0) == WriteResult::Changed));

  bool cleaned = false;
  const ::hyleon::metadata::PartitionCommit commit{table.id, "p0", 2, 2, 1, 0};
  auto result = ::hyleon::metadata::CommitAndPublishPartition(
      *store, commit, [] { return true; }, [&] { cleaned = true; });
  REQUIRE(result.leaf_committed);
  REQUIRE(result.cleanup_attempted);
  REQUIRE(cleaned);
  REQUIRE((result.metadata_result == WriteResult::Unchanged));
}

TEST_CASE("initialize reports the previous schema version",
          "[metadata_store][metadata_store_registry]") {
  const auto path = ScratchDatabase("initialize_previous_version.duckdb");
  {
    auto store = ::hyleon::metadata::CreateMetadataStore(DuckdbConfigFor(path));
    REQUIRE((store->Initialize() == -1));
    REQUIRE((store->Initialize() == ::hyleon::metadata::kMetadataSchemaVersion));
  }
  RemoveScratchDatabase(path);
  {
    StaleSchemaRegistry stale;
    stale.path = ScratchPath("initialize_migration_version.duckdb");
    stale.WriteVersionTenLayout();
    {
      auto migrated = ::hyleon::metadata::CreateMetadataStore(DuckdbConfigFor(stale.path));
      REQUIRE((migrated->Initialize() == 10));
      REQUIRE((migrated->Initialize() == ::hyleon::metadata::kMetadataSchemaVersion));
    }
    RemoveScratchDatabase(stale.path);
  }
}
