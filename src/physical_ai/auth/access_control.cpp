#include "duckdb/planner/planner_extension.hpp"

#include "access_control.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/planner/operator/logical_alter.hpp"
#include "duckdb/planner/operator/logical_attach.hpp"
#include "duckdb/planner/operator/logical_connect.hpp"
#include "duckdb/planner/operator/logical_copy_database.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"
#include "duckdb/planner/operator/logical_create_secret.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_detach.hpp"
#include "duckdb/planner/operator/logical_disconnect.hpp"
#include "duckdb/planner/operator/logical_drop.hpp"
#include "duckdb/planner/operator/logical_execute.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_export.hpp"
#include "duckdb/planner/operator/logical_external_resource.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_load.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_pragma.hpp"
#include "duckdb/planner/operator/logical_prepare.hpp"
#include "duckdb/planner/operator/logical_reset.hpp"
#include "duckdb/planner/operator/logical_set.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/operator/logical_update_extensions.hpp"
#include "duckdb/planner/operator/logical_vacuum.hpp"
#include "lance_metadata_store.hpp"
#include "lance_scan_bind_data.hpp"
#include "lance_table_entry.hpp"
#include "metadata/metadata_store.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "pgwire/security_observability.hpp"

namespace hyleon::auth {

namespace {

using duckdb::CatalogType;
using duckdb::ClientContext;
using duckdb::LogicalOperator;
using duckdb::LogicalOperatorType;
using duckdb::PermissionException;
using duckdb::TableCatalogEntry;
using duckdb::Value;
using hyleon::metadata::CatalogInfo;
using hyleon::metadata::MetadataStore;
using hyleon::metadata::ResolvedTableEntry;
using hyleon::metadata::RoleInfo;
using hyleon::metadata::SchemaInfo;
using hyleon::metadata::TableInfo;
using hyleon::metadata::WriteResult;

std::string LowerAscii(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (const char character : text) {
    result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
  }
  return result;
}

std::string UpperAscii(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (const char character : text) {
    result.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(character))));
  }
  return result;
}

