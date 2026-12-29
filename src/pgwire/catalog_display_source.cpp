#include "pgwire/catalog_display.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/column_definition.hpp"
#include "duckdb/parser/column_list.hpp"
#include "duckdb/parser/constraint.hpp"

#include "catalog_display_source_internal.hpp"
#include "catalog_internal.hpp"
#include "fragment_cache_internal.hpp"
#include "json_reader.hpp"
#include "json_support.hpp"
#include "lance_catalog_registry.hpp"
#include "lance_common.hpp"
#include "lance_ffi.hpp"
#include "lance_metadata_store.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/fragment_cache_metrics.hpp"
#include "pgwire/sql_quote.hpp"
#include "string_util.hpp"
#include "yyjson.hpp"

namespace hyleon::pgwire {

using duckdb::DefaultLogType;
using duckdb::Logger;
using duckdb::LogLevel;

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

struct ResolvedTable {
  int64_t table_id = 0;
  std::string catalog_name;
  std::string schema_name;
  std::string table_name;
  std::string location;
  bool read_only = false;
  std::string fragments_json;
  int64_t fragments_version = 0;
};

hyleon::metadata::MetadataStore& Store(duckdb::ClientContext& context) {
  return duckdb::GetAuthMetadataStore(context);
}

bool ResolveTableName(const std::string& text, const std::string& default_database,
                      std::string& catalog_name, std::string& schema_name,
                      std::string& table_name) {
  const auto parts = SplitName(text);
  if (parts.empty() || parts.size() > 3) {
    return false;
  }
  catalog_name = default_database;
  schema_name = duckdb::LANCE_DEFAULT_SCHEMA;
  table_name = parts.back();
  if (parts.size() == 2) {
    schema_name = parts[0];
  } else if (parts.size() == 3) {
    catalog_name = parts[0];
    schema_name = parts[1];
  }
  return !catalog_name.empty() && !schema_name.empty() && !table_name.empty();
}

void FillResolvedTable(const hyleon::metadata::ResolvedTableEntry& entry, ResolvedTable& resolved) {
  resolved.table_id = entry.table.id;
  resolved.catalog_name = entry.catalog.name;
  resolved.schema_name = entry.schema.name;
  resolved.table_name = entry.table.name;
  resolved.location =
      duckdb::LanceResolveRegistryLocation(entry.catalog.location, entry.table.location);
  resolved.read_only = entry.catalog.ReadOnly();
  resolved.fragments_json = entry.table.catalog_fragments_json;
  resolved.fragments_version = entry.table.fragments_version;
}

bool ResolveTable(hyleon::metadata::MetadataStore& store, const std::string& catalog_name,
                  const std::string& schema_name, const std::string& table_name,
                  ResolvedTable& resolved) {
  hyleon::metadata::ResolvedTableEntry entry;
  if (!hyleon::metadata::ResolveCatalogTable(store, catalog_name, schema_name, table_name, entry)) {
    return false;
  }
  FillResolvedTable(entry, resolved);
  return true;
}

bool ResolveTableByName(hyleon::metadata::MetadataStore& store, const std::string& relation_name,
                        const std::string& default_database, ResolvedTable& resolved) {
  std::string catalog_name;
  std::string schema_name;
  std::string table_name;
  if (!ResolveTableName(relation_name, default_database, catalog_name, schema_name, table_name)) {
    return false;
  }
  return ResolveTable(store, catalog_name, schema_name, table_name, resolved);
}

bool ResolveTableById(hyleon::metadata::MetadataStore& store, int64_t table_id,
                      ResolvedTable& resolved) {
  hyleon::metadata::ResolvedTableEntry entry;
  if (!hyleon::metadata::ResolveTableById(store, table_id, entry)) {
    return false;
  }
  FillResolvedTable(entry, resolved);
  return true;
}

std::string MeasureDatasetVersion(void* dataset) {
  const int64_t version = lance_dataset_version(dataset);
  if (version < 0) {
    return {};
  }
  return duckdb::physical_ai::LanceSnapshotId(version);
}

DatasetMeasurement MeasureDataset(duckdb::ClientContext& context, const std::string& location) {
  DatasetMeasurement measurement;
  if (location.empty()) {
    return measurement;
  }
  duckdb::RegisterLanceLocationCredentials(context, location);
  const duckdb::LanceDatasetHandle handle = duckdb::LanceOpenPathDataset(context, location);
  if (!handle) {
    return measurement;
  }
  const bool mem_wal_enabled = duckdb::LanceDatasetMemWalEnabled(handle.Handle());
  measurement.row_count = mem_wal_enabled ? lance_dataset_mem_wal_count_rows(handle.Handle())
                                          : lance_dataset_count_rows(handle.Handle());
  measurement.dataset_version = MeasureDatasetVersion(handle.Handle());
  size_t fragment_count = 0;
  auto* fragments = lance_dataset_list_fragment_stats(handle.Handle(), &fragment_count);
  if (fragments != nullptr) {
    measurement.fragments = static_cast<int64_t>(fragment_count);
    int64_t bytes = 0;
    bool complete = true;
    for (const auto& fragment : std::span(fragments, fragment_count)) {
      if (fragment.disk_bytes_complete == 0) {
        complete = false;
        continue;
      }
      bytes += static_cast<int64_t>(fragment.disk_bytes);
    }
    if (mem_wal_enabled) {
      measurement.fragments = lance_dataset_mem_wal_fragment_count(handle.Handle());
      const auto mem_wal_bytes = lance_dataset_mem_wal_live_bytes(handle.Handle());
      if (mem_wal_bytes > 0) {
        bytes += mem_wal_bytes;
      }
    }
    measurement.bytes = complete ? bytes : -1;
    lance_free_fragment_stats_list(fragments, fragment_count);
  }
  measurement.available = true;
  return measurement;
}

int64_t LocationTotalBytes(duckdb::ClientContext& context, const std::string& catalog_location,
                           const std::string& entry) {
  return duckdb::LanceLocationTotalSize(
      context, duckdb::LanceResolveRegistryLocation(catalog_location, entry));
}

int64_t LocationFileBytes(duckdb::ClientContext& context, const std::string& catalog_location,
                          const std::string& entry) {
  const auto path = duckdb::LanceResolveRegistryLocation(catalog_location, entry);
  return duckdb::NumericCast<int64_t>(
      duckdb::LanceObjectSize(duckdb::ResolveLanceObjectLocation(context, path)));
}

int64_t MeasureReclaimableAt(duckdb::ClientContext& context, const std::string& location) {
  const auto measurement = MeasureDataset(context, location);
  if (!measurement.available || measurement.bytes < 0) {
    return -1;
  }
  const auto total = duckdb::LanceLocationTotalSize(context, location);
  const auto data_total = LocationTotalBytes(context, location, "data");
  const auto index_total = LocationTotalBytes(context, location, "_indices");
  const auto transaction_total = LocationTotalBytes(context, location, "_transactions");
  const auto deletion_total = LocationTotalBytes(context, location, "_deletions");
  const auto versions_total = LocationTotalBytes(context, location, "_versions");
  int64_t active_versions = versions_total;
  const auto version = internal::DatasetVersionNumber(measurement.dataset_version);
  if (version.has_value()) {
    const auto manifest = "_versions/" +
                          std::to_string(std::numeric_limits<uint64_t>::max() - *version) +
                          ".manifest";
    active_versions = LocationFileBytes(context, location, manifest) +
                      LocationFileBytes(context, location, "_versions/latest_version_hint.json");
  }
  int64_t active_transactions = transaction_total;
  if (version.has_value()) {
    active_transactions = 0;
    for (const auto& entry : duckdb::ListLanceLocation(
             context, duckdb::LanceResolveRegistryLocation(location, "_transactions"))) {
      if (entry.is_directory) {
        continue;
      }
      const auto read_version = internal::TransactionReadVersion(entry.name);
      if (read_version.has_value() && !internal::TransactionStillActive(*read_version, *version)) {
        continue;
      }
      active_transactions += LocationFileBytes(context, location, "_transactions/" + entry.name);
    }
  }
  const auto other =
      total - data_total - index_total - transaction_total - deletion_total - versions_total;
  const auto active = measurement.bytes + index_total + active_transactions + deletion_total +
                      active_versions + std::max<int64_t>(other, 0);
  return std::max<int64_t>(0, total - active);
}

std::optional<double> JSONReal(duckdb_yyjson::yyjson_val* value) {
  if (value == nullptr || !duckdb_yyjson::yyjson_is_num(value)) {
    return std::nullopt;
  }
  return duckdb_yyjson::yyjson_get_num(value);
}

std::optional<duckdb::physical_ai::JSONDocument> ParseJSONArray(const std::string& json) {
  if (json.empty()) {
    return std::nullopt;
  }
  duckdb_yyjson::yyjson_read_err error{};
  auto document =
      duckdb::physical_ai::JSONDocument::Parse(json, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
  if (!duckdb::physical_ai::JSONIsArray(document.Root())) {
    return std::nullopt;
  }
  return document;
}

struct ParsedColumnStatistics {
  std::string name;
  std::optional<int64_t> null_count;
  std::optional<double> distinct_count;
  std::optional<std::string> minimum;
  std::optional<std::string> maximum;
};

std::vector<ParsedColumnStatistics> ParseColumnStatistics(const std::string& json) {
  auto document = ParseJSONArray(json);
  if (!document) {
    return {};
  }
  const auto rows = duckdb::physical_ai::TryReadJSONItems<ParsedColumnStatistics>(
      document->Root(),
      [](duckdb_yyjson::yyjson_val* item) -> std::optional<ParsedColumnStatistics> {
        if (!duckdb::physical_ai::JSONIsObject(item)) {
          return std::nullopt;
        }
        ParsedColumnStatistics row;
        row.name =
            duckdb::physical_ai::TryReadJSONString(duckdb::physical_ai::JSONField(item, "name"))
                .value_or(std::string());
        row.null_count = duckdb::physical_ai::TryReadJSONInt64(
            duckdb::physical_ai::JSONField(item, "null_count"));
        row.distinct_count = JSONReal(duckdb::physical_ai::JSONField(item, "distinct_count"));
        row.minimum =
            duckdb::physical_ai::TryReadJSONString(duckdb::physical_ai::JSONField(item, "min"));
        row.maximum =
            duckdb::physical_ai::TryReadJSONString(duckdb::physical_ai::JSONField(item, "max"));
        return row;
      });
  return rows ? *rows : std::vector<ParsedColumnStatistics>{};
}

std::vector<std::string> ParseColumnsJson(const std::string& json) {
  auto document = ParseJSONArray(json);
  if (document) {
    const auto columns = duckdb::physical_ai::TryReadJSONItems<std::string>(
        document->Root(), [](duckdb_yyjson::yyjson_val* item) {
          return duckdb::physical_ai::TryReadJSONString(item);
        });
    return columns ? *columns : std::vector<std::string>{};
  }
  std::vector<std::string> columns;
  if (!json.empty() && json.front() != '[') {
    std::string current;
    for (const char character : json) {
      if (character == ',') {
        if (!current.empty()) {
          columns.push_back(std::move(current));
          current.clear();
        }
      } else {
        current.push_back(character);
      }
    }
    if (!current.empty()) {
      columns.push_back(std::move(current));
    }
  }
  return columns;
}

std::vector<FragmentDisplay> ParseFragmentsJson(const std::string& json) {
  auto document = ParseJSONArray(json);
  if (!document) {
    return {};
  }
  const auto rows = duckdb::physical_ai::TryReadJSONItems<FragmentDisplay>(
      document->Root(), [](duckdb_yyjson::yyjson_val* item) -> std::optional<FragmentDisplay> {
        if (!duckdb::physical_ai::JSONIsObject(item)) {
          return std::nullopt;
        }
        FragmentDisplay row;
        duckdb::physical_ai::ForEachJSONObjectField(item, [&](std::string_view field,
                                                              duckdb_yyjson::yyjson_val* value) {
          if (field == "fragment_id") {
            row.fragment_id =
                duckdb::physical_ai::TryReadJSONInt64(value).value_or(row.fragment_id);
          } else if (field == "num_rows") {
            row.num_rows = duckdb::physical_ai::TryReadJSONInt64(value).value_or(row.num_rows);
          } else if (field == "disk_bytes") {
            row.disk_bytes = duckdb::physical_ai::TryReadJSONInt64(value).value_or(row.disk_bytes);
          }
        });
        return row;
      });
  return rows ? *rows : std::vector<FragmentDisplay>{};
}

std::optional<std::vector<FragmentDisplay>> LoadFragments(duckdb::ClientContext& context,
                                                          hyleon::metadata::MetadataStore& store,
                                                          const ResolvedTable& table,
                                                          std::string* out_json = nullptr) {
  if (table.location.empty()) {
    return std::nullopt;
  }
  duckdb::RegisterLanceLocationCredentials(context, table.location);
  const int64_t latest = duckdb::LanceDatasetLatestVersion(context, table.location);
  if (latest >= 0 && latest == table.fragments_version && !table.fragments_json.empty()) {
    RecordFragmentsCacheHit();
    DUCKDB_LOG_DEBUG(context, "hyleon: fragments cache hit for table %lld at manifest version %lld",
                     static_cast<long long>(table.table_id),
                     static_cast<long long>(table.fragments_version));
    if (out_json != nullptr) {
      *out_json = table.fragments_json;
    }
    return ParseFragmentsJson(table.fragments_json);
  }
  if (latest >= 0 && latest != table.fragments_version) {
    RecordFragmentsVersionMismatch();
    DUCKDB_LOG_INFO(context,
                    "hyleon: fragments cache version mismatch for table %lld: cached=%lld "
                    "manifest=%lld",
                    static_cast<long long>(table.table_id),
                    static_cast<long long>(table.fragments_version),
                    static_cast<long long>(latest));
  }
  const auto rebuild_started = std::chrono::steady_clock::now();
  const duckdb::LanceDatasetHandle handle = duckdb::LanceOpenPathDataset(context, table.location);
  if (!handle) {
    throw duckdb::IOException("Cannot read the fragments of the Lance dataset %s%s", table.location,
                              duckdb::LanceFormatErrorSuffix());
  }
  int64_t dataset_version = lance_dataset_version(handle.Handle());
  if (dataset_version < 0) {
    dataset_version = latest;
  }
  size_t fragment_count = 0;
  auto* fragments = lance_dataset_list_fragment_stats(handle.Handle(), &fragment_count);
  if (fragments == nullptr) {
    throw duckdb::IOException("Cannot read the fragments of the Lance dataset %s%s", table.location,
                              duckdb::LanceFormatErrorSuffix());
  }
  std::vector<FragmentDisplay> rows;
  rows.reserve(fragment_count);
  for (const auto& fragment : std::span(fragments, fragment_count)) {
    FragmentDisplay row;
    row.fragment_id = static_cast<int64_t>(fragment.fragment_id);
    row.num_rows = fragment.num_rows < 0 ? -1 : static_cast<int64_t>(fragment.num_rows);
    row.disk_bytes =
        fragment.disk_bytes_complete == 0 ? -1 : static_cast<int64_t>(fragment.disk_bytes);
    rows.push_back(row);
  }
  lance_free_fragment_stats_list(fragments, fragment_count);
  const std::string json = SerializeFragmentsJson(rows);
  const double rebuild_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - rebuild_started).count();
  RecordFragmentsCacheRefresh();
  RecordFragmentsCacheRefreshSeconds(rebuild_seconds);
  RecordFragmentsJsonBytes(json.size());
  DUCKDB_LOG_INFO(context,
                  "hyleon: fragments cache rebuilt for table %lld at manifest version %lld: "
                  "fragments=%zu json_bytes=%zu rebuild_ms=%.3f",
                  static_cast<long long>(table.table_id), static_cast<long long>(dataset_version),
                  rows.size(), json.size(), rebuild_seconds * 1000.0);
  if (out_json != nullptr) {
    *out_json = json;
  }
  if (!table.read_only && dataset_version >= 0) {
    const auto write = WriteFragmentCacheWithCas(
        context, store, table.table_id, table.fragments_version, json, dataset_version, rows);
    if (write.outcome == FragmentCacheWriteOutcome::CacheHit) {
      if (out_json != nullptr) {
        *out_json = write.json;
      }
      return write.fragments;
    }
    if (write.outcome == FragmentCacheWriteOutcome::Conflict) {
      return write.fragments;
    }
    if (write.outcome == FragmentCacheWriteOutcome::NotFound) {
      return write.fragments;
    }
  }
  return rows;
}

int64_t CurrentStatisticsRowCount(hyleon::metadata::MetadataStore& store, int64_t table_id,
                                  const std::string& dataset_version) {
  if (dataset_version.empty()) {
    return -1;
  }
  for (const auto& statistics : store.ListStatistics(table_id)) {
    if (statistics.snapshot_id == dataset_version) {
      return statistics.row_count;
    }
  }
  return -1;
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
    auto add_tables = [&rows](const hyleon::metadata::CatalogInfo& catalog,
                              const hyleon::metadata::SchemaInfo& schema,
                              const std::vector<hyleon::metadata::TableInfo>& tables) {
      for (const auto& table : tables) {
        RelationDisplay row;
        row.object_type = "table";
        row.catalog_name = catalog.name;
        row.schema_name = schema.name;
        row.object_name = table.name;
        row.object_id = table.id;
        row.owner_id = table.owner_id;
        row.deleted = table.deleted;
        row.location = duckdb::LanceResolveRegistryLocation(catalog.location, table.location);
        row.dataset_version = duckdb::physical_ai::LanceSnapshotId(table.dataset_version);
        row.purge_started_at = table.purge_started_at;
        rows.push_back(std::move(row));
      }
    };
    auto add_schemas = [&](const hyleon::metadata::CatalogInfo& catalog,
                           const std::vector<hyleon::metadata::SchemaInfo>& schemas) {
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
          schema_location = duckdb::physical_ai::JoinUrlPath(catalog.location, schema.name);
        }
        row.location = duckdb::LanceResolveRegistryLocation(catalog.location, schema_location);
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
      row.storage = std::string(hyleon::metadata::NameOf(catalog.storage));
      row.ownership = std::string(hyleon::metadata::NameOf(catalog.ownership));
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
    auto append_tables = [&](const hyleon::metadata::CatalogInfo& catalog,
                             const hyleon::metadata::SchemaInfo& schema,
                             const std::vector<hyleon::metadata::TableInfo>& tables) {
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
    auto append_table = [&](const hyleon::metadata::CatalogInfo& catalog,
                            const hyleon::metadata::SchemaInfo& schema,
                            const hyleon::metadata::TableInfo& table) {
      if (!table.deleted) {
        return;
      }
      const auto location = duckdb::LanceResolveRegistryLocation(catalog.location, table.location);
      duckdb::RegisterLanceLocationCredentials(context, location);
      const duckdb::LanceDatasetHandle handle = duckdb::LanceOpenPathDataset(context, location);
      if (!handle) {
        return;
      }
      duckdb::ColumnList columns;
      duckdb::vector<duckdb::unique_ptr<duckdb::Constraint>> constraints;
      duckdb::LancePopulateColumnsFromDataset(context, handle.Handle(), columns, &constraints,
                                              nullptr);
      const auto nullable = duckdb::LanceColumnNullability(columns, constraints);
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
        const auto metadata = duckdb::LanceReadColumnMetadata(handle.Handle(), column_name);
        row.has_default =
            metadata.find(duckdb::LANCE_FIELD_DEFAULT_EXPR_METADATA_KEY) != metadata.end();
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
    hyleon::metadata::IndexInfo index;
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
    return duckdb::LanceLocationTotalSize(context, table.location);
  }

  int64_t MeasureTotalBytes(duckdb::ClientContext& context, const std::string& relation_name,
                            const std::string& default_database) override {
    auto& store = Store(context);
    ResolvedTable table;
    if (ResolveTableByName(store, relation_name, default_database, table)) {
      return duckdb::LanceLocationTotalSize(context, table.location);
    }
    hyleon::metadata::IndexInfo index;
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
    hyleon::metadata::CatalogInfo catalog;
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
    duckdb::RegisterLanceLocationCredentials(context, table.location);
    const duckdb::LanceDatasetHandle handle = duckdb::LanceOpenPathDataset(context, table.location);
    if (!handle) {
      return {};
    }
    duckdb::ColumnList columns;
    duckdb::vector<duckdb::unique_ptr<duckdb::Constraint>> constraints;
    duckdb::LancePopulateColumnsFromDataset(context, handle.Handle(), columns, &constraints,
                                            nullptr);
    const auto nullable = duckdb::LanceColumnNullability(columns, constraints);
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
      const auto metadata = duckdb::LanceReadColumnMetadata(handle.Handle(), column_name);
      const auto default_value = metadata.find(duckdb::LANCE_FIELD_DEFAULT_EXPR_METADATA_KEY);
      if (default_value != metadata.end() && !default_value->second.empty()) {
        column_definition += " DEFAULT " + default_value->second;
      }
      const auto comment = duckdb::LanceReadColumnComment(handle.Handle(), column_name);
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
    const auto table_comment = duckdb::LanceReadTableComment(handle.Handle());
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
  static bool ResolveTableByIdOrIndex(hyleon::metadata::MetadataStore& store, int64_t relation_oid,
                                      ResolvedTable& table, bool& index) {
    index = IsHyleonIndexRelationOid(relation_oid);
    if (index) {
      return true;
    }
    return ResolveTableById(store, relation_oid, table);
  }

  static DatasetMeasurement MeasureTable(duckdb::ClientContext& context,
                                         hyleon::metadata::MetadataStore& store,
                                         const ResolvedTable& table) {
    auto measurement = MeasureDataset(context, table.location);
    if (measurement.available) {
      measurement.row_count =
          CurrentStatisticsRowCount(store, table.table_id, measurement.dataset_version);
    }
    return measurement;
  }

  static DatasetMeasurement MeasureIndex(hyleon::metadata::MetadataStore& store, int64_t index_id,
                                         duckdb::ClientContext& context) {
    (void)context;
    hyleon::metadata::IndexInfo index;
    if (!store.GetIndexById(index_id, index)) {
      return {};
    }
    DatasetMeasurement measurement;
    measurement.available = true;
    measurement.bytes = index.size_bytes;
    return measurement;
  }

  static int64_t MeasureTableTotalBytes(duckdb::ClientContext& context,
                                        const hyleon::metadata::CatalogInfo& catalog,
                                        const hyleon::metadata::TableInfo& table) {
    const auto location = duckdb::LanceResolveRegistryLocation(catalog.location, table.location);
    return duckdb::LanceLocationTotalSize(context, location);
  }
};

}

std::string SerializeFragmentsJson(const std::vector<FragmentDisplay>& fragments) {
  std::string json = "[";
  for (size_t index = 0; index < fragments.size(); index++) {
    if (index > 0) {
      json.push_back(',');
    }
    const auto& fragment = fragments[index];
    const auto optional_count = [](int64_t count) {
      return count < 0 ? std::string("null") : std::to_string(count);
    };
    bool first = true;
    std::string row = "{";
    duckdb::physical_ai::JsonAppendObjectField(row, first, "fragment_id", fragment.fragment_id);
    duckdb::physical_ai::JsonAppendObjectField(row, first, "num_rows",
                                               optional_count(fragment.num_rows));
    duckdb::physical_ai::JsonAppendObjectField(row, first, "disk_bytes",
                                               optional_count(fragment.disk_bytes));
    row.push_back('}');
    json += row;
  }
  json.push_back(']');
  return json;
}

FragmentCacheWriteResult WriteFragmentCacheWithCas(
    duckdb::ClientContext& context, hyleon::metadata::MetadataStore& store, int64_t table_id,
    int64_t expected_fragments_version, const std::string& fragments_json,
    int64_t fragments_version, const std::vector<FragmentDisplay>& fragments) {
  FragmentCacheWriteResult result;
  result.fragments = fragments;
  result.json = fragments_json;
  int64_t expected = expected_fragments_version;
  for (int attempt = 0; attempt < 3; attempt++) {
    result.attempts = attempt + 1;
    const auto written =
        store.UpdateTableCatalogFragments(table_id, fragments_json, fragments_version, expected);
    if (written == hyleon::metadata::WriteResult::Changed) {
      result.outcome = FragmentCacheWriteOutcome::Changed;
      return result;
    }
    if (written == hyleon::metadata::WriteResult::NotFound) {
      result.outcome = FragmentCacheWriteOutcome::NotFound;
      DUCKDB_LOG_WARNING(context,
                         "hyleon: fragments cache table %lld disappeared while writing manifest "
                         "version %lld; returning manifest fragments",
                         static_cast<long long>(table_id),
                         static_cast<long long>(fragments_version));
      return result;
    }
    hyleon::metadata::TableInfo refreshed;
    if (!store.GetTableById(table_id, refreshed) || refreshed.deleted) {
      result.outcome = FragmentCacheWriteOutcome::NotFound;
      DUCKDB_LOG_WARNING(context,
                         "hyleon: fragments cache table %lld disappeared while writing manifest "
                         "version %lld; returning manifest fragments",
                         static_cast<long long>(table_id),
                         static_cast<long long>(fragments_version));
      return result;
    }
    if (refreshed.fragments_version == fragments_version &&
        !refreshed.catalog_fragments_json.empty()) {
      result.outcome = FragmentCacheWriteOutcome::CacheHit;
      result.json = refreshed.catalog_fragments_json;
      result.fragments = ParseFragmentsJson(refreshed.catalog_fragments_json);
      DUCKDB_LOG_WARNING(context,
                         "hyleon: fragments cache write conflicted for table %lld; using cached "
                         "manifest version %lld after %d attempt(s)",
                         static_cast<long long>(table_id),
                         static_cast<long long>(fragments_version), result.attempts);
      return result;
    }
    expected = refreshed.fragments_version;
  }
  result.outcome = FragmentCacheWriteOutcome::Conflict;
  DUCKDB_LOG_WARNING(context,
                     "hyleon: fragments cache write conflicted for table %lld after %d attempt(s); "
                     "returning manifest fragments for version %lld",
                     static_cast<long long>(table_id), result.attempts,
                     static_cast<long long>(fragments_version));
  return result;
}

std::shared_ptr<CatalogDisplaySource> CreateMetadataCatalogDisplaySource() {
  return std::make_shared<MetadataCatalogDisplaySource>();
}

}
