#include "pgwire/catalog_compat.hpp"
#include "pg_compat_fixture.hpp"
#include "pgwire/catalog_display.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "catch.hpp"

#include "duckdb.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/pg_compat.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/security_observability.hpp"
#include "pgwire_test_support.hpp"

namespace {

using hyleon::pgwire::testing::CatalogCompatFixture;
using hyleon::pgwire::testing::CatalogSessionFixture;
using hyleon::pgwire::testing::Query;

void CheckRoleAndEncodingFunctions(duckdb::Connection& connection) {
  auto result = Query(connection, "SELECT pg_catalog.pg_get_userbyid(0)");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("hyleon")));

  result = Query(connection, "SELECT pg_catalog.pg_encoding_to_char(6)");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("UTF8")));

  // psql 18 schema-qualifies array_length in its \l query and calls
  // pg_partition_ancestors from its \d query.
  result = Query(connection, "SELECT pg_catalog.array_length([1, 2, 3], 1)");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("3")));
  result = Query(connection, "SELECT array_upper([1, 2], 1)");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("2")));
  result = Query(connection, "SELECT pg_catalog.pg_partition_ancestors('123')");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("123")));
}

void CheckCatalogSwitch(duckdb::Connection& connection) {
  Query(connection, "ATTACH ':memory:' AS catalog_compat_other");
  Query(connection, "USE catalog_compat_other");

  auto result = Query(connection, "SELECT pg_catalog.pg_get_userbyid(0)");
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("hyleon")));

  Query(connection, "CREATE TABLE catalog_compat_elsewhere(id INTEGER)");
  result = Query(connection,
                 "SELECT count(*) FROM information_schema.tables "
                 "WHERE table_name = 'catalog_compat_elsewhere'");
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("1")));
}

void CheckTypeAndCollationNames(duckdb::Connection& connection) {
  constexpr const char* kTypeNames =
      "SELECT 'x'::pg_catalog.text, 1::pg_catalog.int2, 'missing_relation'::pg_catalog.regclass, "
      "1::pg_catalog.regtype, 1::pg_catalog.regnamespace, 'missing_function'::pg_catalog.regproc, "
      "1::pg_catalog.oid";
  Query(connection, kTypeNames);

  Query(connection, "CREATE TABLE regclass_probe(id INTEGER)");
  auto result = Query(connection, "SELECT 'regclass_probe'::pg_catalog.regclass > 0");
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("true")));

  for (const char* const collation :
       {"SELECT 'abc' COLLATE pg_catalog.default", "SELECT 'abc' COLLATE pg_catalog.\"default\""}) {
    Query(connection, collation);
  }

  result = Query(connection, "SELECT count(*) FROM pg_catalog.generate_series(1, 3)");
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("3")));
}

void CheckColumnDataTypes(duckdb::Connection& connection) {
  Query(connection,
        "CREATE TABLE column_data_type_probe(payload BLOB, counter UBIGINT, level TINYINT, "
        "tags INTEGER[])");
  auto result = Query(connection,
                      "SELECT column_name, data_type FROM information_schema.columns "
                      "WHERE table_name = 'column_data_type_probe' ORDER BY ordinal_position");
  REQUIRE((result->RowCount() == 4));

  const std::array<std::string, 4> column_names = {"payload", "counter", "level", "tags"};
  const std::array<std::string, 4> data_types = {"bytea", "numeric", "smallint", "int4[]"};
  for (size_t index = 0; index < 4; index++) {
    REQUIRE((result->Collection().GetValue(0, index).ToString() == std::span(column_names)[index]));
    REQUIRE((result->Collection().GetValue(1, index).ToString() == std::span(data_types)[index]));
  }
}

void CheckColumnAttributeTypes(duckdb::Connection& connection) {
  Query(connection,
        "CREATE TABLE column_attribute_probe(flag BOOLEAN, counter INTEGER, note VARCHAR, "
        "amount DECIMAL(18, 3))");
  auto result = Query(connection,
                      "SELECT attname, atttypid, attlen, atttypmod FROM pg_catalog.pg_attribute "
                      "WHERE attrelid = (SELECT oid FROM pg_catalog.pg_class "
                      "WHERE relname = 'column_attribute_probe') ORDER BY attnum");
  REQUIRE((result->RowCount() == 4));

  const std::array<std::string, 4> column_names = {"flag", "counter", "note", "amount"};
  const std::array<std::string, 4> type_oids = {"16", "23", "1043", "1700"};
  const std::array<std::string, 4> type_lengths = {"1", "4", "-1", "-1"};
  const std::array<std::string, 4> type_modifiers = {"-1", "-1", "-1", "1179655"};
  for (size_t index = 0; index < 4; index++) {
    REQUIRE((result->Collection().GetValue(0, index).ToString() == column_names.at(index)));
    REQUIRE((result->Collection().GetValue(1, index).ToString() == type_oids.at(index)));
    REQUIRE((result->Collection().GetValue(2, index).ToString() == type_lengths.at(index)));
    REQUIRE((result->Collection().GetValue(3, index).ToString() == type_modifiers.at(index)));
  }
}

void CheckColumnAttributeFlags(duckdb::Connection& connection) {
  Query(connection,
        "CREATE TABLE column_attribute_flag_probe(flag BOOLEAN, counter BIGINT, note VARCHAR, "
        "amount DECIMAL(18, 3), tags INTEGER[])");
  auto result = Query(connection,
                      "SELECT attname, attndims, attbyval, attstorage, attalign "
                      "FROM pg_catalog.pg_attribute WHERE attrelid = (SELECT oid FROM "
                      "pg_catalog.pg_class WHERE relname = 'column_attribute_flag_probe') "
                      "ORDER BY attnum");
  REQUIRE((result->RowCount() == 5));

  const std::array<std::string, 5> column_names = {"flag", "counter", "note", "amount", "tags"};
  const std::array<std::string, 5> dimensions = {"0", "0", "0", "0", "1"};
  const std::array<std::string, 5> by_value = {"true", "true", "false", "false", "false"};
  const std::array<std::string, 5> storages = {"p", "p", "x", "m", "x"};
  const std::array<std::string, 5> alignments = {"c", "d", "i", "i", "i"};
  for (size_t index = 0; index < 5; index++) {
    REQUIRE((result->Collection().GetValue(0, index).ToString() == column_names.at(index)));
    REQUIRE((result->Collection().GetValue(1, index).ToString() == dimensions.at(index)));
    REQUIRE((result->Collection().GetValue(2, index).ToString() == by_value.at(index)));
    REQUIRE((result->Collection().GetValue(3, index).ToString() == storages.at(index)));
    REQUIRE((result->Collection().GetValue(4, index).ToString() == alignments.at(index)));
  }
}

void CheckTypeAttributes(duckdb::Connection& connection) {
  auto result = Query(connection,
                      "SELECT typname, typlen, typbyval, typalign, typstorage "
                      "FROM pg_catalog.pg_type WHERE oid IN (16, 20, 1043, 1700, 2950) "
                      "ORDER BY oid");
  REQUIRE((result->RowCount() == 5));

  const std::array<std::string, 5> type_names = {"bool", "int8", "varchar", "numeric", "uuid"};
  const std::array<std::string, 5> type_lengths = {"1", "8", "-1", "-1", "16"};
  const std::array<std::string, 5> by_value = {"true", "true", "false", "false", "false"};
  const std::array<std::string, 5> alignments = {"c", "d", "i", "i", "c"};
  const std::array<std::string, 5> storages = {"p", "p", "x", "m", "p"};
  for (size_t index = 0; index < 5; index++) {
    REQUIRE((result->Collection().GetValue(0, index).ToString() == type_names.at(index)));
    REQUIRE((result->Collection().GetValue(1, index).ToString() == type_lengths.at(index)));
    REQUIRE((result->Collection().GetValue(2, index).ToString() == by_value.at(index)));
    REQUIRE((result->Collection().GetValue(3, index).ToString() == alignments.at(index)));
    REQUIRE((result->Collection().GetValue(4, index).ToString() == storages.at(index)));
  }
}

void CheckFunctionSignature(duckdb::Connection& connection) {
  Query(connection, "CREATE MACRO catalog_signature_probe(first INTEGER, second VARCHAR) AS first");
  auto result = Query(connection,
                      "SELECT pg_catalog.pg_get_function_arguments(probe.oid) "
                      "FROM pg_catalog.pg_proc AS probe WHERE probe.proname = "
                      "'catalog_signature_probe'");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() ==
           std::string("first INTEGER, second VARCHAR")));

  result = Query(connection,
                 "SELECT DISTINCT pg_catalog.pg_get_function_result(probe.oid), "
                 "typeof(pg_catalog.pg_get_function_result(probe.oid)) "
                 "FROM pg_catalog.pg_proc AS probe WHERE probe.proname = 'sha256'");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("varchar")));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("VARCHAR")));
}