bool StartsWith(const std::string& text, std::string_view prefix) {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(const std::string& text, std::string_view suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

void ValidateObjectType(std::string_view object_type) {
  if (object_type != "catalog" && object_type != "schema" && object_type != "table") {
    throw PermissionException("permission denied: unknown privilege object type '" +
                              std::string(object_type) + "'");
  }
}

PermissionException Denied(const std::string& message) {
  return PermissionException("permission denied: " + message);
}

struct AuthorizationStatementState final : duckdb::ClientContextState {
  std::string statement;
};

constexpr const char* kAuthorizationStatementKey = "hyleon_authorization_statement";

std::string AuthorizationRoleName(ClientContext& context) {
  const auto* identity = FindSessionIdentity(context);
  if (identity != nullptr && !identity->role_name.empty()) {
    return identity->role_name;
  }
  return "internal";
}

std::string CurrentAuthorizationStatement(ClientContext& context) {
  auto* state =
      context.registered_state->Get<AuthorizationStatementState>(kAuthorizationStatementKey).get();
  return state != nullptr ? state->statement : std::string();
}

void LogDenial(ClientContext& context, std::string_view role_name, std::string_view object_type,
               int64_t object_id, std::string_view privilege) {
  const std::string role =
      role_name.empty() ? AuthorizationRoleName(context) : std::string(role_name);
  hyleon::pgwire::LogAuthorizationDenied(role, object_type, object_id, privilege,
                                         CurrentAuthorizationStatement(context));
}

[[noreturn]] void ThrowDenied(ClientContext& context, std::string_view role_name,
                              std::string_view object_type, int64_t object_id,
                              std::string_view privilege, const std::string& message) {
  LogDenial(context, role_name, object_type, object_id, privilege);
  throw Denied(message);
}

std::optional<RoleInfo> ResolveSessionRole(ClientContext& context, MetadataStore& store) {
  const auto* identity = FindSessionIdentity(context);
  if (identity == nullptr || !identity->authenticated) {
    return std::nullopt;
  }
  RoleInfo role;
  if (!store.GetRoleById(identity->role_id, role)) {
    return std::nullopt;
  }
  if (!role.can_login) {
    return std::nullopt;
  }
  return role;
}

RoleInfo RequireSessionRole(ClientContext& context, MetadataStore& store, std::string_view action) {
  const auto* identity = FindSessionIdentity(context);
  if (identity == nullptr || !identity->authenticated) {
    LogDenial(context, AuthorizationRoleName(context), "operation", 0, "SESSION");
    throw Denied(std::string(action) + " requires an authenticated session");
  }
  RoleInfo role;
  if (!store.GetRoleById(identity->role_id, role)) {
    LogDenial(context, AuthorizationRoleName(context), "operation", 0, "SESSION");
    throw Denied(std::string(action) + " is refused because the session role no longer exists");
  }
  if (!role.can_login) {
    LogDenial(context, role.name, "operation", 0, "SESSION");
    throw Denied(std::string(action) + " is refused because the session role cannot log in");
  }
  return role;
}

std::string TableDisplayName(const TableCatalogEntry& entry) {
  return entry.catalog.GetName().GetIdentifierName() + "." + entry.schema.name.GetIdentifierName() +
         "." + entry.name.GetIdentifierName();
}

std::optional<int64_t> ResolveHyleonTableId(MetadataStore& store, const TableCatalogEntry* entry) {
  if (entry == nullptr) {
    return std::nullopt;
  }
  if (const auto* lance_entry = dynamic_cast<const duckdb::LanceTableEntry*>(entry)) {
    if (lance_entry->RegistryTableId() > 0) {
      return lance_entry->RegistryTableId();
    }
  }
  ResolvedTableEntry resolved;
  if (hyleon::metadata::ResolveCatalogTable(store, entry->catalog.GetName().GetIdentifierName(),
                                            entry->schema.name.GetIdentifierName(),
                                            entry->name.GetIdentifierName(), resolved)) {
    return resolved.table.id;
  }
  return std::nullopt;
}

bool IsNonHyleonInternalTable(const TableCatalogEntry& entry) {
  const std::string catalog = LowerAscii(entry.catalog.GetName().GetIdentifierName());
  const std::string schema = LowerAscii(entry.schema.name.GetIdentifierName());
  if (entry.temporary || catalog == "temp" || catalog == "system" || catalog == "pg_catalog" ||
      catalog == "information_schema" || schema == "pg_catalog" || schema == "information_schema") {
    return true;
  }
  return false;
}

bool IsSensitiveSetting(std::string_view raw_name) {
  const std::string name = LowerAscii(raw_name);
  if (StartsWith(name, "hyleon_")) {
    return true;
  }
  if (name == "active_grammar_extensions" || StartsWith(name, "active_grammar")) {
    return true;
  }
  if (StartsWith(name, "allow_") || StartsWith(name, "autoinstall_") ||
      StartsWith(name, "autoload_") || StartsWith(name, "extension_") ||
      StartsWith(name, "secret_")) {
    return true;
  }
  if (name == "enable_external_access" || name == "enable_macros" || name == "home_directory" ||
      name == "temp_directory" || name == "dynamic_library_path" ||
      name == "storage_compatibility_version" || name == "default_secret_storage") {
    return true;
  }
  return false;
}

bool IsExternalTableFunction(const std::string& name) {
  if (name == "glob" || name == "which_secret") {
    return true;
  }
  if (StartsWith(name, "read_") || StartsWith(name, "parquet_") || StartsWith(name, "csv_") ||
      StartsWith(name, "json_") || StartsWith(name, "ndjson_") || StartsWith(name, "iceberg_") ||
      StartsWith(name, "delta_") || StartsWith(name, "httpfs") || StartsWith(name, "http_") ||
      StartsWith(name, "s3") || StartsWith(name, "hive_") || StartsWith(name, "sqlite_") ||
      StartsWith(name, "postgres_") || StartsWith(name, "mysql_") || StartsWith(name, "excel_") ||
      StartsWith(name, "st_") || StartsWith(name, "mcap_")) {
    return true;
  }
  if (name == "segment_frames" || name == "video_probe" || StartsWith(name, "lance_")) {
    return true;
  }
  if (EndsWith(name, "_scan")) {
    return true;
  }
  if (name.find("secret") != std::string::npos || name.find("attach") != std::string::npos) {
    return true;
  }
  return false;
}

bool IsSuperuserOnlyInternalFunction(const std::string& name) {
  return name == "__hyleon_role_list" || name == "__hyleon_role_member_list" ||
         name == "__hyleon_privilege_list" || name == "__hyleon_bootstrap_role" ||
         name == "__hyleon_create_function" || name == "__hyleon_drop_function" ||
         name == "__hyleon_restore_functions";
}

bool IsAllowedInternalFunction(const std::string& name) {
  static const std::unordered_set<std::string> allowed = {
      "__hyleon_database_list",
      "__hyleon_index_list",
      "__hyleon_functions",
      "__hyleon_database_size_bytes",
      "__hyleon_dropped_column_bigint",
      "__hyleon_dropped_columns",
      "__hyleon_dropped_columns_count",
      "__hyleon_dropped_column_text",
      "__hyleon_has_database_privilege",
      "__hyleon_has_schema_privilege",
      "__hyleon_has_table_privilege",
      "__hyleon_index_registry",
      "__hyleon_registry_acl",
      "__hyleon_registry_bigint",
      "__hyleon_registry_count",
      "__hyleon_registry_text",
      "__hyleon_relation_fragments",
      "__hyleon_relation_fragments_json",
      "__hyleon_relation_index_bytes",
      "__hyleon_relation_reclaimable_bytes",
      "__hyleon_relation_registry",
      "__hyleon_relation_rows",
      "__hyleon_relation_size_bytes",
      "__hyleon_relation_total_bytes",
      "__hyleon_relation_version",
      "__hyleon_role_bigint",
      "__hyleon_role_member_bigint",
      "__hyleon_role_members",
      "__hyleon_role_members_count",
      "__hyleon_roles",
      "__hyleon_roles_count",
      "__hyleon_role_text",
      "__hyleon_stats_count",
      "__hyleon_stats_double",
      "__hyleon_stats_text",
      "__hyleon_create_table",
      "__hyleon_analyze_table",
      "__hyleon_create_database",
      "__hyleon_drop_database",
      "__hyleon_restore_database",
      "__hyleon_purge_database",
      "__hyleon_restore_schema",
      "__hyleon_purge_schema",
      "__hyleon_register_table",
      "__hyleon_restore_table",
      "__hyleon_purge_table",
      "__hyleon_set_table_schema",
      "__hyleon_set_table_location",
      "__hyleon_swap_tables",
      "__hyleon_set_statistics_retention",
      "__hyleon_add_partition_metadata",
      "__hyleon_enable_mem_wal",
      "__hyleon_drop_index",
      "__hyleon_create_role",
      "__hyleon_alter_role",
      "__hyleon_drop_role",
      "__hyleon_grant_role",
      "__hyleon_revoke_role",
      "__hyleon_grant_privilege",
      "__hyleon_revoke_privilege",
      "__hyleon_alter_owner",
      "__hyleon_rename_role",
      "__hyleon_reassign_owned",
      "__hyleon_drop_owned",
      "__lance_compact_files",
      "__lance_cleanup_old_versions",
      "__lance_create_index_plan",
      "__lance_apply_index_change",
      "__lance_drop_index_table",
      "__lance_exec",
      "__lance_maintenance",
      "__lance_scan",
      "__lance_table_scan",
      "__lance_namespace_scan",
  };
  return allowed.count(name) != 0;
}

struct SkipTarget {
  const TableCatalogEntry* entry = nullptr;
  int64_t table_id = 0;
  bool used = false;
};

struct AuthorizationState {
  ClientContext& context;
  MetadataStore& store;
  int64_t role_id = 0;
  std::string role_name;
  std::vector<int64_t> effective_roles;
  std::unordered_set<const LogicalOperator*> visited;
  std::string statement;
};

[[noreturn]] void ThrowStateDenied(const AuthorizationState& state, std::string_view object_type,
                                   int64_t object_id, std::string_view privilege,
                                   const std::string& message) {
  hyleon::pgwire::LogAuthorizationDenied(state.role_name, object_type, object_id, privilege,
                                         state.statement);
  throw Denied(message);
}

bool EffectiveRolesContain(const std::vector<int64_t>& roles, int64_t role_id) {
  return std::find(roles.begin(), roles.end(), role_id) != roles.end();
}

bool CheckExplicitPrivilege(MetadataStore& store, const std::vector<int64_t>& effective_roles,
                            std::string_view object_type, int64_t object_id,
                            std::string_view privilege) {
  const std::string wanted = UpperAscii(privilege);
  for (const auto& entry : store.ListPrivileges(object_type, object_id)) {
    if (UpperAscii(entry.privilege) == wanted &&
        EffectiveRolesContain(effective_roles, entry.role_id)) {
      return true;
    }
  }
  return false;
}

void RequireStatePrivilege(AuthorizationState& state, std::string_view object_type,
                           int64_t object_id, std::string_view privilege,
                           const std::string& action);

void RequireTableSchemaUsage(AuthorizationState& state, int64_t table_id,
                             const std::string& action) {
  TableInfo table;
  if (state.store.GetTableById(table_id, table) && table.schema_id > 0) {
    RequireStatePrivilege(state, "schema", table.schema_id, "USAGE", action);
  }
}

void RequireStatePrivilege(AuthorizationState& state, std::string_view object_type,
                           int64_t object_id, std::string_view privilege,
                           const std::string& action) {
  if (object_type == "table") {
    RequireTableSchemaUsage(state, object_id, action);
  }
  if (IsObjectOwner(state.store, state.role_id, object_type, object_id)) {
    return;
  }
  if (CheckExplicitPrivilege(state.store, state.effective_roles, object_type, object_id,
                             privilege)) {
    return;
  }
  const std::string privilege_text = UpperAscii(privilege);
  ThrowStateDenied(state, object_type, object_id, privilege_text,
                   action + " requires " + privilege_text + " privilege on " +
                       std::string(object_type) + " " + std::to_string(object_id));
}

void RequireTargetPrivilege(AuthorizationState& state, const TableCatalogEntry& entry,
                            std::string_view privilege, const std::string& action) {
  const auto table_id = ResolveHyleonTableId(state.store, &entry);
  if (table_id) {
    RequireStatePrivilege(state, "table", *table_id, privilege, action);
    return;
  }
  if (!IsNonHyleonInternalTable(entry)) {
    ThrowStateDenied(state, "table", 0, UpperAscii(privilege),
                     action + " is refused for table \"" + TableDisplayName(entry) +
                         "\" because it is not a registered Hyleon table");
  }
}

void AuthorizeLogicalGet(AuthorizationState& state, const duckdb::LogicalGet& get,
                         SkipTarget* skip) {
  const TableCatalogEntry* entry = get.GetTable().get();
  if (entry == nullptr) {
    if (const auto* scan = dynamic_cast<const duckdb::LanceScanBindData*>(get.bind_data.get())) {
      if (scan->table_entry) {
        entry = scan->table_entry.get();
      }
    }
  }
  if (entry != nullptr) {
    const auto table_id = ResolveHyleonTableId(state.store, entry);
    if (table_id) {
      const bool is_skip_entry = skip != nullptr && !skip->used &&
                                 ((skip->entry != nullptr && skip->entry == entry) ||
                                  (skip->table_id > 0 && skip->table_id == *table_id));
      if (is_skip_entry) {
        skip->used = true;
        return;
      }
      RequireStatePrivilege(state, "table", *table_id, "SELECT",
                            "SELECT from table \"" + TableDisplayName(*entry) + "\"");
      return;
    }
    if (IsNonHyleonInternalTable(*entry)) {
      return;
    }
    ThrowStateDenied(
        state, "table", 0, "SELECT",
        "table \"" + TableDisplayName(*entry) + "\" is not a registered Hyleon object");
  }

  const std::string raw_name = get.function.GetName().GetIdentifierName();
  const std::string name = LowerAscii(raw_name);
  if (StartsWith(name, "__hyleon_")) {
    if (IsSuperuserOnlyInternalFunction(name) || !IsAllowedInternalFunction(name)) {
      ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                       "internal function \"" + raw_name + "\" requires a superuser");
    }
    return;
  }
  if (StartsWith(name, "__lance_")) {
    if (IsAllowedInternalFunction(name)) {
      return;
    }
    ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                     "direct Lance access through \"" + raw_name + "\" requires a superuser");
  }
  if (IsExternalTableFunction(name)) {
    ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                     "external table function \"" + raw_name + "\" requires a superuser");
  }
}

