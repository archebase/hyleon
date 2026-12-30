#include "hyleon/pgwire/catalog_display.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "detail/display_helpers.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/hyleon/storage/lance/catalog/display.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/column_definition.hpp"
#include "duckdb/parser/column_list.hpp"
#include "duckdb/parser/constraint.hpp"
#include "hyleon/common/text/sql_quote.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/metadata/metadata_store.hpp"
#include "hyleon/pgwire/catalog_internal.hpp"
#include "yyjson.hpp"

namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;
namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
using namespace ::hyleon::common::text;
using namespace ::hyleon::metadata;
using namespace ::hyleon::pgwire;

namespace duckdb::hyleon::storage::lance::catalog {
using namespace detail;

namespace {

std::string QualifiedNameText(const std::string& catalog, const std::string& schema,
                              const std::string& table) {
  return QuoteDoubleQuoted(catalog) + "." + QuoteDoubleQuoted(schema) + "." +
         QuoteDoubleQuoted(table);
}

std::vector<std::string> SplitName(const std::string& text) {
  std::vector<std::string> parts;
  std::string current;
  for (const char character : text) {
    if (character == '.') {
      parts.push_back(std::move(current));
      current.clear();
    } else {
      current.push_back(character);
    }
  }
  parts.push_back(std::move(current));
  return parts;
}

::hyleon::metadata::MetadataStore& Store(duckdb::ClientContext& context) {
  return duckdb::hyleon::storage::lance::sql::GetAuthMetadataStore(context);
}

bool ResolveTableName(const std::string& text, const std::string& default_database,
                      std::string& catalog_name, std::string& schema_name,
                      std::string& table_name) {
  const auto parts = SplitName(text);
  if (parts.empty() || parts.size() > 3) {
    return false;
  }
  catalog_name = default_database;
  schema_name = duckdb::hyleon::storage::lance::kLanceDefaultSchema;
  table_name = parts.back();
  if (parts.size() == 2) {
    schema_name = parts[0];
  } else if (parts.size() == 3) {
    catalog_name = parts[0];
    schema_name = parts[1];
  }
  return !catalog_name.empty() && !schema_name.empty() && !table_name.empty();
}

void FillResolvedTable(const ::hyleon::metadata::ResolvedTableEntry& entry,
                       ResolvedTable& resolved) {
  resolved.table_id = entry.table.id;
  resolved.catalog_name = entry.catalog.name;
  resolved.schema_name = entry.schema.name;
  resolved.table_name = entry.table.name;
  resolved.location = duckdb::hyleon::storage::lance::catalog::LanceResolveRegistryLocation(
      entry.catalog.location, entry.table.location);
  resolved.read_only = entry.catalog.ReadOnly();
  resolved.fragments_json = entry.table.catalog_fragments_json;
  resolved.fragments_version = entry.table.fragments_version;
}

bool ResolveTable(::hyleon::metadata::MetadataStore& store, const std::string& catalog_name,
                  const std::string& schema_name, const std::string& table_name,
                  ResolvedTable& resolved) {
  ::hyleon::metadata::ResolvedTableEntry entry;
  if (!::hyleon::metadata::ResolveCatalogTable(store, catalog_name, schema_name, table_name,
                                               entry)) {
    return false;
  }
  FillResolvedTable(entry, resolved);
  return true;
}

bool ResolveTableByName(::hyleon::metadata::MetadataStore& store, const std::string& relation_name,
                        const std::string& default_database, ResolvedTable& resolved) {
  std::string catalog_name;
  std::string schema_name;
  std::string table_name;
  if (!ResolveTableName(relation_name, default_database, catalog_name, schema_name, table_name)) {
    return false;
  }
  return ResolveTable(store, catalog_name, schema_name, table_name, resolved);
}

bool ResolveTableById(::hyleon::metadata::MetadataStore& store, int64_t table_id,
                      ResolvedTable& resolved) {
  ::hyleon::metadata::ResolvedTableEntry entry;
  if (!::hyleon::metadata::ResolveTableById(store, table_id, entry)) {
    return false;
  }
  FillResolvedTable(entry, resolved);
  return true;
}

class MetadataCatalogDisplaySource final : public CatalogDisplaySource {
public:
  std::vector<int64_t> ListIndexedTableIds(duckdb::ClientContext& context) override {
    auto& store = Store(context);
    std::vector<int64_t> ids;
    for (const auto& index : store.ListIndexes()) {
      if (index.deleted) {
        continue;
      }
      const int64_t raw = index.table_id;
      ids.push_back(raw < kHyleonIndexOidBase ? raw : (raw % 2147483647) + 1);
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
  }

  std::vector<TableOidDisplay> ListTableOids(duckdb::ClientContext& context) override {
    std::vector<TableOidDisplay> rows;
    auto& store = Store(context);
    for (const auto& catalog : store.ListCatalogs()) {
      for (const auto& schema : store.ListSchemas(catalog.id)) {
        for (const auto& table : store.ListTables(schema.id)) {
          if (table.deleted) {
            continue;
          }
          rows.push_back({catalog.name, schema.name, table.name, table.id});
        }
      }
    }
    return rows;
  }

  std::vector<RelationDisplay> ListRelations(duckdb::ClientContext& context) override {
    std::vector<RelationDisplay> rows;
    auto& store = Store(context);
    auto add_tables = [&rows](const ::hyleon::metadata::CatalogInfo& catalog,
                              const ::hyleon::metadata::SchemaInfo& schema,
                              const std::vector<::hyleon::metadata::TableInfo>& tables) {
      for (const auto& table : tables) {
        RelationDisplay row;
        row.object_type = "table";
        row.catalog_name = catalog.name;
        row.schema_name = schema.name;
        row.object_name = table.name;
        row.object_id = table.id;
        row.owner_id = table.owner_id;
        row.deleted = table.deleted;
        row.location = duckdb::hyleon::storage::lance::catalog::LanceResolveRegistryLocation(
            catalog.location, table.location);
        row.dataset_version = ::hyleon::common::text::LanceSnapshotId(table.dataset_version);
        row.purge_started_at = table.purge_started_at;
        rows.push_back(std::move(row));
      }
    };
    auto add_schemas = [&](const ::hyleon::metadata::CatalogInfo& catalog,
                           const std::vector<::hyleon::metadata::SchemaInfo>& schemas) {
      for (const auto& schema : schemas) {
        RelationDisplay row;
        row.object_type = "schema";
        row.catalog_name = catalog.name;
        row.schema_name = schema.name;
        row.object_name = schema.name;
        row.object_id = schema.id;
        row.owner_id = schema.owner_id;
        row.deleted = schema.deleted;
        auto schema_location = schema.location;
        if (schema_location.empty()) {
          schema_location = ::hyleon::common::text::JoinUrlPath(catalog.location, schema.name);
        }
        row.location = duckdb::hyleon::storage::lance::catalog::LanceResolveRegistryLocation(
            catalog.location, schema_location);
        row.purge_started_at = schema.purge_started_at;
        rows.push_back(std::move(row));
        add_tables(catalog, schema, store.ListTables(schema.id));
        add_tables(catalog, schema, store.ListDroppedTables(schema.id));
      }
    };
    for (const auto& catalog : store.ListAllCatalogs()) {
      RelationDisplay row;
      row.object_type = "database";
      row.catalog_name = catalog.name;
      row.object_name = catalog.name;
      row.object_id = catalog.id;
      row.owner_id = catalog.owner_id;
      row.deleted = catalog.deleted;
      row.location = catalog.location;
      row.purge_started_at = catalog.purge_started_at;
      row.storage = std::string(::hyleon::metadata::NameOf(catalog.storage));
      row.ownership = std::string(::hyleon::metadata::NameOf(catalog.ownership));
      row.endpoint = catalog.endpoint;
      rows.push_back(std::move(row));
      add_schemas(catalog, store.ListSchemas(catalog.id));
      add_schemas(catalog, store.ListDroppedSchemas(catalog.id));
    }
    return rows;
  }

  std::vector<ColumnStatisticDisplay> ListColumnStatistics(
      duckdb::ClientContext& context) override {
    std::vector<ColumnStatisticDisplay> rows;
    auto& store = Store(context);
    auto append_tables = [&](const ::hyleon::metadata::CatalogInfo& catalog,
                             const ::hyleon::metadata::SchemaInfo& schema,
                             const std::vector<::hyleon::metadata::TableInfo>& tables) {
      for (const auto& table : tables) {
        const auto statistics = store.ListStatistics(table.id);
        if (statistics.empty()) {
          continue;
        }
        const auto& latest = statistics.front();
        for (auto& column : ParseColumnStatistics(latest.columns_json)) {
          ColumnStatisticDisplay row;
          row.catalog_name = catalog.name;
          row.schema_name = schema.name;
          row.table_name = table.name;
          row.column_name = column.name;
          if (column.null_count.has_value() && latest.row_count > 0) {
            row.has_null_fraction = true;
            row.null_fraction =
                static_cast<double>(*column.null_count) / static_cast<double>(latest.row_count);
          }
          if (column.distinct_count.has_value()) {
            row.has_distinct_count = true;
            row.distinct_count = *column.distinct_count;
          }
          if (column.minimum.has_value()) {
            row.has_minimum = true;
            row.minimum = *column.minimum;
          }
          if (column.maximum.has_value()) {
            row.has_maximum = true;
            row.maximum = *column.maximum;
          }
          rows.push_back(std::move(row));
        }
      }
    };
    const auto tree = store.ListCatalogTrees(false, true);
    for (const auto& catalog : tree.catalogs) {
      for (const auto& schema : tree.schemas) {
        if (schema.catalog_id != catalog.id) {
          continue;
        }
        append_tables(catalog, schema, store.ListTables(schema.id));
        append_tables(catalog, schema, store.ListDroppedTables(schema.id));
      }
      for (const auto& schema : store.ListDroppedSchemas(catalog.id)) {
        append_tables(catalog, schema, store.ListTables(schema.id));
        append_tables(catalog, schema, store.ListDroppedTables(schema.id));
      }
    }
    return rows;
  }

  std::vector<RoleDisplay> ListRoles(duckdb::ClientContext& context) override {
    std::vector<RoleDisplay> rows;
    for (const auto& role : Store(context).ListRoles()) {
      RoleDisplay row;
      row.id = role.id;
      row.name = role.name;
      row.superuser = role.superuser;
      row.can_login = role.can_login;
      rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(),
              [](const RoleDisplay& left, const RoleDisplay& right) { return left.id < right.id; });
    return rows;
  }

  std::vector<RoleMemberDisplay> ListRoleMembers(duckdb::ClientContext& context) override {
    std::vector<RoleMemberDisplay> rows;
    for (const auto& member : Store(context).ListRoleMembers()) {
      RoleMemberDisplay row;
      row.id = member.id;
      row.role_id = member.role_id;
      row.member_id = member.member_id;
      row.grantor_id = member.grantor_id;
      rows.push_back(row);
    }
    std::sort(rows.begin(), rows.end(),
              [](const RoleMemberDisplay& left, const RoleMemberDisplay& right) {
                return left.id < right.id;
              });
    return rows;
  }

  std::vector<PrivilegeDisplay> ListObjectPrivileges(duckdb::ClientContext& context,
                                                     const std::string& object_type,
                                                     int64_t object_id) override {
    std::vector<PrivilegeDisplay> rows;
    for (const auto& privilege : Store(context).ListPrivileges(object_type, object_id)) {
      PrivilegeDisplay row;
      row.object_type = privilege.object_type;
      row.object_id = privilege.object_id;
      row.role_id = privilege.role_id;
      row.privilege = privilege.privilege;
      row.grantor_id = privilege.grantor_id;
      rows.push_back(std::move(row));
    }
    std::sort(rows.begin(), rows.end(),
              [](const PrivilegeDisplay& left, const PrivilegeDisplay& right) {
                if (left.role_id != right.role_id) {
                  return left.role_id < right.role_id;
                }
                if (left.grantor_id != right.grantor_id) {
                  return left.grantor_id < right.grantor_id;
                }
                return left.privilege < right.privilege;
              });
    return rows;
  }

  std::vector<TableColumnDisplay> ListDroppedTableColumns(duckdb::ClientContext& context) override {
    std::vector<TableColumnDisplay> rows;
    auto& store = Store(context);
    auto append_table = [&](const ::hyleon::metadata::CatalogInfo& catalog,
                            const ::hyleon::metadata::SchemaInfo& schema,
                            const ::hyleon::metadata::TableInfo& table) {
      if (!table.deleted) {
        return;
      }
      const auto location = duckdb::hyleon::storage::lance::catalog::LanceResolveRegistryLocation(
          catalog.location, table.location);
      duckdb::hyleon::storage::lance::RegisterLanceLocationCredentials(context, location);
      const ::duckdb::hyleon::storage::lance::LanceDatasetHandle handle =
          ::duckdb::hyleon::storage::lance::LanceOpenPathDataset(context, location);
      if (!handle) {
        return;
      }
      duckdb::ColumnList columns;
      duckdb::vector<duckdb::unique_ptr<duckdb::Constraint>> constraints;
      duckdb::hyleon::storage::lance::LancePopulateColumnsFromDataset(
          context, handle.Handle(), columns, &constraints, nullptr);
      const auto nullable =
          duckdb::hyleon::storage::lance::LanceColumnNullability(columns, constraints);
      duckdb::idx_t column_index = 0;
      for (const auto& column : columns.Logical()) {
        const auto column_name = column.Name().GetIdentifierName();
        TableColumnDisplay row;
        row.catalog_name = catalog.name;
        row.schema_name = schema.name;
        row.table_name = table.name;
        row.table_id = table.id;
        row.column_name = column_name;
        row.column_index = static_cast<int64_t>(column_index) + 1;
        row.data_type_id = static_cast<int64_t>(column.Type().id());
        row.data_type = column.Type().ToString();
        if (column.Type().id() == duckdb::LogicalTypeId::DECIMAL) {
          row.numeric_precision = duckdb::DecimalType::GetWidth(column.Type());
          row.numeric_scale = duckdb::DecimalType::GetScale(column.Type());
        }
        row.not_null = column_index < nullable.size() && !nullable[column_index];
        const auto metadata =
            duckdb::hyleon::storage::lance::LanceReadColumnMetadata(handle.Handle(), column_name);
        row.has_default =
            metadata.find(duckdb::hyleon::storage::lance::kLanceFieldDefaultExprMetadataKey) !=
            metadata.end();
        rows.push_back(std::move(row));
        column_index++;
      }
    };
    const auto tree = store.ListCatalogTrees(false, true);
    for (const auto& catalog : tree.catalogs) {
      for (const auto& schema : tree.schemas) {
        if (schema.catalog_id != catalog.id) {
          continue;
        }
        for (const auto& table : store.ListDroppedTables(schema.id)) {
          append_table(catalog, schema, table);
        }
      }
      for (const auto& schema : store.ListDroppedSchemas(catalog.id)) {
        for (const auto& table : store.ListTables(schema.id)) {
          append_table(catalog, schema, table);
        }
        for (const auto& table : store.ListDroppedTables(schema.id)) {
          append_table(catalog, schema, table);
        }
      }
    }
    return rows;
  }

  DatasetMeasurement MeasureRelation(duckdb::ClientContext& context,
                                     int64_t relation_oid) override {
    auto& store = Store(context);
    if (IsHyleonIndexRelationOid(relation_oid)) {
      return MeasureIndex(store, HyleonIndexIdOfRelationOid(relation_oid), context);
    }
    ResolvedTable table;
    if (!ResolveTableById(store, relation_oid, table)) {
      return {};
    }
    return MeasureTable(context, store, table);
  }

  DatasetMeasurement MeasureRelation(duckdb::ClientContext& context,
                                     const std::string& relation_name,
                                     const std::string& default_database) override {
    auto& store = Store(context);
    ResolvedTable table;
    if (ResolveTableByName(store, relation_name, default_database, table)) {
      return MeasureTable(context, store, table);
    }
    ::hyleon::metadata::IndexInfo index;
    if (store.GetIndex(relation_name, index)) {
      return MeasureIndex(store, index.id, context);
    }
    return {};
  }

  std::vector<FragmentDisplay> ListFragments(duckdb::ClientContext& context,
                                             int64_t relation_oid) override {
    auto& store = Store(context);
    ResolvedTable table;
    bool index = false;
    if (!ResolveTableByIdOrIndex(store, relation_oid, table, index) || index) {
      return {};
    }
    return LoadFragments(context, store, table).value_or(std::vector<FragmentDisplay>{});
  }

  std::vector<FragmentDisplay> ListFragments(duckdb::ClientContext& context,
                                             const std::string& relation_name,
                                             const std::string& default_database) override {
    auto& store = Store(context);
    ResolvedTable table;
    if (!ResolveTableByName(store, relation_name, default_database, table)) {
      return {};
    }
    return LoadFragments(context, store, table).value_or(std::vector<FragmentDisplay>{});
  }

  std::string FragmentsJson(duckdb::ClientContext& context, int64_t relation_oid) override {
    auto& store = Store(context);
    ResolvedTable table;
    bool index = false;
    if (!ResolveTableByIdOrIndex(store, relation_oid, table, index) || index) {
      return {};
    }
    std::string json;
    const auto fragments = LoadFragments(context, store, table, &json);
    return fragments.has_value() ? json : std::string();
  }

  std::string FragmentsJson(duckdb::ClientContext& context, const std::string& relation_name,
                            const std::string& default_database) override {
    auto& store = Store(context);
    ResolvedTable table;
    if (!ResolveTableByName(store, relation_name, default_database, table)) {
      return {};
    }
    std::string json;
    const auto fragments = LoadFragments(context, store, table, &json);
    return fragments.has_value() ? json : std::string();
  }

  int64_t MeasureTotalBytes(duckdb::ClientContext& context, int64_t relation_oid) override {
    auto& store = Store(context);
    ResolvedTable table;
    bool index = false;
    if (!ResolveTableByIdOrIndex(store, relation_oid, table, index)) {
      return -1;
    }
    if (index) {
      return MeasureIndex(store, HyleonIndexIdOfRelationOid(relation_oid), context).bytes;
    }
    return duckdb::hyleon::storage::lance::LanceLocationTotalSize(context, table.location);
  }

  int64_t MeasureTotalBytes(duckdb::ClientContext& context, const std::string& relation_name,
                            const std::string& default_database) override {
    auto& store = Store(context);
    ResolvedTable table;
    if (ResolveTableByName(store, relation_name, default_database, table)) {
      return duckdb::hyleon::storage::lance::LanceLocationTotalSize(context, table.location);
    }
    ::hyleon::metadata::IndexInfo index;
    if (store.GetIndex(relation_name, index)) {
      return index.size_bytes;
    }
    return -1;
  }

  int64_t MeasureReclaimableBytes(duckdb::ClientContext& context, int64_t relation_oid) override {
    auto& store = Store(context);
    ResolvedTable table;
    bool index = false;
    if (!ResolveTableByIdOrIndex(store, relation_oid, table, index)) {
      return -1;
    }
    if (index) {
      return 0;
    }
    return MeasureReclaimableAt(context, table.location);
  }

  int64_t MeasureReclaimableBytes(duckdb::ClientContext& context, const std::string& relation_name,
                                  const std::string& default_database) override {
    auto& store = Store(context);
    ResolvedTable table;
    if (ResolveTableByName(store, relation_name, default_database, table)) {
      return MeasureReclaimableAt(context, table.location);
    }
    return 0;
  }

  int64_t MeasureDatabaseBytes(duckdb::ClientContext& context,
                               const std::string& database_name) override {
    auto& store = Store(context);
    ::hyleon::metadata::CatalogInfo catalog;
    if (!store.GetCatalog(database_name, catalog)) {
      return 0;
    }
    int64_t total = 0;
    auto add_tables = [&](int64_t schema_id) {
      for (const auto& table : store.ListTables(schema_id)) {
        total += MeasureTableTotalBytes(context, catalog, table);
      }
      for (const auto& dropped : store.ListDroppedTables(schema_id)) {
        total += MeasureTableTotalBytes(context, catalog, dropped);
      }
    };
    for (const auto& schema : store.ListSchemas(catalog.id)) {
      add_tables(schema.id);
    }
    for (const auto& schema : store.ListDroppedSchemas(catalog.id)) {
      add_tables(schema.id);
    }
    return total;
  }

  std::string CreateTableSql(duckdb::ClientContext& context, const std::string& catalog_name,
                             const std::string& schema_name,
                             const std::string& table_name) override {
    auto& store = Store(context);
    ResolvedTable table;
    if (!ResolveTable(store, catalog_name, schema_name, table_name, table)) {
      return {};
    }
    duckdb::hyleon::storage::lance::RegisterLanceLocationCredentials(context, table.location);
    const ::duckdb::hyleon::storage::lance::LanceDatasetHandle handle =
        ::duckdb::hyleon::storage::lance::LanceOpenPathDataset(context, table.location);
    if (!handle) {
      return {};
    }
    duckdb::ColumnList columns;
    duckdb::vector<duckdb::unique_ptr<duckdb::Constraint>> constraints;
    duckdb::hyleon::storage::lance::LancePopulateColumnsFromDataset(context, handle.Handle(),
                                                                    columns, &constraints, nullptr);
    const auto nullable =
        duckdb::hyleon::storage::lance::LanceColumnNullability(columns, constraints);
    const auto qualified = QualifiedNameText(catalog_name, schema_name, table_name);
    std::vector<std::string> statements;
    std::string definition = "CREATE TABLE " + qualified + " (";
    std::vector<std::string> column_definitions;
    std::vector<std::string> comments;
    duckdb::idx_t column_index = 0;
    for (const auto& column : columns.Logical()) {
      const auto column_name = column.Name().GetIdentifierName();
      std::string column_definition =
          QuoteDoubleQuoted(column_name) + " " + column.Type().ToString();
      if (column_index < nullable.size() && !nullable[column_index]) {
        column_definition += " NOT NULL";
      }
      const auto metadata =
          duckdb::hyleon::storage::lance::LanceReadColumnMetadata(handle.Handle(), column_name);
      const auto default_value =
          metadata.find(duckdb::hyleon::storage::lance::kLanceFieldDefaultExprMetadataKey);
      if (default_value != metadata.end() && !default_value->second.empty()) {
        column_definition += " DEFAULT " + default_value->second;
      }
      const auto comment =
          duckdb::hyleon::storage::lance::LanceReadColumnComment(handle.Handle(), column_name);
      if (comment && !comment->empty()) {
        comments.push_back("COMMENT ON COLUMN " + qualified + "." + QuoteDoubleQuoted(column_name) +
                           " IS " + QuoteDoubled(*comment, '\'') + ";");
      }
      column_definitions.push_back(std::move(column_definition));
      column_index++;
    }
    definition += duckdb::StringUtil::Join(column_definitions, ", ",
                                           [](const std::string& value) { return value; }) +
                  ");";
    statements.push_back(std::move(definition));
    const auto table_comment =
        duckdb::hyleon::storage::lance::LanceReadTableComment(handle.Handle());
    if (table_comment && !table_comment->empty()) {
      statements.push_back("COMMENT ON TABLE " + qualified + " IS " +
                           QuoteDoubled(*table_comment, '\'') + ";");
    }
    statements.insert(statements.end(), comments.begin(), comments.end());
    auto indexes = store.ListIndexes(table.table_id);
    std::sort(indexes.begin(), indexes.end(),
              [](const auto& left, const auto& right) { return left.name < right.name; });
    for (const auto& index : indexes) {
      const auto index_columns = ParseColumnsJson(index.columns_json);
      statements.push_back(
          "CREATE INDEX " + QuoteDoubleQuoted(index.name) + " ON " + qualified + " USING " +
          index.index_type + " (" +
          duckdb::StringUtil::Join(index_columns, ", ",
                                   [](const std::string& value) { return value; }) +
          ");");
    }
    return duckdb::StringUtil::Join(statements, "\n",
                                    [](const std::string& value) { return value; });
  }

private:
  static bool ResolveTableByIdOrIndex(::hyleon::metadata::MetadataStore& store,
                                      int64_t relation_oid, ResolvedTable& table, bool& index) {
    index = IsHyleonIndexRelationOid(relation_oid);
    if (index) {
      return true;
    }
    return ResolveTableById(store, relation_oid, table);
  }

  static DatasetMeasurement MeasureTable(duckdb::ClientContext& context,
                                         ::hyleon::metadata::MetadataStore& store,
                                         const ResolvedTable& table) {
    auto measurement = MeasureDataset(context, table.location);
    if (measurement.available) {
      measurement.row_count =
          CurrentStatisticsRowCount(store, table.table_id, measurement.dataset_version);
    }
    return measurement;
  }

  static DatasetMeasurement MeasureIndex(::hyleon::metadata::MetadataStore& store, int64_t index_id,
                                         duckdb::ClientContext& context) {
    (void)context;
    ::hyleon::metadata::IndexInfo index;
    if (!store.GetIndexById(index_id, index)) {
      return {};
    }
    DatasetMeasurement measurement;
    measurement.available = true;
    measurement.bytes = index.size_bytes;
    return measurement;
  }

  static int64_t MeasureTableTotalBytes(duckdb::ClientContext& context,
                                        const ::hyleon::metadata::CatalogInfo& catalog,
                                        const ::hyleon::metadata::TableInfo& table) {
    const auto location = duckdb::hyleon::storage::lance::catalog::LanceResolveRegistryLocation(
        catalog.location, table.location);
    return duckdb::hyleon::storage::lance::LanceLocationTotalSize(context, location);
  }
};

}  // namespace

std::shared_ptr<CatalogDisplaySource> CreateMetadataCatalogDisplaySource() {
  return std::make_shared<MetadataCatalogDisplaySource>();
}

}  // namespace duckdb::hyleon::storage::lance::catalog