void CheckFormatType(duckdb::Connection& connection) {
  auto result = Query(connection,
                      "SELECT pg_catalog.format_type(23, -1) AS int4, "
                      "pg_catalog.format_type(1043, -1) AS varchar, "
                      "pg_catalog.format_type(16, -1) AS bool, "
                      "pg_catalog.format_type(1700, 1179655) AS numeric_mod, "
                      "pg_catalog.format_type(1007, -1) AS int4_array, "
                      "pg_catalog.format_type(1231, 327686) AS numeric_array_mod, "
                      "pg_catalog.format_type(1043, 14) AS varchar_mod, "
                      "pg_catalog.format_type(1015, 14) AS varchar_array_mod, "
                      "pg_catalog.format_type(1114, 3) AS timestamp_mod, "
                      "pg_catalog.format_type(1115, 3) AS timestamp_array_mod, "
                      "pg_catalog.format_type(21, -1) AS int2");
  REQUIRE((result->RowCount() == 1));

  const std::array<std::string, 11> expected = {
      "int4",        "varchar",       "bool",         "numeric(18,3)",  "int4[]", "numeric(5,2)[]",
      "varchar(10)", "varchar(10)[]", "timestamp(3)", "timestamp(3)[]", "int2"};
  for (size_t index = 0; index < expected.size(); index++) {
    REQUIRE((result->Collection().GetValue(index, 0).ToString() == expected.at(index)));
  }
}

void CheckConfiguredOwner(duckdb::Connection& connection) {
  std::string error;
  const bool configured =
      hyleon::pgwire::InstallCatalogCompatibility(connection, "psql_owner", error);
  INFO(error);
  REQUIRE(configured);

  auto result = Query(connection, "SELECT pg_catalog.pg_get_userbyid(0)");
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("psql_owner")));

  const bool fallback = hyleon::pgwire::InstallCatalogCompatibility(connection, "", error);
  INFO(error);
  REQUIRE(fallback);
  result = Query(connection, "SELECT pg_catalog.pg_get_userbyid(0)");
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("hyleon")));
}

hyleon::pgwire::RewriteScope DomainScope(hyleon::pgwire::DomainRegistry& registry,
                                         std::vector<hyleon::pgwire::DomainChange>& changes,
                                         std::string_view catalog) {
  hyleon::pgwire::RewriteScope scope{catalog};
  scope.domains = &registry;
  scope.domain_changes = &changes;
  return scope;
}

std::string RewriteDomainSql(std::string_view sql, const hyleon::pgwire::RewriteScope& scope) {
  return hyleon::pgwire::RewritePostgresSql(sql, scope);
}

void CheckDomainDefinitionIsStaged(hyleon::pgwire::DomainRegistry& registry,
                                   std::vector<hyleon::pgwire::DomainChange>& changes,
                                   const hyleon::pgwire::RewriteScope& scope) {
  REQUIRE(
      (RewriteDomainSql("CREATE DOMAIN posint AS integer CHECK (VALUE > 0)", scope) == "SELECT 1"));
  REQUIRE((changes.size() == 1));
  REQUIRE(!registry.Find("psql_domain", "posint").has_value());
  REQUIRE((RewriteDomainSql("ALTER TABLE events ADD COLUMN size posint", scope) ==
           "ALTER TABLE events ADD COLUMN size posint"));

  REQUIRE(!registry.Apply(changes.at(0)).has_value());
  changes.clear();
  REQUIRE((registry.Find("psql_domain", "posint") == std::optional<std::string>("integer")));
  REQUIRE((RewriteDomainSql("ALTER TABLE events ADD COLUMN size posint", scope) ==
           "ALTER TABLE events ADD COLUMN size integer"));
}

void CheckDomainIsCatalogLocal(hyleon::pgwire::DomainRegistry& registry,
                               std::vector<hyleon::pgwire::DomainChange>& changes) {
  const hyleon::pgwire::RewriteScope elsewhere = DomainScope(registry, changes, "another_catalog");
  REQUIRE((RewriteDomainSql("ALTER TABLE events ADD COLUMN size posint", elsewhere) ==
           "ALTER TABLE events ADD COLUMN size posint"));
}

void CheckDomainDropIsStaged(hyleon::pgwire::DomainRegistry& registry,
                             std::vector<hyleon::pgwire::DomainChange>& changes,
                             const hyleon::pgwire::RewriteScope& scope) {
  REQUIRE((RewriteDomainSql("DROP DOMAIN posint", scope) == "SELECT 1"));
  REQUIRE((changes.size() == 1));
  REQUIRE(changes.at(0).drop);
  REQUIRE(registry.Find("psql_domain", "posint").has_value());
  REQUIRE((registry.Apply(changes.at(0)) == std::optional<std::string>("integer")));
  changes.clear();
  REQUIRE(!registry.Find("psql_domain", "posint").has_value());
  REQUIRE((RewriteDomainSql("ALTER TABLE events ADD COLUMN size posint", scope) ==
           "ALTER TABLE events ADD COLUMN size posint"));
}

void CheckMissingDomainDropIsHarmless(hyleon::pgwire::DomainRegistry& registry,
                                      std::vector<hyleon::pgwire::DomainChange>& changes,
                                      const hyleon::pgwire::RewriteScope& scope) {
  REQUIRE((RewriteDomainSql("DROP DOMAIN IF EXISTS posint", scope) == "SELECT 1"));
  REQUIRE((changes.size() == 1));
  REQUIRE(!registry.Apply(changes.at(0)).has_value());
  changes.clear();
  REQUIRE((registry.Size() == 0));

  REQUIRE((RewriteDomainSql("DROP DOMAIN IF EXISTS posint", scope) == "SELECT 1"));
  changes.clear();
}

void CheckReplayedChangesAreRevertible(hyleon::pgwire::DomainRegistry& registry) {
  REQUIRE(!registry.Apply(hyleon::pgwire::DomainChange{"psql_domain", "posint", "integer", false})
               .has_value());
  const hyleon::pgwire::DomainChange revert{"psql_domain", "posint", "integer", false};
  registry.Revert(revert, std::nullopt);
  REQUIRE((registry.Size() == 0));
}

void CheckDomainTypes() {
  hyleon::pgwire::DomainRegistry registry;
  std::vector<hyleon::pgwire::DomainChange> changes;
  const hyleon::pgwire::RewriteScope scope = DomainScope(registry, changes, "psql_domain");

  CheckDomainDefinitionIsStaged(registry, changes, scope);
  CheckDomainIsCatalogLocal(registry, changes);
  CheckDomainDropIsStaged(registry, changes, scope);
  CheckMissingDomainDropIsHarmless(registry, changes, scope);
  CheckReplayedChangesAreRevertible(registry);
}

void CheckDomainRegistryBound() {
  hyleon::pgwire::DomainRegistry registry;
  const size_t overflow = 8;
  for (size_t index = 0; index < hyleon::pgwire::DomainRegistry::kMaxEntries + overflow; index++) {
    registry.Apply(hyleon::pgwire::DomainChange{"hyleon", "domain_" + std::to_string(index),
                                                "integer", false});
  }
  REQUIRE((registry.Size() == hyleon::pgwire::DomainRegistry::kMaxEntries));
  REQUIRE(!registry.Find("hyleon", "domain_0").has_value());
  REQUIRE(registry
              .Find("hyleon",
                    "domain_" +
                        std::to_string(hyleon::pgwire::DomainRegistry::kMaxEntries + overflow - 1))
              .has_value());
}

std::string Scalar(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  if (hyleon::pgwire::Failed(result.get()) || result->RowCount() == 0) {
    return {};
  }
  return result->Collection().GetValue(0, 0).ToString();
}

bool TableExists(duckdb::Connection& connection, const std::string& table) {
  return Scalar(connection,
                "SELECT count(*) FROM duckdb_tables() WHERE table_name = '" + table + "'") == "1";
}

std::string ColumnType(duckdb::Connection& connection, const std::string& table) {
  return Scalar(connection, "SELECT data_type FROM duckdb_columns() WHERE table_name = '" + table +
                                "' AND column_name = 'x'");
}

void RunDomainStatement(CatalogSessionFixture::Peer& peer, const std::string& sql,
                        bool expect_success) {
  peer.sink.Reset();
  peer.session->SimpleQuery(sql, peer.sink);
  INFO(sql);
  INFO(peer.sink.ErrorMessage());
  REQUIRE((peer.sink.ErrorSqlState().empty() == expect_success));
}

void CheckDomainSessionLifetime(CatalogSessionFixture& fixture) {
  auto& peer = fixture.Open("domain_lifetime");

  RunDomainStatement(peer, "BEGIN", true);
  RunDomainStatement(peer, "CREATE DOMAIN rolled_back_domain AS integer", true);
  RunDomainStatement(peer, "ROLLBACK", true);
  RunDomainStatement(peer, "CREATE TABLE domain_rollback_probe(x rolled_back_domain)", false);
  REQUIRE(!TableExists(fixture.connection, "domain_rollback_probe"));

  RunDomainStatement(peer, "CREATE DOMAIN kept_domain AS integer", true);
  RunDomainStatement(peer, "CREATE TABLE domain_kept_probe(x kept_domain)", true);
  REQUIRE(TableExists(fixture.connection, "domain_kept_probe"));
  REQUIRE((ColumnType(fixture.connection, "domain_kept_probe") == "INTEGER"));

  RunDomainStatement(peer, "DROP DOMAIN kept_domain", true);
  RunDomainStatement(peer, "CREATE TABLE domain_dropped_probe(x kept_domain)", false);
  REQUIRE(!TableExists(fixture.connection, "domain_dropped_probe"));

  hyleon::pgwire::ParseMessage unexecuted;
  unexecuted.name = "unexecuted_domain";
  unexecuted.sql = "CREATE DOMAIN unexecuted_domain AS integer";
  peer.sink.Reset();
  peer.session->Parse(unexecuted, peer.sink);
  REQUIRE(peer.sink.ErrorSqlState().empty());
  RunDomainStatement(peer, "CREATE TABLE domain_unexecuted_probe(x unexecuted_domain)", false);
  REQUIRE(!TableExists(fixture.connection, "domain_unexecuted_probe"));
}