void AuthorizeLogicalCreate(AuthorizationState& state, LogicalOperator& op) {
  if (auto* create = dynamic_cast<duckdb::LogicalCreate*>(&op)) {
    if (op.type == LogicalOperatorType::LOGICAL_CREATE_MACRO && create->info != nullptr &&
        create->info->temporary) {
      return;
    }
    if (create->info != nullptr && (create->info->type == CatalogType::TABLE_ENTRY ||
                                    create->info->type == CatalogType::SCHEMA_ENTRY)) {
      return;
    }
  } else if (op.type == LogicalOperatorType::LOGICAL_CREATE_TABLE) {
    return;
  }
  ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                   "this CREATE statement requires a superuser");
}

void AuthorizeLogicalDrop(AuthorizationState& state, LogicalOperator& op) {
  auto& drop = op.Cast<duckdb::LogicalDrop>();
  if (drop.info != nullptr && (drop.info->type == CatalogType::TABLE_ENTRY ||
                               drop.info->type == CatalogType::SCHEMA_ENTRY)) {
    return;
  }
  ThrowStateDenied(state, "operation", 0, "SUPERUSER", "this DROP statement requires a superuser");
}

void AuthorizeLogicalAlter(AuthorizationState& state, LogicalOperator& op) {
  auto& alter = op.Cast<duckdb::LogicalAlter>();
  if (alter.info != nullptr) {
    const auto catalog_type = alter.info->GetCatalogType();
    if (catalog_type == CatalogType::TABLE_ENTRY || catalog_type == CatalogType::SCHEMA_ENTRY) {
      return;
    }
  }
  ThrowStateDenied(state, "operation", 0, "SUPERUSER", "this ALTER statement requires a superuser");
}

