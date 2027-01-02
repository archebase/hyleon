#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "hyleon/common/text/identifier_char.hpp"

namespace hyleon::common {

inline constexpr const char* kHelperCatalogName = "__hyleon_internal_helpers";
inline constexpr const char* kHelperSchemaName = "main";
inline constexpr const char* kScanSchemaName = "main";
inline constexpr const char* kScanFunctionName = "__lance_scan";

inline constexpr std::array<const char*, 59> kHelperNames = {
    "__hyleon_dag_queries",
    "__hyleon_dag_query_exchanges",
    "__hyleon_dag_query_stages",
    "__hyleon_dag_query_tasks",
    "__hyleon_bootstrap_role",
    "__hyleon_column_list",
    "__hyleon_create_table",
    "__hyleon_database_size_bytes",
    "__hyleon_dropped_column_bigint",
    "__hyleon_dropped_column_text",
    "__hyleon_dropped_columns_count",
    "__hyleon_has_database_privilege",
    "__hyleon_has_schema_privilege",
    "__hyleon_has_table_privilege",
    "__hyleon_index_bigint",
    "__hyleon_index_count",
    "__hyleon_index_fragments",
    "__hyleon_index_text",
    "__hyleon_integral_numeric",
    "__hyleon_json_array_values",
    "__hyleon_jsonb_path",
    "__hyleon_numeric",
    "__hyleon_privilege_list",
    "__hyleon_regclass",
    "__hyleon_registry_acl",
    "__hyleon_registry_bigint",
    "__hyleon_registry_count",
    "__hyleon_registry_text",
    "__hyleon_regnamespace",
    "__hyleon_regproc",
    "__hyleon_regtype",
    "__hyleon_relation_fragments",
    "__hyleon_relation_fragments_json",
    "__hyleon_relation_has_index",
    "__hyleon_relation_index_bytes",
    "__hyleon_relation_reclaimable_bytes",
    "__hyleon_relation_rows",
    "__hyleon_relation_size_bytes",
    "__hyleon_relation_total_bytes",
    "__hyleon_relation_version",
    "__hyleon_role_bigint",
    "__hyleon_role_list",
    "__hyleon_role_member_bigint",
    "__hyleon_role_member_list",
    "__hyleon_role_members",
    "__hyleon_role_members_count",
    "__hyleon_role_text",
    "__hyleon_roles",
    "__hyleon_roles_count",
    "__hyleon_stats_count",
    "__hyleon_stats_double",
    "__hyleon_stats_text",
    "__hyleon_sum_numeric_quotient",
    "__hyleon_table_bigint",
    "__hyleon_table_count",
    "__hyleon_table_fragments",
    "__hyleon_table_has_index",
    "__hyleon_table_oid",
    "__hyleon_table_text",
};

inline std::string QualifiedFunction(const char* catalog, const char* schema, const char* name) {
  return "\"" + std::string(catalog) + "\"." + schema + "." + name;
}

inline std::string HelperFunctionSql(const char* name) {
  return QualifiedFunction(kHelperCatalogName, kHelperSchemaName, name);
}

inline bool IsHelperName(std::string_view name) {
  return name.starts_with("__hyleon_");
}

inline std::string QualifyHelperSql(std::string sql) {
  std::string result;
  result.reserve(sql.size() + 64);
  bool single_quoted = false;
  bool double_quoted = false;
  for (size_t i = 0; i < sql.size();) {
    const char c = sql[i];
    if (!single_quoted && !double_quoted) {
      const bool boundary = i == 0 || !::hyleon::common::IsIdentifierChar(sql[i - 1]);
      if (boundary && sql.compare(i, 11, "pg_catalog.") == 0) {
        const size_t name_start = i + 11;
        for (const auto* name : kHelperNames) {
          const std::string_view candidate(name);
          if (sql.compare(name_start, candidate.size(), candidate) == 0 &&
              (name_start + candidate.size() == sql.size() ||
               !::hyleon::common::IsIdentifierChar(sql[name_start + candidate.size()]))) {
            result += HelperFunctionSql(name);
            i = name_start + candidate.size();
            goto next;
          }
        }
      }
      if (boundary) {
        for (const auto* name : kHelperNames) {
          const std::string_view candidate(name);
          if (sql.compare(i, candidate.size(), candidate) == 0 &&
              (i + candidate.size() == sql.size() ||
               !::hyleon::common::IsIdentifierChar(sql[i + candidate.size()])) &&
              (i == 0 || sql[i - 1] != '.')) {
            result += HelperFunctionSql(name);
            i += candidate.size();
            goto next;
          }
        }
      }
    }
    if (c == '\'' && !double_quoted) {
      if (single_quoted && i + 1 < sql.size() && sql[i + 1] == '\'') {
        result += "''";
        i += 2;
        continue;
      }
      single_quoted = !single_quoted;
    } else if (c == '"' && !single_quoted) {
      if (double_quoted && i + 1 < sql.size() && sql[i + 1] == '"') {
        result += "\"\"";
        i += 2;
        continue;
      }
      double_quoted = !double_quoted;
    }
    result.push_back(c);
    i++;
  next:;
  }
  return result;
}

}