void CheckDomainSessionIsolation(CatalogSessionFixture& fixture) {
  auto& declaring = fixture.Open("domain_isolation_declaring");
  RunDomainStatement(declaring, "CREATE DOMAIN isolated_domain AS bigint", true);

  auto& other = fixture.Open("domain_isolation_other");
  RunDomainStatement(other, "CREATE TABLE domain_isolation_probe(x isolated_domain)", false);
  REQUIRE(!TableExists(fixture.connection, "domain_isolation_probe"));

  RunDomainStatement(declaring, "CREATE TABLE domain_isolation_owner(x isolated_domain)", true);
  REQUIRE(TableExists(fixture.connection, "domain_isolation_owner"));
  REQUIRE((ColumnType(fixture.connection, "domain_isolation_owner") == "BIGINT"));
}

void CheckSerialAliasRejected(CatalogSessionFixture& fixture, CatalogSessionFixture::Peer& peer,
                              const std::string& alias) {
  const std::string table = "serial_" + alias;
  std::string create = "CREATE TABLE serial_";
  create += alias;
  create += " (id ";
  create += alias;
  create += ")";
  peer.sink.Reset();
  peer.session->SimpleQuery(create, peer.sink);
  INFO(create);
  INFO(peer.sink.ErrorMessage());
  REQUIRE((peer.sink.ErrorSqlState() == hyleon::pgwire::sqlstate::FEATURE_NOT_SUPPORTED));
  REQUIRE((peer.sink.ErrorMessage().find(alias) != std::string::npos));
  REQUIRE((peer.sink.ErrorMessage().find("CREATE SEQUENCE") != std::string::npos));
  REQUIRE((peer.sink.ErrorMessage().find("nextval") != std::string::npos));
  REQUIRE(!TableExists(fixture.connection, table));

  std::string alter = "ALTER TABLE serial_probe ADD COLUMN id_";
  alter += alias;
  alter += " ";
  alter += alias;
  peer.sink.Reset();
  peer.session->SimpleQuery(alter, peer.sink);
  INFO(alter);
  INFO(peer.sink.ErrorMessage());
  REQUIRE((peer.sink.ErrorSqlState() == hyleon::pgwire::sqlstate::FEATURE_NOT_SUPPORTED));
  REQUIRE((peer.sink.ErrorMessage().find(alias) != std::string::npos));
  REQUIRE((peer.sink.ErrorMessage().find("nextval") != std::string::npos));
  std::string count_query =
      "SELECT count(*) FROM duckdb_columns() WHERE table_name = 'serial_probe' AND column_name "
      "= 'id_";
  count_query += alias;
  count_query += "'";
  REQUIRE((Scalar(fixture.connection, count_query) == "0"));
}

void CheckSerialFamilyRejected(CatalogSessionFixture& fixture) {
  auto& peer = fixture.Open("serial_family");

  peer.sink.Reset();
  peer.session->SimpleQuery("CREATE TABLE serial_probe(id integer)", peer.sink);
  REQUIRE(peer.sink.ErrorSqlState().empty());
  REQUIRE(TableExists(fixture.connection, "serial_probe"));

  const std::array<std::string, 3> aliases = {"serial", "bigserial", "smallserial"};
  for (const std::string& alias : aliases) {
    CheckSerialAliasRejected(fixture, peer, alias);
  }

  const hyleon::pgwire::RewriteScope scope{"hyleon"};
  REQUIRE((hyleon::pgwire::RewritePostgresSql(
               "CREATE TABLE serial_rewrite_probe (a inet, b character varying)", scope) ==
           "CREATE TABLE serial_rewrite_probe (a varchar, b varchar varying)"));
}

}

namespace {

class FixtureDisplaySource : public hyleon::pgwire::CatalogDisplaySource {
public:
  static hyleon::pgwire::DatasetMeasurement DisplayMeasurement() {
    hyleon::pgwire::DatasetMeasurement measurement;
    measurement.available = true;
    measurement.row_count = 2;
    measurement.fragments = 1;
    measurement.bytes = 1024;
    measurement.dataset_version = "3";
    return measurement;
  }

  std::vector<hyleon::pgwire::RelationDisplay> ListRelations(
      [[maybe_unused]] duckdb::ClientContext& context) override {
    hyleon::pgwire::RelationDisplay database;
    database.object_type = "database";
    database.catalog_name = "hyleon_catalog";
    database.object_name = "hyleon_catalog";
    database.object_id = 2;
    database.location = "/tmp/hyleon_catalog";
    database.storage = "local";
    database.ownership = "managed";
    hyleon::pgwire::RelationDisplay row;
    row.object_type = "table";
    row.catalog_name = "hyleon_catalog";
    row.schema_name = "main";
    row.object_name = "display_probe";
    row.object_id = 1;
    row.location = "/tmp/hyleon_catalog/display_probe.lance";
    row.dataset_version = "3";
    return {database, row};
  }

  std::vector<hyleon::pgwire::TableColumnDisplay> ListDroppedTableColumns(
      [[maybe_unused]] duckdb::ClientContext& context) override {
    return {};
  }

  std::vector<hyleon::pgwire::ColumnStatisticDisplay> ListColumnStatistics(
      [[maybe_unused]] duckdb::ClientContext& context) override {
    hyleon::pgwire::ColumnStatisticDisplay row;
    row.catalog_name = "hyleon_catalog";
    row.schema_name = "main";
    row.table_name = "display_probe";
    row.column_name = "id";
    row.has_null_fraction = true;
    row.null_fraction = 0.0;
    row.has_distinct_count = true;
    row.distinct_count = 2.0;
    row.has_minimum = true;
    row.minimum = "1";
    row.has_maximum = true;
    row.maximum = "2";
    return {row};
  }

  hyleon::pgwire::DatasetMeasurement MeasureRelation(
      [[maybe_unused]] duckdb::ClientContext& context, int64_t relation_oid) override {
    return relation_oid == 1 ? DisplayMeasurement() : hyleon::pgwire::DatasetMeasurement();
  }

  hyleon::pgwire::DatasetMeasurement MeasureRelation(
      [[maybe_unused]] duckdb::ClientContext& context, const std::string& relation_name,
      [[maybe_unused]] const std::string& default_database) override {
    return relation_name == "main.display_probe" || relation_name == "display_probe"
               ? DisplayMeasurement()
               : hyleon::pgwire::DatasetMeasurement();
  }

  static std::vector<hyleon::pgwire::FragmentDisplay> DisplayFragments() {
    hyleon::pgwire::FragmentDisplay fragment;
    fragment.fragment_id = 1;
    fragment.num_rows = 2;
    fragment.disk_bytes = -1;
    return {fragment};
  }

  std::vector<hyleon::pgwire::FragmentDisplay> ListFragments(
      [[maybe_unused]] duckdb::ClientContext& context, int64_t relation_oid) override {
    return relation_oid == 1 ? DisplayFragments() : std::vector<hyleon::pgwire::FragmentDisplay>();
  }

  std::vector<hyleon::pgwire::FragmentDisplay> ListFragments(
      [[maybe_unused]] duckdb::ClientContext& context, const std::string& relation_name,
      [[maybe_unused]] const std::string& default_database) override {
    return relation_name == "main.display_probe" || relation_name == "display_probe"
               ? DisplayFragments()
               : std::vector<hyleon::pgwire::FragmentDisplay>();
  }

  int64_t MeasureTotalBytes([[maybe_unused]] duckdb::ClientContext& context,
                            int64_t relation_oid) override {
    return relation_oid == 1 ? 2048 : -1;
  }

  int64_t MeasureTotalBytes([[maybe_unused]] duckdb::ClientContext& context,
                            const std::string& relation_name,
                            [[maybe_unused]] const std::string& default_database) override {
    return relation_name == "main.display_probe" || relation_name == "display_probe" ? 2048 : -1;
  }

  int64_t MeasureReclaimableBytes([[maybe_unused]] duckdb::ClientContext& context,
                                  int64_t relation_oid) override {
    return relation_oid == 1 ? 1024 : -1;
  }

  int64_t MeasureReclaimableBytes([[maybe_unused]] duckdb::ClientContext& context,
                                  const std::string& relation_name,
                                  [[maybe_unused]] const std::string& default_database) override {
    return relation_name == "main.display_probe" || relation_name == "display_probe" ? 1024 : -1;
  }

  int64_t MeasureDatabaseBytes([[maybe_unused]] duckdb::ClientContext& context,
                               const std::string& database_name) override {
    return database_name == "hyleon_catalog" ? 4096 : 0;
  }