void AuthorizeLogicalCreateIndex(AuthorizationState& state, LogicalOperator& op) {
  auto& create_index = op.Cast<duckdb::LogicalCreateIndex>();
  const auto table_id = ResolveHyleonTableId(state.store, &create_index.table);
  if (table_id) {
    RequireTableSchemaUsage(
        state, *table_id, "CREATE INDEX on table \"" + TableDisplayName(create_index.table) + "\"");
    if (IsObjectOwner(state.store, state.role_id, "table", *table_id)) {
      return;
    }
    ThrowStateDenied(state, "table", *table_id, "OWNER",
                     "CREATE INDEX on table \"" + TableDisplayName(create_index.table) +
                         "\" requires table ownership");
  }
  if (!IsNonHyleonInternalTable(create_index.table)) {
    ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                     "CREATE INDEX on table \"" + TableDisplayName(create_index.table) +
                         "\" requires a superuser");
  }
}

void AuthorizeLogicalVacuum(AuthorizationState& state, LogicalOperator& op) {
  auto& vacuum = op.Cast<duckdb::LogicalVacuum>();
  if (!vacuum.HasTable()) {
    return;
  }
  auto& table = vacuum.GetTable();
  const auto table_id = ResolveHyleonTableId(state.store, &table);
  if (table_id) {
    RequireTableSchemaUsage(state, *table_id,
                            "VACUUM or ANALYZE on table \"" + TableDisplayName(table) + "\"");
    if (IsObjectOwner(state.store, state.role_id, "table", *table_id)) {
      return;
    }
    ThrowStateDenied(
        state, "table", *table_id, "OWNER",
        "VACUUM or ANALYZE on table \"" + TableDisplayName(table) + "\" requires table ownership");
  }
  if (!IsNonHyleonInternalTable(table)) {
    ThrowStateDenied(
        state, "operation", 0, "SUPERUSER",
        "VACUUM or ANALYZE on table \"" + TableDisplayName(table) + "\" requires a superuser");
  }
}

