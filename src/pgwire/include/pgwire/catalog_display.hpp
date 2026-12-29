#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"

namespace hyleon::pgwire {

struct ColumnStatisticDisplay {
  std::string catalog_name;
  std::string schema_name;
  std::string table_name;
  std::string column_name;
  bool has_null_fraction = false;
  double null_fraction = 0.0;
  bool has_distinct_count = false;
  double distinct_count = 0.0;
  bool has_minimum = false;
  std::string minimum;
  bool has_maximum = false;
  std::string maximum;
};

struct RoleDisplay {
  int64_t id = 0;
  std::string name;
  bool superuser = false;
  bool can_login = false;
};

struct RoleMemberDisplay {
  int64_t id = 0;
  int64_t role_id = 0;
  int64_t member_id = 0;
  int64_t grantor_id = 0;
};

struct PrivilegeDisplay {
  std::string object_type;
  int64_t object_id = 0;
  int64_t role_id = 0;
  std::string privilege;
  int64_t grantor_id = 0;
};

struct RelationDisplay {
  std::string object_type;
  std::string catalog_name;
  std::string schema_name;
  std::string object_name;
  int64_t object_id = 0;
  int64_t owner_id = 0;
  bool deleted = false;
  std::string location;
  std::string dataset_version;
  std::string purge_started_at;
  std::string storage;
  std::string ownership;
  std::string endpoint;
};

struct TableOidDisplay {
  std::string catalog_name;
  std::string schema_name;
  std::string table_name;
  int64_t table_id = 0;
};

struct TableColumnDisplay {
  std::string catalog_name;
  std::string schema_name;
  std::string table_name;
  int64_t table_id = 0;
  std::string column_name;
  int64_t column_index = 0;
  int64_t data_type_id = 0;
  std::string data_type;
  int64_t numeric_precision = -1;
  int64_t numeric_scale = -1;
  bool not_null = false;
  bool has_default = false;
};

struct DatasetMeasurement {
  bool available = false;
  int64_t row_count = -1;
  int64_t fragments = -1;
  int64_t bytes = -1;
  std::string dataset_version;
};

struct FragmentDisplay {
  int64_t fragment_id = 0;
  int64_t num_rows = -1;
  int64_t disk_bytes = -1;
};

std::string SerializeFragmentsJson(const std::vector<FragmentDisplay>& fragments);

class CatalogDisplaySource {
public:
  CatalogDisplaySource() = default;
  virtual ~CatalogDisplaySource() = default;

  CatalogDisplaySource(const CatalogDisplaySource&) = delete;
  CatalogDisplaySource& operator=(const CatalogDisplaySource&) = delete;
  CatalogDisplaySource(CatalogDisplaySource&&) = delete;
  CatalogDisplaySource& operator=(CatalogDisplaySource&&) = delete;

  virtual std::vector<RelationDisplay> ListRelations(duckdb::ClientContext& context) = 0;

  virtual std::vector<RoleDisplay> ListRoles(duckdb::ClientContext& /*unused*/) {
    return {};
  }
  virtual std::vector<RoleMemberDisplay> ListRoleMembers(duckdb::ClientContext& /*unused*/) {
    return {};
  }
  virtual std::vector<PrivilegeDisplay> ListObjectPrivileges(duckdb::ClientContext& /*unused*/,
                                                             const std::string& /*unused*/,
                                                             int64_t /*unused*/) {
    return {};
  }

  virtual std::vector<TableOidDisplay> ListTableOids(duckdb::ClientContext& context) {
    (void)context;
    return {};
  }

  virtual std::vector<int64_t> ListIndexedTableIds(duckdb::ClientContext& context) {
    (void)context;
    return {};
  }

  virtual std::vector<TableColumnDisplay> ListDroppedTableColumns(
      duckdb::ClientContext& context) = 0;

  virtual std::vector<ColumnStatisticDisplay> ListColumnStatistics(
      duckdb::ClientContext& context) = 0;

  virtual DatasetMeasurement MeasureRelation(duckdb::ClientContext& context,
                                             int64_t relation_oid) = 0;
  virtual DatasetMeasurement MeasureRelation(duckdb::ClientContext& context,
                                             const std::string& relation_name,
                                             const std::string& default_database) = 0;

  virtual int64_t MeasureTotalBytes(duckdb::ClientContext& context, int64_t relation_oid) = 0;
  virtual int64_t MeasureTotalBytes(duckdb::ClientContext& context,
                                    const std::string& relation_name,
                                    const std::string& default_database) = 0;

  virtual int64_t MeasureReclaimableBytes(duckdb::ClientContext& context, int64_t relation_oid) = 0;
  virtual int64_t MeasureReclaimableBytes(duckdb::ClientContext& context,
                                          const std::string& relation_name,
                                          const std::string& default_database) = 0;

  virtual std::vector<FragmentDisplay> ListFragments(duckdb::ClientContext& context,
                                                     int64_t relation_oid) = 0;
  virtual std::vector<FragmentDisplay> ListFragments(duckdb::ClientContext& context,
                                                     const std::string& relation_name,
                                                     const std::string& default_database) = 0;

  virtual std::string FragmentsJson(duckdb::ClientContext& context, int64_t relation_oid) {
    const auto fragments = ListFragments(context, relation_oid);
    return fragments.empty() ? std::string() : SerializeFragmentsJson(fragments);
  }
  virtual std::string FragmentsJson(duckdb::ClientContext& context,
                                    const std::string& relation_name,
                                    const std::string& default_database) {
    const auto fragments = ListFragments(context, relation_name, default_database);
    return fragments.empty() ? std::string() : SerializeFragmentsJson(fragments);
  }

  virtual int64_t MeasureDatabaseBytes(duckdb::ClientContext& context,
                                       const std::string& database_name) = 0;

  virtual std::string CreateTableSql(duckdb::ClientContext& context, const std::string& catalog,
                                     const std::string& schema, const std::string& table) = 0;
};

std::shared_ptr<CatalogDisplaySource> CreateMetadataCatalogDisplaySource();

void SetCatalogDisplaySource(std::shared_ptr<CatalogDisplaySource> source);

std::shared_ptr<CatalogDisplaySource> GetCatalogDisplaySource();

bool InstallCatalogDisplay(duckdb::Connection& connection, std::string& error);

bool InstallCatalogDisplayIndexViews(duckdb::Connection& connection, std::string& error);

}