  std::string CreateTableSql([[maybe_unused]] duckdb::ClientContext& context,
                             const std::string& catalog, const std::string& schema,
                             const std::string& table) override {
    if (table != "display_probe") {
      return {};
    }
    return "CREATE TABLE " + catalog + "." + schema + "." + table + " (id BIGINT);";
  }
};

struct ScopedDisplaySource {
  ScopedDisplaySource() {
    hyleon::pgwire::SetCatalogDisplaySource(std::make_shared<FixtureDisplaySource>());
  }
  ~ScopedDisplaySource() {
    hyleon::pgwire::SetCatalogDisplaySource(nullptr);
  }
  ScopedDisplaySource(const ScopedDisplaySource&) = delete;
  ScopedDisplaySource& operator=(const ScopedDisplaySource&) = delete;
  ScopedDisplaySource(ScopedDisplaySource&&) = delete;
  ScopedDisplaySource& operator=(ScopedDisplaySource&&) = delete;
};

class RoleFixtureDisplaySource final : public FixtureDisplaySource {
public:
  std::vector<hyleon::pgwire::RelationDisplay> ListRelations(
      [[maybe_unused]] duckdb::ClientContext& context) override {
    auto relation = [](const char* type, const char* catalog, const char* schema, const char* name,
                       int64_t id, int64_t owner_id) {
      hyleon::pgwire::RelationDisplay row;
      row.object_type = type;
      row.catalog_name = catalog;
      row.schema_name = schema;
      row.object_name = name;
      row.object_id = id;
      row.owner_id = owner_id;
      return row;
    };
    return {relation("database", "hyleon_catalog", "", "hyleon_catalog", 2, 5),
            relation("database", "plain_catalog", "", "plain_catalog", 3, 5),
            relation("schema", "hyleon_catalog", "main", "main", 10, 5),
            relation("schema", "hyleon_catalog", "empty_s", "empty_s", 11, 5),
            relation("table", "hyleon_catalog", "main", "display_probe", 1, 5),
            relation("table", "hyleon_catalog", "empty_s", "noacl_t", 12, 5)};
  }

  std::vector<hyleon::pgwire::RoleDisplay> ListRoles(
      [[maybe_unused]] duckdb::ClientContext& context) override {
    auto role = [](int64_t id, const char* name, bool superuser, bool can_login) {
      hyleon::pgwire::RoleDisplay row;
      row.id = id;
      row.name = name;
      row.superuser = superuser;
      row.can_login = can_login;
      return row;
    };
    return {role(1, "hyleon", true, true),       role(2, "analyst", false, true),
            role(3, "writers", false, false),    role(4, "writer_svc", false, true),
            role(5, "table_owner", false, true), role(6, "nobody", false, true)};
  }

  std::vector<hyleon::pgwire::RoleMemberDisplay> ListRoleMembers(
      [[maybe_unused]] duckdb::ClientContext& context) override {
    return {{1, 3, 4, 1}};
  }

  std::vector<hyleon::pgwire::PrivilegeDisplay> ListObjectPrivileges(
      [[maybe_unused]] duckdb::ClientContext& context, const std::string& object_type,
      int64_t object_id) override {
    auto privilege = [&](int64_t role_id, const char* name, int64_t grantor_id) {
      hyleon::pgwire::PrivilegeDisplay row;
      row.object_type = object_type;
      row.object_id = object_id;
      row.role_id = role_id;
      row.privilege = name;
      row.grantor_id = grantor_id;
      return row;
    };
    if (object_type == "table" && object_id == 1) {
      return {privilege(2, "SELECT", 5), privilege(2, "INSERT", 5), privilege(3, "UPDATE", 5)};
    }
    if (object_type == "schema" && object_id == 10) {
      return {privilege(2, "USAGE", 5), privilege(3, "USAGE", 5)};
    }
    if (object_type == "catalog" && object_id == 2) {
      return {privilege(2, "CONNECT", 5), privilege(3, "CONNECT", 5)};
    }
    return {};
  }
};

struct ScopedRoleDisplaySource {
  ScopedRoleDisplaySource() {
    hyleon::pgwire::SetCatalogDisplaySource(std::make_shared<RoleFixtureDisplaySource>());
  }
  ~ScopedRoleDisplaySource() {
    hyleon::pgwire::SetCatalogDisplaySource(nullptr);
  }
  ScopedRoleDisplaySource(const ScopedRoleDisplaySource&) = delete;
  ScopedRoleDisplaySource& operator=(const ScopedRoleDisplaySource&) = delete;
  ScopedRoleDisplaySource(ScopedRoleDisplaySource&&) = delete;
  ScopedRoleDisplaySource& operator=(ScopedRoleDisplaySource&&) = delete;
};

std::string DisplayScalar(duckdb::Connection& connection, const std::string& sql) {
  auto result = Query(connection, sql);
  return result->Collection().GetValue(0, 0).ToString();
}

void CheckArrayTypeMapping(duckdb::Connection& connection) {
  Query(connection, "CREATE TABLE display_array_probe (embedding FLOAT[4])");
  auto result = Query(connection,
                      "SELECT column_name, data_type FROM information_schema.columns "
                      "WHERE table_name = 'display_array_probe' ORDER BY ordinal_position");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("embedding")));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("float4[]")));

  REQUIRE((DisplayScalar(connection, "SELECT pg_catalog.format_type(1021, -1)") ==
           std::string("float4[]")));
  result = Query(connection,
                 "SELECT atttypid, attlen, attndims FROM pg_catalog.pg_attribute WHERE attrelid = "
                 "(SELECT oid FROM pg_catalog.pg_class WHERE relname = 'display_array_probe') "
                 "ORDER BY attnum");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("1021")));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("-1")));
  REQUIRE((result->Collection().GetValue(2, 0).ToString() == std::string("1")));
  Query(connection, "DROP TABLE display_array_probe");

  Query(connection,
        "CREATE TABLE display_array_probe_decimal (amount DECIMAL(5, 2)[], doc JSON[])");
  result = Query(connection,
                 "SELECT column_name, data_type FROM information_schema.columns "
                 "WHERE table_name = 'display_array_probe_decimal' ORDER BY ordinal_position");
  REQUIRE((result->RowCount() == 2));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("amount")));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("numeric[]")));
  REQUIRE((result->Collection().GetValue(0, 1).ToString() == std::string("doc")));
  REQUIRE((result->Collection().GetValue(1, 1).ToString() == std::string("jsonb[]")));
  result = Query(connection,
                 "SELECT attname, atttypid, atttypmod, format_type(atttypid, atttypmod) FROM "
                 "pg_catalog.pg_attribute WHERE attrelid = (SELECT oid FROM pg_catalog.pg_class "
                 "WHERE relname = 'display_array_probe_decimal') ORDER BY attnum");
  REQUIRE((result->RowCount() == 2));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("amount")));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("1231")));
  REQUIRE((result->Collection().GetValue(2, 0).ToString() == std::string("327686")));
  REQUIRE((result->Collection().GetValue(3, 0).ToString() == std::string("numeric(5,2)[]")));
  REQUIRE((result->Collection().GetValue(0, 1).ToString() == std::string("doc")));
  REQUIRE((result->Collection().GetValue(1, 1).ToString() == std::string("3807")));
  REQUIRE((result->Collection().GetValue(2, 1).ToString() == std::string("-1")));
  REQUIRE((result->Collection().GetValue(3, 1).ToString() == std::string("jsonb[]")));
  Query(connection, "DROP TABLE display_array_probe_decimal");

  Query(connection, "CREATE TABLE display_array_probe_fixed (amount DECIMAL(6, 3)[2])");
  result = Query(connection,
                 "SELECT attname, atttypid, atttypmod, format_type(atttypid, atttypmod) FROM "
                 "pg_catalog.pg_attribute WHERE attrelid = (SELECT oid FROM pg_catalog.pg_class "
                 "WHERE relname = 'display_array_probe_fixed') ORDER BY attnum");
  REQUIRE((result->RowCount() == 1));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("amount")));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("1231")));
  REQUIRE((result->Collection().GetValue(2, 0).ToString() == std::string("393223")));
  REQUIRE((result->Collection().GetValue(3, 0).ToString() == std::string("numeric(6,3)[]")));
  Query(connection, "DROP TABLE display_array_probe_fixed");
}

void CheckFormatTypeTypemodDecorations(duckdb::Connection& connection) {
  // Only the types whose typemod has a PostgreSQL decoration print one. A
  // packed (precision, scale) typemod is the numeric layout, so numeric[] is
  // the only array whose modifier follows it; every other array type either
  // has no typemod or one with a different meaning, and prints bare.
  auto result = Query(connection,
                      "SELECT pg_catalog.format_type(1007, 8) AS int4_mod, "
                      "pg_catalog.format_type(1016, 8) AS int8_mod, "
                      "pg_catalog.format_type(1021, 8) AS float4_mod, "
                      "pg_catalog.format_type(1000, 8) AS bool_mod, "
                      "pg_catalog.format_type(1015, 14) AS varchar_mod, "
                      "pg_catalog.format_type(1183, 3) AS time_mod, "
                      "pg_catalog.format_type(1270, 3) AS timetz_mod, "
                      "pg_catalog.format_type(1185, 3) AS timestamptz_mod, "
                      "pg_catalog.format_type(1115, 3) AS timestamp_mod, "
                      "pg_catalog.format_type(1231, 327686) AS numeric_array_mod, "
                      "pg_catalog.format_type(1007, -1) AS int4_array, "
                      "pg_catalog.format_type(1700, 1179655) AS numeric_mod");
  const std::array<std::string, 12> expected = {
      "int4[]",         "int8[]",         "float4[]",    "bool[]",
      "varchar(10)[]",  "time(3)[]",      "timetz(3)[]", "timestamptz(3)[]",
      "timestamp(3)[]", "numeric(5,2)[]", "int4[]",      "numeric(18,3)"};
  for (size_t index = 0; index < expected.size(); index++) {
    REQUIRE((result->Collection().GetValue(static_cast<idx_t>(index), 0).ToString() ==
             expected.at(index)));
  }
}