void AuthorizeOperator(AuthorizationState& state, LogicalOperator& op, SkipTarget* skip);

void AuthorizeChildren(AuthorizationState& state, LogicalOperator& op, SkipTarget* skip) {
  for (auto& child : op.children) {
    if (child) {
      AuthorizeOperator(state, *child, skip);
    }
  }
}

void AuthorizeDmlTargetChildren(AuthorizationState& state, LogicalOperator& op,
                                const TableCatalogEntry& target) {
  SkipTarget target_skip;
  target_skip.entry = &target;
  target_skip.table_id = ResolveHyleonTableId(state.store, &target).value_or(0);
  AuthorizeChildren(state, op, &target_skip);
}

void AuthorizeOperator(AuthorizationState& state, LogicalOperator& op, SkipTarget* skip) {
  if (!state.visited.insert(&op).second) {
    return;
  }
  switch (op.type) {
    case LogicalOperatorType::LOGICAL_GET:
      AuthorizeLogicalGet(state, op.Cast<duckdb::LogicalGet>(), skip);
      break;
    case LogicalOperatorType::LOGICAL_INSERT: {
      auto& insert = op.Cast<duckdb::LogicalInsert>();
      RequireTargetPrivilege(state, insert.table, "INSERT",
                             "INSERT into table \"" + TableDisplayName(insert.table) + "\"");
      if (insert.on_conflict_info.action_type == duckdb::OnConflictAction::UPDATE) {
        RequireTargetPrivilege(state, insert.table, "UPDATE",
                               "UPDATE on table \"" + TableDisplayName(insert.table) + "\"");
      }
      AuthorizeChildren(state, op, skip);
      return;
    }
    case LogicalOperatorType::LOGICAL_UPDATE: {
      auto& update = op.Cast<duckdb::LogicalUpdate>();
      RequireTargetPrivilege(state, update.table, "UPDATE",
                             "UPDATE on table \"" + TableDisplayName(update.table) + "\"");
      AuthorizeDmlTargetChildren(state, op, update.table);
      return;
    }
    case LogicalOperatorType::LOGICAL_DELETE: {
      auto& remove = op.Cast<duckdb::LogicalDelete>();
      const std::string_view privilege = DeletePrivilege(state.context);
      const std::string action =
          privilege == "TRUNCATE" ? "TRUNCATE table \"" + TableDisplayName(remove.table) + "\""
                                  : "DELETE from table \"" + TableDisplayName(remove.table) + "\"";
      RequireTargetPrivilege(state, remove.table, privilege, action);
      AuthorizeDmlTargetChildren(state, op, remove.table);
      return;
    }
    case LogicalOperatorType::LOGICAL_MERGE_INTO: {
      auto& merge = op.Cast<duckdb::LogicalMergeInto>();
      const std::string table_name = TableDisplayName(merge.table);
      bool update_required = false;
      bool delete_required = false;
      bool insert_required = false;
      for (auto& entry : merge.actions) {
        for (auto& action : entry.second) {
          if (action == nullptr) {
            continue;
          }
          switch (action->action_type) {
            case duckdb::MergeActionType::MERGE_UPDATE:
              update_required = true;
              break;
            case duckdb::MergeActionType::MERGE_DELETE:
              delete_required = true;
              break;
            case duckdb::MergeActionType::MERGE_INSERT:
              insert_required = true;
              break;
            default:
              break;
          }
        }
      }
      if (update_required) {
        RequireTargetPrivilege(state, merge.table, "UPDATE",
                               "UPDATE on table \"" + table_name + "\"");
      }
      if (delete_required) {
        RequireTargetPrivilege(state, merge.table, "DELETE",
                               "DELETE from table \"" + table_name + "\"");
      }
      if (insert_required) {
        RequireTargetPrivilege(state, merge.table, "INSERT",
                               "INSERT into table \"" + table_name + "\"");
      }
      AuthorizeChildren(state, op, nullptr);
      return;
    }
    case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
      AuthorizeChildren(state, op, skip);
      ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                       "COPY TO an external file requires a superuser");
    case LogicalOperatorType::LOGICAL_ATTACH:
    case LogicalOperatorType::LOGICAL_DETACH:
      ThrowStateDenied(state, "operation", 0, "SUPERUSER", "ATTACH and DETACH require a superuser");
    case LogicalOperatorType::LOGICAL_LOAD:
    case LogicalOperatorType::LOGICAL_UPDATE_EXTENSIONS:
      ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                       "loading extensions requires a superuser");
    case LogicalOperatorType::LOGICAL_CREATE_SECRET:
      ThrowStateDenied(state, "operation", 0, "SUPERUSER", "creating secrets requires a superuser");
    case LogicalOperatorType::LOGICAL_COPY_DATABASE:
    case LogicalOperatorType::LOGICAL_EXPORT:
      ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                       "copying or exporting databases requires a superuser");
    case LogicalOperatorType::LOGICAL_CONNECT:
    case LogicalOperatorType::LOGICAL_DISCONNECT:
      ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                       "CONNECT and DISCONNECT require a superuser");
    case LogicalOperatorType::LOGICAL_EXTERNAL_RESOURCE:
      ThrowStateDenied(state, "operation", 0, "SUPERUSER",
                       "external resources require a superuser");
    case LogicalOperatorType::LOGICAL_SET: {
      auto& set = op.Cast<duckdb::LogicalSet>();
      if (IsSensitiveSetting(set.name.GetIdentifierName())) {
        ThrowStateDenied(
            state, "operation", 0, "SUPERUSER",
            "changing setting \"" + set.name.GetIdentifierName() + "\" requires a superuser");
      }
      break;
    }
    case LogicalOperatorType::LOGICAL_RESET: {
      auto& reset = op.Cast<duckdb::LogicalReset>();
      if (IsSensitiveSetting(reset.name.GetIdentifierName())) {
        ThrowStateDenied(
            state, "operation", 0, "SUPERUSER",
            "resetting setting \"" + reset.name.GetIdentifierName() + "\" requires a superuser");
      }
      break;
    }
    case LogicalOperatorType::LOGICAL_CREATE_TABLE:
    case LogicalOperatorType::LOGICAL_CREATE_SCHEMA:
      break;
    case LogicalOperatorType::LOGICAL_CREATE_VIEW:
    case LogicalOperatorType::LOGICAL_CREATE_SEQUENCE:
    case LogicalOperatorType::LOGICAL_CREATE_MACRO:
    case LogicalOperatorType::LOGICAL_CREATE_TYPE:
    case LogicalOperatorType::LOGICAL_CREATE_TRIGGER:
      AuthorizeLogicalCreate(state, op);
      break;
    case LogicalOperatorType::LOGICAL_CREATE_INDEX:
      AuthorizeLogicalCreateIndex(state, op);
      break;
    case LogicalOperatorType::LOGICAL_DROP:
      AuthorizeLogicalDrop(state, op);
      break;
    case LogicalOperatorType::LOGICAL_ALTER:
      AuthorizeLogicalAlter(state, op);
      break;
    case LogicalOperatorType::LOGICAL_VACUUM:
      AuthorizeLogicalVacuum(state, op);
      break;
    default:
      if (dynamic_cast<duckdb::LogicalCreate*>(&op) != nullptr) {
        AuthorizeLogicalCreate(state, op);
      }
      break;
  }
  AuthorizeChildren(state, op, skip);
}

