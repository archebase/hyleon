#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace hyleon::metadata {

class MetadataError : public std::runtime_error {
public:
  explicit MetadataError(const std::string& message) : std::runtime_error(message) {}
  MetadataError(const std::string& message, std::string_view sqlstate)
      : std::runtime_error(message), sqlstate_(sqlstate) {}

  [[nodiscard]] const std::string& sqlstate() const {
    return sqlstate_;
  }

private:
  std::string sqlstate_;
};

enum class MetadataBackend : uint8_t { Duckdb, Postgres };

inline constexpr int64_t kMetadataSchemaVersion = 11;

struct MetadataConfig {
  MetadataBackend backend = MetadataBackend::Duckdb;
  std::string path;
  std::string dsn;
  int64_t pool_size = 8;
};

enum class CatalogStorage : uint8_t { Local, Remote };

enum class CatalogOwnership : uint8_t { Managed, ReadWrite, ReadOnly };

struct RoleInfo {
  int64_t id = 0;
  std::string name;
  bool superuser = false;
  bool can_login = false;
  std::string password_verifier;
  std::string created_at;
  std::string updated_at;
};

struct RoleUpdate {
  std::optional<bool> superuser;
  std::optional<bool> can_login;
  std::optional<std::string> password_verifier;
  bool clear_password = false;
};

struct RoleMemberInfo {
  int64_t id = 0;
  int64_t role_id = 0;
  int64_t member_id = 0;
  int64_t grantor_id = 0;
};

struct PrivilegeInfo {
  std::string object_type;
  int64_t object_id = 0;
  int64_t role_id = 0;
  std::string privilege;
  int64_t grantor_id = 0;
};

struct CatalogInfo {
  int64_t id = 0;
  std::string name;
  std::string location;
  CatalogStorage storage = CatalogStorage::Local;
  CatalogOwnership ownership = CatalogOwnership::Managed;
  std::string endpoint;
  bool deleted = false;
  std::string purge_started_at;
  std::string created_at;
  std::string updated_at;
  int64_t owner_id = 0;

  [[nodiscard]] bool ReadOnly() const {
    return ownership == CatalogOwnership::ReadOnly;
  }
};

struct SchemaInfo {
  int64_t id = 0;
  int64_t catalog_id = 0;
  std::string name;
  std::string location;
  bool deleted = false;
  std::string purge_started_at;
  int64_t owner_id = 0;
};

struct PartitionSpecInfo {
  int64_t table_id = 0;
  std::string partition_column;
  std::string partition_method;
  std::string spec_json;
  std::string created_at;
  std::string updated_at;
};

struct PartitionInfo {
  int64_t table_id = 0;
  std::string partition_name;
  int64_t lower_bound = 0;
  int64_t upper_bound = 0;
  std::string location;
  int64_t dataset_version = 0;
  int64_t row_count = 0;
  int64_t fragment_count = 0;
  std::string status = "ACTIVE";
  std::string created_at;
  std::string updated_at;
};

struct TableInfo {
  int64_t id = 0;
  int64_t schema_id = 0;
  std::string name;
  std::string location;
  int64_t version = 0;
  std::string snapshot_id;
  bool deleted = false;
  int64_t statistics_retention = 0;
  std::string purge_started_at;
  int64_t dataset_version = 0;
  std::string fragments_json;
  std::string catalog_fragments_json;
  int64_t fragments_version = 0;
  int64_t owner_id = 0;
};

struct IndexInfo {
  int64_t id = 0;
  int64_t table_id = 0;
  std::string name;
  std::string index_type;
  std::string columns_json;
  std::string params_json;
  int64_t rows_indexed = 0;
  int64_t size_bytes = 0;
  std::string details_json;
  bool deleted = false;
  int64_t version = 0;
  std::string created_at;
  std::string updated_at;
  int64_t dataset_version = 0;
  std::string metadata_json;
  std::string covered_fragments_json;
  std::string uncovered_fragments_json;
};

enum class TableUpdateResult : uint8_t { Updated, VersionConflict, NameTaken, NotFound };

enum class WriteResult : uint8_t {
  Changed,
  Unchanged,
  Duplicate,
  NotFound,
};

struct FunctionInfo {
  int64_t id = 0;
  std::string name;
  std::string argument_types;
  std::string return_type;
  std::string library;
  std::string content_digest;
  bool disabled = false;
  std::string restore_error;
  std::string created_at;
};

struct StatisticsInfo {
  int64_t table_id = 0;
  std::string snapshot_id;
  int64_t row_count = 0;
  std::string columns_json;
  std::string collected_at;
};

struct TransactionParticipant {
  int64_t table_id = 0;
  int64_t base_version = 0;
  int64_t new_version = 0;
  std::string path;
  bool memwal = false;
  std::string memwal_ranges;
  std::string write_mode = "base_write";
  bool maintenance_compaction = false;
  int64_t maintenance_cutoff_tsn = 0;
};

struct DdlOperation {
  std::string action;
  int64_t table_id = 0;
  int64_t schema_id = 0;
  int64_t catalog_id = 0;
  std::string name;
  std::string new_name;
  std::string location;
  std::string path;
  int64_t dataset_version = 0;
  std::string index_type;
  std::string columns_json;
  std::string params_json;
  std::string details_json;
  bool replace_existing = false;
  int64_t index_id = 0;
  int64_t index_version = 0;
  int64_t owner_id = 0;
};

struct VisibleVersionRow {
  int64_t commit_tsn = 0;
  int64_t dataset_version = 0;
  std::string path;
  std::string transaction_id;
  std::string memwal_ranges;
  std::string base_publication_kind;
  std::string write_mode;
  int64_t maintenance_cutoff_tsn = 0;
};

struct GcTask {
  int64_t task_id = 0;
  std::string kind;
  int64_t table_id = 0;
  std::string path;
  int64_t dataset_version = 0;
  std::string payload;
  int64_t attempts = 0;
  std::string claimed_by;
  int64_t claim_expires_at_unix_seconds = 0;
};

inline constexpr int64_t kStatisticsRetentionPerTable = 8;

inline constexpr int64_t kStatisticsRetentionInherit = 0;

inline constexpr int64_t kMinimumStatisticsRetention = 1;

inline constexpr int64_t kMaximumStatisticsRetention = 100;

enum class MetadataParamKind : uint8_t { Text, Integer, Boolean };

struct MetadataParam {
  MetadataParamKind kind = MetadataParamKind::Text;
  std::string text;
  int64_t integer = 0;
  bool boolean = false;
};

using MetadataParams = std::vector<MetadataParam>;

struct CatalogTree {
  std::vector<CatalogInfo> catalogs;
  std::vector<SchemaInfo> schemas;
  std::vector<TableInfo> tables;

  [[nodiscard]] const SchemaInfo* FindSchema(const std::string& name) const;
  [[nodiscard]] const TableInfo* FindTable(int64_t schema_id, const std::string& name) const;
};

}