void CheckDisplayCatalog(duckdb::Connection& connection) {
  Query(connection, "ATTACH ':memory:' AS hyleon_catalog");
  Query(connection, "CREATE TABLE hyleon_catalog.main.display_probe (id BIGINT)");
  Query(connection, "USE hyleon_catalog");
  {
    ScopedDisplaySource const source;
    auto result = Query(connection,
                        "SELECT object_type, catalog_name, schema_name, object_name, object_id, "
                        "state, location FROM pg_catalog.pg_relations WHERE object_type = 'table' "
                        "ORDER BY object_type");
    REQUIRE((result->RowCount() == 1));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("table")));
    REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("hyleon_catalog")));
    REQUIRE((result->Collection().GetValue(2, 0).ToString() == std::string("main")));
    REQUIRE((result->Collection().GetValue(3, 0).ToString() == std::string("display_probe")));
    REQUIRE((result->Collection().GetValue(4, 0).ToString() == std::string("1")));
    REQUIRE((result->Collection().GetValue(5, 0).ToString() == std::string("live")));

    REQUIRE((DisplayScalar(connection, "SELECT pg_relation_size('display_probe'::regclass)") ==
             std::string("1024")));
    REQUIRE(
        (DisplayScalar(connection, "SELECT pg_total_relation_size('display_probe'::regclass)") ==
         std::string("2048")));
    REQUIRE((DisplayScalar(connection, "SELECT pg_reclaimable_bytes('display_probe'::regclass)") ==
             std::string("1024")));
    REQUIRE((DisplayScalar(connection, "SELECT pg_database_size('hyleon_catalog')") ==
             std::string("4096")));
    REQUIRE((DisplayScalar(connection,
                           "SELECT disk_bytes FROM pg_catalog.pg_class WHERE relname = "
                           "'display_probe'") == std::string("1024")));
    REQUIRE((DisplayScalar(connection,
                           "SELECT fragments_json FROM pg_catalog.pg_class WHERE relname = "
                           "'display_probe'") ==
             std::string(R"([{"fragment_id":1,"num_rows":2,"disk_bytes":null}])")));
    auto missing_fragments =
        Query(connection, "SELECT __hyleon_relation_fragments_json(999999, current_database())");
    REQUIRE((missing_fragments->RowCount() == 1));
    REQUIRE(missing_fragments->Collection().GetValue(0, 0).IsNull());

    constexpr auto kNullRelationArguments = std::to_array<const char*>({
        "SELECT __hyleon_relation_size_bytes(NULL, current_database())",
        "SELECT __hyleon_relation_total_bytes(NULL, current_database())",
        "SELECT __hyleon_relation_reclaimable_bytes(NULL, current_database())",
        "SELECT __hyleon_relation_index_bytes(NULL, current_database())",
        "SELECT __hyleon_relation_rows(NULL, current_database())",
        "SELECT __hyleon_relation_fragments(NULL, current_database())",
        "SELECT __hyleon_relation_version(NULL, current_database())",
        "SELECT __hyleon_relation_fragments_json(NULL, current_database())",
        "SELECT __hyleon_database_size_bytes(NULL)",
    });
    for (const char* const sql : kNullRelationArguments) {
      INFO(sql);
      auto null_argument = Query(connection, sql);
      REQUIRE((null_argument->RowCount() == 1));
      REQUIRE(null_argument->Collection().GetValue(0, 0).IsNull());
    }
    result = Query(connection,
                   "SELECT __hyleon_relation_rows(rel, current_database()) "
                   "FROM (VALUES (CAST(NULL AS BIGINT)), (1::BIGINT)) AS probe(rel)");
    REQUIRE((result->RowCount() == 2));
    REQUIRE(result->Collection().GetValue(0, 0).IsNull());
    REQUIRE((result->Collection().GetValue(0, 1).ToString() == std::string("2")));

    result = Query(connection,
                   "SELECT schemaname, tablename, attname, null_frac, n_distinct, min_value, "
                   "max_value FROM pg_catalog.pg_stats");
    REQUIRE((result->RowCount() == 0));

    result = Query(connection, "SHOW CREATE TABLE hyleon_catalog.main.display_probe");
    REQUIRE((result->RowCount() == 1));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("display_probe")));
    REQUIRE((result->Collection().GetValue(1, 0).ToString().find("CREATE TABLE") == 0));

    result = Query(connection, "SHOW TABLES FROM hyleon_catalog.main");
    REQUIRE((result->RowCount() == 1));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("display_probe")));
    REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("live")));
  }
  Query(connection, "DROP TABLE hyleon_catalog.main.display_probe");
  Query(connection, "USE memory");
  Query(connection, "DETACH hyleon_catalog");
}

void CheckRegtypeResolvesLikePgType(duckdb::Connection& connection) {
  auto result = Query(connection,
                      "SELECT typname, oid FROM pg_catalog.pg_type WHERE oid IS NOT NULL "
                      "ORDER BY oid");
  REQUIRE((result->RowCount() > 0));
  for (duckdb::idx_t row = 0; row < result->RowCount(); row++) {
    const std::string typname = result->Collection().GetValue(0, row).ToString();
    const std::string oid = result->Collection().GetValue(1, row).ToString();
    INFO("type name: " << typname);
    REQUIRE((DisplayScalar(connection, "SELECT '" + typname + "'::pg_catalog.regtype") == oid));
  }
  REQUIRE((DisplayScalar(connection, "SELECT 'int4'::pg_catalog.regtype") == std::string("23")));
  REQUIRE(
      (DisplayScalar(connection, "SELECT 'numeric'::pg_catalog.regtype") == std::string("1700")));
  REQUIRE((DisplayScalar(connection, "SELECT 'integer'::pg_catalog.regtype") == std::string("23")));
  REQUIRE((DisplayScalar(connection, "SELECT 'text'::pg_catalog.regtype") == std::string("1043")));
  REQUIRE((DisplayScalar(connection, "SELECT '23'::pg_catalog.regtype") == std::string("23")));
  REQUIRE((DisplayScalar(connection, "SELECT '1700'::pg_catalog.regtype") == std::string("1700")));
  REQUIRE(
      (DisplayScalar(connection, "SELECT '16384'::pg_catalog.regclass") == std::string("16384")));
  REQUIRE((DisplayScalar(connection, "SELECT '1255'::pg_catalog.regproc") == std::string("1255")));
  REQUIRE(
      (DisplayScalar(connection, "SELECT '1255'::pg_catalog.regprocedure") == std::string("1255")));
  REQUIRE((DisplayScalar(connection, "SELECT '11'::pg_catalog.regnamespace") == std::string("11")));
  const auto missing = Query(connection, "SELECT 'missing_type'::pg_catalog.regtype");
  REQUIRE((missing->Collection().GetValue(0, 0).IsNull()));

  Query(connection, "CREATE TABLE regtype_probe(id INTEGER, label VARCHAR)");
  result = Query(connection,
                 "SELECT attname, atttypid = 'int4'::pg_catalog.regtype, "
                 "atttypid = 'varchar'::pg_catalog.regtype FROM pg_catalog.pg_attribute "
                 "WHERE attrelid = (SELECT oid FROM pg_catalog.pg_class "
                 "WHERE relname = 'regtype_probe') ORDER BY attnum");
  REQUIRE((result->RowCount() == 2));
  REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("true")));
  REQUIRE((result->Collection().GetValue(2, 1).ToString() == std::string("true")));
  Query(connection, "DROP TABLE regtype_probe");
}

void RequireColumnNames(duckdb::Connection& connection, const std::string& sql,
                        const std::vector<std::string>& expected) {
  auto result = Query(connection, sql);
  REQUIRE((result->ColumnCount() == expected.size()));
  const auto& names = result->GetNames();
  for (size_t index = 0; index < expected.size(); index++) {
    INFO(index);
    REQUIRE((names[index].GetIdentifierName() == expected[index]));
  }
}