void AuthorizeBoundPlan(AuthorizationState& state, const duckdb::BoundStatement& statement) {
  if (statement.plan) {
    AuthorizeOperator(state, *statement.plan, nullptr);
  }
  for (const auto& child : statement.extra_info.bound_children) {
    AuthorizeBoundPlan(state, child);
  }
}

}
bool IsInternalSession(ClientContext& context) {
  const auto* identity = FindSessionIdentity(context);
  if (identity == nullptr) {
    return true;
  }
  if (identity->admin) {
    return true;
  }
  if (identity->authenticated && identity->role_id <= 0) {
    return true;
  }
  return false;
}

std::optional<RoleInfo> CurrentRole(ClientContext& context) {
  if (IsInternalSession(context)) {
    return std::nullopt;
  }
  auto& store = RequireMetadataStore(context);
  return ResolveSessionRole(context, store);
}

std::optional<int64_t> CurrentRoleId(ClientContext& context) {
  const auto role = CurrentRole(context);
  if (!role) {
    return std::nullopt;
  }
  return role->id;
}

MetadataStore& RequireMetadataStore(ClientContext& context) {
  try {
    if (!duckdb::MetadataStoreConfigured(context)) {
      throw PermissionException("permission denied: the metadata store is not configured");
    }
    return duckdb::GetAuthMetadataStore(context);
  } catch (const PermissionException&) {
    LogDenial(context, AuthorizationRoleName(context), "operation", 0, "METADATA");
    throw;
  } catch (const std::exception& error) {
    LogDenial(context, AuthorizationRoleName(context), "operation", 0, "METADATA");
    throw PermissionException("permission denied: the metadata store is unavailable: " +
                              std::string(error.what()));
  }
}