void CheckRoleCatalogAndPrivileges(duckdb::Connection& connection) {
  Query(connection, "ATTACH ':memory:' AS hyleon_catalog");
  Query(connection, "USE hyleon_catalog");
  Query(connection, "CREATE TABLE main.display_probe (id BIGINT)");
  Query(connection, "CREATE SCHEMA empty_s");
  Query(connection, "CREATE TABLE empty_s.noacl_t (id BIGINT)");
  {
    ScopedRoleDisplaySource const source;
    Query(connection, "CREATE OR REPLACE TEMPORARY MACRO current_user() AS 'analyst'");

    RequireColumnNames(connection, "SELECT * FROM pg_catalog.pg_roles LIMIT 0",
                       {"oid", "rolname", "rolsuper", "rolinherit", "rolcreaterole", "rolcreatedb",
                        "rolcanlogin", "rolreplication", "rolconnlimit", "rolpassword",
                        "rolvaliduntil", "rolbypassrls", "rolconfig"});
    RequireColumnNames(connection, "SELECT * FROM pg_catalog.pg_user LIMIT 0",
                       {"usename", "usesysid", "usecreatedb", "usesuper", "userepl", "usebypassrls",
                        "passwd", "valuntil", "useconfig"});
    RequireColumnNames(connection, "SELECT * FROM pg_catalog.pg_group LIMIT 0",
                       {"groname", "grosysid", "grolist"});
    RequireColumnNames(
        connection, "SELECT * FROM pg_catalog.pg_auth_members LIMIT 0",
        {"oid", "roleid", "member", "grantor", "admin_option", "inherit_option", "set_option"});

    auto result = Query(connection,
                        "SELECT oid, rolname, rolsuper, rolinherit, rolcreaterole, rolcreatedb, "
                        "rolcanlogin, rolreplication, rolconnlimit, rolpassword, "
                        "rolvaliduntil IS NULL, rolbypassrls, rolconfig IS NULL "
                        "FROM pg_catalog.pg_roles ORDER BY oid");
    REQUIRE((result->RowCount() == 6));
    const std::array<std::string, 13> owner = {"1",     "hyleon", "true",  "true", "false",
                                               "false", "true",   "false", "-1",   "********",
                                               "true",  "false",  "true"};
    for (size_t index = 0; index < owner.size(); index++) {
      REQUIRE((result->Collection().GetValue(index, 0).ToString() == owner[index]));
    }
    REQUIRE((result->Collection().GetValue(1, 2).ToString() == std::string("writers")));
    REQUIRE((result->Collection().GetValue(6, 2).ToString() == std::string("false")));
    REQUIRE((result->Collection().GetValue(9, 2).ToString() == std::string("********")));

    result = Query(connection,
                   "SELECT usename, usesysid, usecreatedb, usesuper, userepl, usebypassrls, "
                   "passwd, valuntil IS NULL, useconfig IS NULL FROM pg_catalog.pg_user "
                   "ORDER BY usesysid");
    REQUIRE((result->RowCount() == 5));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("hyleon")));
    REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("1")));
    REQUIRE((result->Collection().GetValue(6, 0).ToString() == std::string("********")));
    REQUIRE((result->Collection().GetValue(0, 1).ToString() == std::string("analyst")));
    for (duckdb::idx_t row = 0; row < result->RowCount(); row++) {
      REQUIRE((result->Collection().GetValue(0, row).ToString() != std::string("writers")));
    }

    result = Query(connection,
                   "SELECT groname, grosysid, COALESCE(array_to_string(grolist, ','), '<null>') "
                   "FROM pg_catalog.pg_group ORDER BY grosysid");
    REQUIRE((result->RowCount() == 1));
    REQUIRE((result->Collection().GetValue(0, 0).ToString() == std::string("writers")));
    REQUIRE((result->Collection().GetValue(1, 0).ToString() == std::string("3")));
    REQUIRE((result->Collection().GetValue(2, 0).ToString() == std::string("4")));

    result = Query(connection,
                   "SELECT oid, roleid, member, grantor, admin_option, inherit_option, "
                   "set_option FROM pg_catalog.pg_auth_members ORDER BY oid");
    REQUIRE((result->RowCount() == 1));
    const std::array<std::string, 7> membership = {"1", "3", "4", "1", "false", "true", "false"};
    for (size_t index = 0; index < membership.size(); index++) {
      REQUIRE((result->Collection().GetValue(index, 0).ToString() == membership[index]));
    }

    REQUIRE((DisplayScalar(connection,
                           "SELECT pg_catalog.pg_get_userbyid(0) || '|' || "
                           "pg_catalog.pg_get_userbyid(5) || '|' || "
                           "CAST(pg_catalog.pg_get_userbyid(999) IS NULL AS VARCHAR)") ==
             std::string("hyleon|table_owner|true")));

    REQUIRE((DisplayScalar(connection,
                           "SELECT relowner::VARCHAR || '|' || "
                           "COALESCE(array_to_string(relacl, ','), '<null>') "
                           "FROM pg_catalog.pg_class WHERE relname = 'display_probe'") ==
             std::string("5|table_owner=arwdD/table_owner,analyst=ar/table_owner,"
                         "writers=w/table_owner")));
    REQUIRE((DisplayScalar(connection,
                           "SELECT relowner::VARCHAR || '|' || "
                           "COALESCE(array_to_string(relacl, ','), '<null>') "
                           "FROM pg_catalog.pg_class WHERE relname = 'noacl_t'") ==
             std::string("5|<null>")));
    REQUIRE((DisplayScalar(connection,
                           "SELECT nspowner::VARCHAR || '|' || "
                           "COALESCE(array_to_string(nspacl, ','), '<null>') "
                           "FROM pg_catalog.pg_namespace WHERE nspname = 'main'") ==
             std::string("5|table_owner=UC/table_owner,analyst=U/table_owner,"
                         "writers=U/table_owner")));
    REQUIRE((DisplayScalar(connection,
                           "SELECT nspowner::VARCHAR || '|' || "
                           "COALESCE(array_to_string(nspacl, ','), '<null>') "
                           "FROM pg_catalog.pg_namespace WHERE nspname = 'empty_s'") ==
             std::string("5|<null>")));
    REQUIRE((DisplayScalar(connection,
                           "SELECT datdba::VARCHAR || '|' || "
                           "COALESCE(array_to_string(datacl, ','), '<null>') "
                           "FROM pg_catalog.pg_database WHERE datname = 'hyleon_catalog'") ==
             std::string("5|table_owner=Cc/table_owner,analyst=c/table_owner,"
                         "writers=c/table_owner")));
    REQUIRE((DisplayScalar(connection,
                           "SELECT datdba::VARCHAR || '|' || "
                           "COALESCE(array_to_string(datacl, ','), '<null>') "
                           "FROM pg_catalog.pg_database WHERE datname = 'plain_catalog'") ==
             std::string("5|<null>")));
    REQUIRE((DisplayScalar(connection,
                           "SELECT count(*) FROM pg_catalog.pg_attribute "
                           "WHERE attrelid = (SELECT oid FROM pg_catalog.pg_class "
                           "WHERE relname = 'display_probe') AND attacl IS NOT NULL") ==
             std::string("0")));

    auto require_privilege = [&](const std::string& sql, const std::string& expected) {
      INFO(sql);
      REQUIRE((DisplayScalar(connection, sql) == expected));
    };
    require_privilege(
        "SELECT pg_catalog.has_table_privilege('hyleon', 'main.display_probe', "
        "'SELECT')",
        "true");
    require_privilege("SELECT has_table_privilege('hyleon', 'empty_s.noacl_t', 'TRUNCATE')",
                      "true");
    require_privilege("SELECT pg_catalog.has_schema_privilege('hyleon', 'empty_s', 'CREATE')",
                      "true");
    require_privilege(
        "SELECT pg_catalog.has_database_privilege('hyleon', 'plain_catalog', 'CREATE')", "true");
    require_privilege(
        "SELECT pg_catalog.has_table_privilege('table_owner', 'empty_s.noacl_t', 'DELETE')",
        "true");
    require_privilege("SELECT pg_catalog.has_schema_privilege('table_owner', 'empty_s', 'CREATE')",
                      "true");
    require_privilege(
        "SELECT pg_catalog.has_database_privilege('table_owner', 'plain_catalog', 'CREATE')",
        "true");
    require_privilege(
        "SELECT pg_catalog.has_table_privilege('analyst', 'main.display_probe', 'SELECT')", "true");
    require_privilege(
        "SELECT pg_catalog.has_table_privilege('analyst', 'main.display_probe', 'INSERT')", "true");
    require_privilege(
        "SELECT pg_catalog.has_table_privilege('analyst', 'main.display_probe', 'UPDATE')",
        "false");
    require_privilege("SELECT pg_catalog.has_schema_privilege('analyst', 'main', 'USAGE')", "true");
    require_privilege("SELECT pg_catalog.has_schema_privilege('analyst', 'main', 'CREATE')",
                      "false");
    require_privilege(
        "SELECT pg_catalog.has_database_privilege('analyst', 'hyleon_catalog', 'CONNECT')", "true");
    require_privilege(
        "SELECT pg_catalog.has_database_privilege('analyst', 'hyleon_catalog', 'CREATE')", "false");
    require_privilege(
        "SELECT pg_catalog.has_table_privilege('writer_svc', 'main.display_probe', 'UPDATE')",
        "true");
    require_privilege(
        "SELECT pg_catalog.has_table_privilege('writer_svc', 'main.display_probe', 'SELECT')",
        "false");
    require_privilege("SELECT pg_catalog.has_schema_privilege('writer_svc', 'main', 'USAGE')",
                      "true");
    require_privilege("SELECT pg_catalog.has_schema_privilege('writer_svc', 'main', 'CREATE')",
                      "false");
    require_privilege(
        "SELECT pg_catalog.has_database_privilege('writer_svc', 'hyleon_catalog', 'CONNECT')",
        "true");
    require_privilege(
        "SELECT pg_catalog.has_database_privilege('writer_svc', 'hyleon_catalog', 'CREATE')",
        "false");
    require_privilege(
        "SELECT pg_catalog.has_table_privilege('nobody', 'main.display_probe', 'SELECT')", "false");
    require_privilege("SELECT pg_catalog.has_schema_privilege('nobody', 'main', 'USAGE')", "false");
    require_privilege(
        "SELECT pg_catalog.has_database_privilege('nobody', 'hyleon_catalog', 'CONNECT')", "false");
    require_privilege("SELECT pg_catalog.has_table_privilege(2, 1, 'SELECT')", "true");
    require_privilege("SELECT pg_catalog.has_table_privilege('analyst', 1, 'INSERT')", "true");
    require_privilege("SELECT pg_catalog.has_schema_privilege(2, 10, 'USAGE')", "true");
    require_privilege("SELECT pg_catalog.has_database_privilege(2, 2, 'CONNECT')", "true");
    const std::string main_oid = DisplayScalar(
        connection, "SELECT oid::VARCHAR FROM pg_catalog.pg_namespace WHERE nspname = 'main'");
    require_privilege("SELECT pg_catalog.has_schema_privilege(2, " + main_oid + ", 'USAGE')",
                      "true");

    require_privilege("SELECT has_table_privilege('main.display_probe', 'SELECT')", "true");
    require_privilege("SELECT has_table_privilege('main.display_probe', 'DELETE')", "false");
    require_privilege("SELECT has_schema_privilege('main', 'USAGE')", "true");
    require_privilege("SELECT has_database_privilege('hyleon_catalog', 'CONNECT')", "true");
  }
  Query(connection, "DROP TABLE main.display_probe");
  Query(connection, "DROP TABLE empty_s.noacl_t");
  Query(connection, "DROP SCHEMA empty_s");
  Query(connection, "USE memory");
  Query(connection, "DETACH hyleon_catalog");
}

void CheckSecurityMetrics(duckdb::Connection& connection) {
  struct ScopedSecurityMetricsReset {
    ScopedSecurityMetricsReset() {
      hyleon::pgwire::ResetSecurityObservabilityForTests();
    }
    ~ScopedSecurityMetricsReset() {
      hyleon::pgwire::ResetSecurityObservabilityForTests();
    }
  } const reset;
  hyleon::pgwire::RecordAuthSuccess();
  hyleon::pgwire::RecordAuthFailure();
  hyleon::pgwire::RecordAuthorizationDenial();
  hyleon::pgwire::RecordAclQuerySeconds(0.5);
  hyleon::pgwire::RecordConnectionOpen("metrics_role");
  hyleon::pgwire::SetSecurityCountsProvider([] { return hyleon::pgwire::SecurityCounts{2, 3, 4}; });
  auto described = Query(connection, "DESCRIBE SELECT * FROM pg_catalog.hyleon_security_metrics()");
  REQUIRE((described->RowCount() == 4));
  const std::array<std::string, 4> columns = {"metric", "kind", "value", "details"};
  for (std::size_t index = 0; index < columns.size(); index++) {
    REQUIRE((described->Collection().GetValue(0, index).ToString() == columns[index]));
  }
  auto result = Query(connection,
                      "SELECT metric, kind, value, details FROM "
                      "pg_catalog.hyleon_security_metrics() ORDER BY metric, details");
  bool saw_auth_successes = false;
  bool saw_auth_failures = false;
  bool saw_denials = false;
  bool saw_roles = false;
  bool saw_role_members = false;
  bool saw_privileges = false;
  bool saw_acl = false;
  bool saw_connection = false;
  for (duckdb::idx_t row = 0; row < result->RowCount(); row++) {
    const std::string metric = result->Collection().GetValue(0, row).ToString();
    const std::string kind = result->Collection().GetValue(1, row).ToString();
    const double value = result->Collection().GetValue(2, row).GetValue<double>();
    const std::string details = result->Collection().GetValue(3, row).ToString();
    if (metric == "auth_successes") {
      saw_auth_successes = kind == "counter" && value == 1.0;
    } else if (metric == "auth_failures") {
      saw_auth_failures = kind == "counter" && value == 1.0;
    } else if (metric == "authorization_denials") {
      saw_denials = kind == "counter" && value == 1.0;
    } else if (metric == "roles") {
      saw_roles = kind == "gauge" && value == 2.0;
    } else if (metric == "role_members") {
      saw_role_members = kind == "gauge" && value == 3.0;
    } else if (metric == "privileges") {
      saw_privileges = kind == "gauge" && value == 4.0;
    } else if (metric == "acl_query_seconds") {
      saw_acl =
          kind == "histogram" && value == 0.5 && details.find("\"count\":1") != std::string::npos;
    } else if (metric == "connections_by_role") {
      saw_connection = kind == "gauge" && value == 1.0 &&
                       details.find("\"role\":\"metrics_role\"") != std::string::npos;
    }
  }
  REQUIRE(saw_auth_successes);
  REQUIRE(saw_auth_failures);
  REQUIRE(saw_denials);
  REQUIRE(saw_roles);
  REQUIRE(saw_role_members);
  REQUIRE(saw_privileges);
  REQUIRE(saw_acl);
  REQUIRE(saw_connection);
}

}

struct CatalogCheck {
  const char* name;
  void (*run)(duckdb::Connection&);
};

constexpr auto kCatalogChecks = std::to_array<CatalogCheck>({
    {"pg_get_userbyid and the encoding functions", CheckRoleAndEncodingFunctions},
    {"a session switched to another catalog", CheckCatalogSwitch},
    {"the type and collation names psql reads", CheckTypeAndCollationNames},
    {"the column data types information_schema reports", CheckColumnDataTypes},
    {"the column attribute types pg_attribute reports", CheckColumnAttributeTypes},
    {"the column attribute flags pg_attribute reports", CheckColumnAttributeFlags},
    {"the type attribute flags pg_type reports", CheckTypeAttributes},
    {"a regtype literal resolves to the oid pg_type reports", CheckRegtypeResolvesLikePgType},
    {"the function signature text pg_proc reports", CheckFunctionSignature},
    {"the type names format_type reports", CheckFormatType},
    {"the typemod decorations format_type adds", CheckFormatTypeTypemodDecorations},
    {"the owner a deployment configures", CheckConfiguredOwner},
    {"a FLOAT[4] column maps to float4[]", CheckArrayTypeMapping},
    {"the pg_catalog display contract", CheckDisplayCatalog},
    {"the security metrics table function", CheckSecurityMetrics},
});

std::string RewriteCopyDefault(std::string_view sql) {
  return hyleon::pgwire::RewritePostgresSql(sql, hyleon::pgwire::RewriteScope{"hyleon"});
}

void CheckCopyHeaderDefault() {
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' (FORMAT csv)") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT csv, HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv'") ==
           "COPY t FROM '/tmp/x.csv' (HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv.gz' (FORMAT csv)") ==
           "COPY t FROM '/tmp/x.csv.gz' (FORMAT csv, HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t TO '/tmp/x.csv' (FORMAT csv)") ==
           "COPY t TO '/tmp/x.csv' (FORMAT csv, HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t (a, b) FROM '/tmp/x.csv' (FORMAT csv)") ==
           "COPY t (a, b) FROM '/tmp/x.csv' (FORMAT csv, HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' (FORMAT csv, HEADER true)") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT csv, HEADER true)"));
  REQUIRE((RewriteCopyDefault("COPY t TO '/tmp/x.csv' (FORMAT csv, HEADER false)") ==
           "COPY t TO '/tmp/x.csv' (FORMAT csv, HEADER false)"));
}

void CheckCopyFormatsAndModes() {
  REQUIRE((RewriteCopyDefault("COPY t TO '/tmp/x.lance' (FORMAT lance, mode 'overwrite')") ==
           "COPY t TO '/tmp/x.lance' (FORMAT lance, mode 'overwrite')"));
  REQUIRE((RewriteCopyDefault("COPY t TO '/tmp/x.lance' (mode 'overwrite')") ==
           "COPY t TO '/tmp/x.lance' (mode 'overwrite')"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.bin' (FORMAT binary)") ==
           "COPY t FROM '/tmp/x.bin' (FORMAT binary)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.json' (FORMAT json)") ==
           "COPY t FROM '/tmp/x.json' (FORMAT json)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' CSV") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT 'csv', HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' CSV DELIMITER ';'") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT 'csv', DELIMITER ';', HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' CSV DELIMITER ''''") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT 'csv', DELIMITER '''', HEADER false)"));
}

void CheckCopyCsvClauses() {
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' CSV HEADER") ==
           "COPY t FROM '/tmp/x.csv' CSV HEADER"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' CSV FORCE_QUOTE *") ==
           "COPY t FROM '/tmp/x.csv' CSV FORCE_QUOTE *"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' CSV NULL ''") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT 'csv', NULL '', HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t TO '/tmp/x.csv' CSV NULL 'NA'") ==
           "COPY t TO '/tmp/x.csv' (FORMAT 'csv', NULL 'NA', HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' CSV ENCODING 'utf-8'") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT 'csv', ENCODING 'utf-8', HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' NULL ''") ==
           "COPY t FROM '/tmp/x.csv' (NULL '', HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t TO '/tmp/x.csv' NULL ''") ==
           "COPY t TO '/tmp/x.csv' (NULL '', HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t TO '/tmp/x.csv' CSV ENCODING 'utf-8'") ==
           "COPY t TO '/tmp/x.csv' CSV ENCODING 'utf-8'"));
}

void CheckCopyOptionForms() {
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.txt' NULL ''") ==
           "COPY t FROM '/tmp/x.txt' NULL ''"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' (FORMAT csv, NULL '')") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT csv, NULL '', HEADER false)"));
  REQUIRE((RewriteCopyDefault("COPY t FROM '/tmp/x.csv' (FORMAT csv, ENCODING 'utf-8')") ==
           "COPY t FROM '/tmp/x.csv' (FORMAT csv, ENCODING 'utf-8', HEADER false)"));
  REQUIRE(
      (RewriteCopyDefault("COPY t FROM STDIN (FORMAT csv)") == "COPY t FROM STDIN (FORMAT csv)"));
  REQUIRE((RewriteCopyDefault("COPY t TO STDOUT (FORMAT csv)") == "COPY t TO STDOUT (FORMAT csv)"));
}

void CheckCurrentSettingLiteral() {
  const std::map<std::string, std::string, std::less<>> settings = {{"application_name", "pro'be"}};
  const hyleon::pgwire::RewriteScope scope{"hyleon", &settings};
  REQUIRE((hyleon::pgwire::RewritePostgresSql("SELECT current_setting('application_name')",
                                              scope) == "SELECT 'pro''be'"));
  REQUIRE((hyleon::pgwire::RewritePostgresSql("SELECT current_setting('application_name", scope) ==
           "SELECT current_setting('application_name"));
  REQUIRE((hyleon::pgwire::RewritePostgresSql("SELECT current_setting(E'application_name')",
                                              scope) == "SELECT 'pro''be'"));
  REQUIRE((hyleon::pgwire::RewritePostgresSql("SELECT current_setting(E'application\\x5fname')",
                                              scope) == "SELECT 'pro''be'"));
}