bool IsSuperuser(ClientContext& context) {
  if (IsInternalSession(context)) {
    return true;
  }
  const auto role = CurrentRole(context);
  return role && role->superuser;
}

void RequireSuperuser(ClientContext& context, std::string_view action) {
  if (IsInternalSession(context)) {
    return;
  }
  auto& store = RequireMetadataStore(context);
  const auto role = RequireSessionRole(context, store, action);
  if (role.superuser) {
    return;
  }
  ThrowDenied(context, role.name, "operation", 0, "SUPERUSER",
              std::string(action) + " requires a superuser");
}

std::vector<int64_t> EffectiveRoleIds(MetadataStore& store, int64_t role_id) {
  std::vector<int64_t> result;
  if (role_id <= 0) {
    return result;
  }
  const auto members = store.ListRoleMembers();
  std::unordered_set<int64_t> seen;
  std::vector<int64_t> pending{role_id};
  for (size_t index = 0; index < pending.size(); index++) {
    const int64_t current = pending[index];
    if (current <= 0 || !seen.insert(current).second) {
      continue;
    }
    result.push_back(current);
    for (const auto& member : members) {
      if (member.member_id == current) {
        pending.push_back(member.role_id);
      }
    }
  }
  return result;
}

bool RoleHasPrivilege(MetadataStore& store, int64_t role_id, std::string_view object_type,
                      int64_t object_id, std::string_view privilege) {
  ValidateObjectType(object_type);
  if (role_id <= 0) {
    return false;
  }
  const auto effective_roles = EffectiveRoleIds(store, role_id);
  return CheckExplicitPrivilege(store, effective_roles, object_type, object_id, privilege);
}

bool HasPrivilege(ClientContext& context, std::string_view object_type, int64_t object_id,
                  std::string_view privilege) {
  ValidateObjectType(object_type);
  if (IsInternalSession(context)) {
    return true;
  }
  auto& store = RequireMetadataStore(context);
  const auto role = ResolveSessionRole(context, store);
  if (!role) {
    return false;
  }
  if (role->superuser) {
    return true;
  }
  if (IsObjectOwner(store, role->id, object_type, object_id)) {
    return true;
  }
  return RoleHasPrivilege(store, role->id, object_type, object_id, privilege);
}