void CheckParenPairsThroughTheSharedTable() {
  const hyleon::pgwire::RewriteScope scope{"hyleon"};
  REQUIRE((hyleon::pgwire::RewritePostgresSql(
               "CREATE TABLE typed_probe (a inet(3), b character varying(12))", scope) ==
           "CREATE TABLE typed_probe (a varchar(3), b varchar(12))"));
  REQUIRE(
      (hyleon::pgwire::RewritePostgresSql("CREATE TABLE typed_nested (a character varying((3)))",
                                          scope) == "CREATE TABLE typed_nested (a varchar((3)))"));
  REQUIRE((hyleon::pgwire::RewritePostgresSql("CREATE DOMAIN code AS character varying(12)",
                                              scope) == "SELECT 1"));

  const std::string unbalanced = "CREATE TABLE typed_open (a character varying(12";
  const std::string once = hyleon::pgwire::RewritePostgresSql(unbalanced, scope);
  REQUIRE((once == "CREATE TABLE typed_open (a varchar(12"));
  REQUIRE((hyleon::pgwire::RewritePostgresSql(once, scope) == once));
}

void CheckInsertPairsThroughTheSharedTable() {
  const hyleon::pgwire::RewriteScope scope{"hyleon"};
  const std::string nested =
      "INSERT INTO t (id, v) VALUES ((SELECT max(x) FROM s), 1) ON CONFLICT (id) DO NOTHING";
  const std::string rewritten = hyleon::pgwire::RewritePostgresSql(nested, scope);
  REQUIRE((rewritten.rfind("MERGE INTO", 0) == 0));
  REQUIRE((rewritten.find("hyleon_src (\"id\", \"v\")") != std::string::npos));

  const std::string unbalanced = "INSERT INTO t (id, v VALUES (1, 2) ON CONFLICT (id) DO NOTHING";
  REQUIRE((hyleon::pgwire::RewritePostgresSql(unbalanced, scope) == unbalanced));
}

void CheckMergeKeysPairThroughTheSharedTable() {
  hyleon::pgwire::RewriteScope scope{"hyleon"};
  scope.table_columns = [](const std::string&) { return std::vector<std::string>{"id", "v"}; };
  const std::string nested = "INSERT INTO merged (id, v) VALUES (1, 2) ON CONFLICT (id) DO NOTHING";
  const std::string rewritten = hyleon::pgwire::RewritePostgresSql(nested, scope);
  REQUIRE((rewritten.rfind("MERGE INTO", 0) == 0));
  REQUIRE((rewritten.find("ON (merged.\"id\" = hyleon_src.\"id\")") != std::string::npos));

  const std::string unbalanced =
      "INSERT INTO merged (id, v) VALUES (1, 2) ON CONFLICT (id DO NOTHING";
  REQUIRE((hyleon::pgwire::RewritePostgresSql(unbalanced, scope) == unbalanced));
}

void CheckSettingValuePairsThroughTheSharedTable() {
  const std::map<std::string, std::string, std::less<>> settings = {{"application_name", "probe"}};
  const hyleon::pgwire::RewriteScope scope{"hyleon", &settings};
  REQUIRE((hyleon::pgwire::RewritePostgresSql(
               "SELECT current_setting('application_name'), current_setting('other')", scope) ==
           "SELECT 'probe', current_setting('other')"));
  REQUIRE((hyleon::pgwire::RewritePostgresSql("SELECT current_setting('application_name'", scope) ==
           "SELECT current_setting('application_name'"));
}

void CheckInstallRefused() {
  duckdb::DuckDB database(nullptr);
  duckdb::Connection probe(database);
  const auto shadow =
      probe.Query("CREATE TEMP MACRO duckdb_functions() AS TABLE (SELECT 1 AS other)");
  REQUIRE((shadow != nullptr));
  REQUIRE((!shadow->HasError()));

  std::string error;
  REQUIRE(!hyleon::pgwire::InstallCatalogCompatibility(probe, "hyleon", error));
  REQUIRE(!error.empty());
  REQUIRE((error.find("duckdb_functions") != std::string::npos));
}

struct CatalogSessionCheck {
  const char* name;
  void (*run)(CatalogSessionFixture&);
};

constexpr auto kCatalogSessionChecks = std::to_array<CatalogSessionCheck>({
    {"a domain takes effect only after its transaction commits", CheckDomainSessionLifetime},
    {"a domain belongs to the session that declared it", CheckDomainSessionIsolation},
    {"the serial family is refused in a column definition", CheckSerialFamilyRejected},
});

struct CatalogRewriteCheck {
  const char* name;
  void (*run)();
};

constexpr auto kCatalogRewriteChecks = std::to_array<CatalogRewriteCheck>({
    {"a copy from a file keeps postgresql's header default", CheckCopyHeaderDefault},
    {"a copy format and write mode the engine reads", CheckCopyFormatsAndModes},
    {"the csv clauses a copy statement carries", CheckCopyCsvClauses},
    {"the option forms a copy statement accepts", CheckCopyOptionForms},
    {"a domain definition the engine does not have", CheckDomainTypes},
    {"the remembered domains stay bounded", CheckDomainRegistryBound},
    {"current_setting keeps a literal that is not a whole quoted token",
     CheckCurrentSettingLiteral},
    {"a type argument list pairs through the shared bracket table",
     CheckParenPairsThroughTheSharedTable},
    {"an insert column list pairs through the shared bracket table",
     CheckInsertPairsThroughTheSharedTable},
    {"a merge key list pairs through the shared bracket table",
     CheckMergeKeysPairThroughTheSharedTable},
    {"a session setting value pairs through the shared bracket table",
     CheckSettingValuePairsThroughTheSharedTable},
    {"a failed compatibility probe refuses the installation", CheckInstallRefused},
});

TEST_CASE("the postgresql catalog a connection reaches", "[pgwire_catalog_compat]") {
  CatalogCompatFixture fixture{};
  auto& connection = fixture.connection;

  for (const CatalogCheck& check : kCatalogChecks) {
    INFO(check.name);
    check.run(connection);
  }
}

TEST_CASE("a rewritten statement keeps its postgresql shape", "[pgwire_catalog_compat]") {
  for (const CatalogRewriteCheck& check : kCatalogRewriteChecks) {
    INFO(check.name);
    check.run();
  }

  for (const CatalogSessionCheck& check : kCatalogSessionChecks) {
    INFO(check.name);
    CatalogSessionFixture sessions;
    check.run(sessions);
  }
}

TEST_CASE("catalog views are scoped to the current database", "[pgwire_catalog_compat]") {
  CatalogCompatFixture fixture{};
  auto& connection = fixture.connection;

  Query(connection, "CREATE TABLE main.catalog_scope_home (id INTEGER, label VARCHAR)");
  const std::string home_oid = DisplayScalar(connection,
                                             "SELECT oid::VARCHAR FROM pg_catalog.pg_class "
                                             "WHERE relname = 'catalog_scope_home'");
  REQUIRE((!home_oid.empty()));

  Query(connection, "ATTACH ':memory:' AS catalog_scope_other");
  Query(connection, "USE catalog_scope_other");
  Query(connection, "CREATE TABLE main.catalog_scope_probe (id BIGINT, payload VARCHAR)");

  REQUIRE((DisplayScalar(connection,
                         "SELECT count(*) FROM pg_catalog.pg_namespace "
                         "WHERE nspname IN ('sensors','ingest')") == "0"));
  REQUIRE((DisplayScalar(connection,
                         "SELECT count(*) FROM pg_catalog.pg_class "
                         "WHERE relname = 'catalog_scope_home'") == "0"));
  REQUIRE((DisplayScalar(connection,
                         "SELECT count(*) FROM pg_catalog.pg_class "
                         "WHERE relname = 'catalog_scope_probe'") == "1"));
  REQUIRE((DisplayScalar(connection,
                         "SELECT count(*) FROM pg_catalog.pg_attribute "
                         "WHERE attrelid = (SELECT oid FROM pg_catalog.pg_class "
                         "WHERE relname = 'catalog_scope_probe')") == "2"));
  REQUIRE((DisplayScalar(connection, "SELECT count(*) FROM pg_catalog.pg_index") == "0"));
  REQUIRE((DisplayScalar(connection, "SELECT count(*) FROM pg_catalog.pg_indexes") == "0"));
  REQUIRE((DisplayScalar(connection,
                         "SELECT pg_catalog.pg_table_is_visible((SELECT oid FROM "
                         "pg_catalog.pg_class WHERE relname = 'catalog_scope_probe'))::VARCHAR") ==
           "true"));
  REQUIRE((DisplayScalar(connection, "SELECT pg_catalog.pg_table_is_visible(" + home_oid +
                                         ")::VARCHAR") == "false"));
  REQUIRE((DisplayScalar(connection, "SELECT count(*) FROM pg_catalog.pg_auth_members") == "0"));
  REQUIRE((DisplayScalar(connection,
                         "SELECT count(*) FROM information_schema.columns "
                         "WHERE table_catalog <> current_database()") == "0"));
  REQUIRE((DisplayScalar(connection,
                         "SELECT count(*) FROM information_schema.columns "
                         "WHERE table_name = 'catalog_scope_probe'") == "2"));
}

TEST_CASE("the role catalog and privileges", "[pgwire_catalog_compat]") {
  CatalogCompatFixture fixture{};
  CheckRoleCatalogAndPrivileges(fixture.connection);
}