bool IsObjectOwner(MetadataStore& store, int64_t role_id, std::string_view object_type,
                   int64_t object_id) {
  ValidateObjectType(object_type);
  if (role_id <= 0) {
    return false;
  }
  if (object_type == "catalog") {
    CatalogInfo catalog;
    return store.GetCatalogById(object_id, catalog) && catalog.owner_id == role_id;
  }
  if (object_type == "schema") {
    SchemaInfo schema;
    return store.GetSchemaById(object_id, schema) && schema.owner_id == role_id;
  }
  TableInfo table;
  return store.GetTableById(object_id, table) && table.owner_id == role_id;
}

void RequirePrivilege(ClientContext& context, std::string_view object_type, int64_t object_id,
                      std::string_view privilege, std::string_view action);

void RequireRuntimeTableSchemaUsage(ClientContext& context, MetadataStore& store, int64_t table_id,
                                    std::string_view action) {
  TableInfo table;
  if (store.GetTableById(table_id, table) && table.schema_id > 0) {
    RequirePrivilege(context, "schema", table.schema_id, "USAGE", action);
  }
}

void RequirePrivilege(ClientContext& context, std::string_view object_type, int64_t object_id,
                      std::string_view privilege, std::string_view action) {
  ValidateObjectType(object_type);
  if (IsInternalSession(context)) {
    return;
  }
  auto& store = RequireMetadataStore(context);
  const auto role = RequireSessionRole(context, store, action);
  if (role.superuser) {
    return;
  }
  if (object_type == "table") {
    RequireRuntimeTableSchemaUsage(context, store, object_id, action);
  }
  if (IsObjectOwner(store, role.id, object_type, object_id)) {
    return;
  }
  if (RoleHasPrivilege(store, role.id, object_type, object_id, privilege)) {
    return;
  }
  const std::string privilege_text = UpperAscii(privilege);
  ThrowDenied(context, role.name, object_type, object_id, privilege_text,
              std::string(action) + " requires " + privilege_text + " privilege on " +
                  std::string(object_type) + " " + std::to_string(object_id));
}

void RequireObjectOwner(ClientContext& context, std::string_view object_type, int64_t object_id,
                        std::string_view action) {
  ValidateObjectType(object_type);
  if (IsInternalSession(context)) {
    return;
  }
  auto& store = RequireMetadataStore(context);
  const auto role = RequireSessionRole(context, store, action);
  if (role.superuser) {
    return;
  }
  if (object_type == "table") {
    RequireRuntimeTableSchemaUsage(context, store, object_id, action);
  }
  if (IsObjectOwner(store, role.id, object_type, object_id)) {
    return;
  }
  ThrowDenied(context, role.name, object_type, object_id, "OWNER",
              std::string(action) + " requires ownership of " + std::string(object_type) + " " +
                  std::to_string(object_id));
}

std::string_view DeletePrivilege(ClientContext& context) {
  const auto* identity = FindSessionIdentity(context);
  return identity != nullptr && identity->truncate_statement ? "TRUNCATE" : "DELETE";
}

bool IsTransactionEndText(std::string_view text) {
  while (!text.empty() &&
         (std::isspace(static_cast<unsigned char>(text.front())) || text.front() == ';')) {
    text.remove_prefix(1);
  }
  std::size_t end = 0;
  while (end < text.size() && std::isalpha(static_cast<unsigned char>(text[end]))) {
    end++;
  }
  const auto word = LowerAscii(text.substr(0, end));
  if (word != "commit" && word != "end" && word != "rollback" && word != "abort") {
    return false;
  }
  while (end < text.size() &&
         (std::isspace(static_cast<unsigned char>(text[end])) || text[end] == ';')) {
    end++;
  }
  if (end == text.size()) {
    return true;
  }
  auto rest = LowerAscii(text.substr(end));
  while (!rest.empty() &&
         (std::isspace(static_cast<unsigned char>(rest.back())) || rest.back() == ';')) {
    rest.pop_back();
  }
  return rest.empty() || rest == "work" || rest == "transaction";
}

void AuthorizeBoundStatement(duckdb::PlannerExtensionInput& input,
                             duckdb::BoundStatement& statement) {
  auto& context = input.context;
  auto& statement_state = *context.registered_state->GetOrCreate<AuthorizationStatementState>(
      kAuthorizationStatementKey);
  statement_state.statement = context.GetCurrentQuery();
  if (IsInternalSession(context)) {
    return;
  }
  if (IsTransactionEndText(statement_state.statement)) {
    return;
  }
  auto& store = RequireMetadataStore(context);
  const auto role = RequireSessionRole(context, store, "the statement");
  if (role.superuser) {
    return;
  }
  AuthorizationState state{context,
                           store,
                           role.id,
                           role.name,
                           EffectiveRoleIds(store, role.id),
                           {},
                           CurrentAuthorizationStatement(context)};
  AuthorizeBoundPlan(state, statement);
}

}
