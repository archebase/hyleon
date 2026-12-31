#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace hyleon::pgwire {

inline constexpr std::array<std::pair<std::string_view, uint32_t>, 29> kPgCatalogOids = {{
    {"pg_am", 2601},          {"pg_attrdef", 2604},    {"pg_attribute", 1249},
    {"pg_cast", 2605},        {"pg_class", 1259},      {"pg_collation", 3456},
    {"pg_constraint", 2606},  {"pg_database", 1262},   {"pg_depend", 2608},
    {"pg_description", 2609}, {"pg_enum", 3501},       {"pg_extension", 3079},
    {"pg_index", 2610},       {"pg_inherits", 2611},   {"pg_namespace", 2615},
    {"pg_opclass", 2616},     {"pg_operator", 2617},   {"pg_policy", 3256},
    {"pg_proc", 1255},        {"pg_rewrite", 2618},    {"pg_roles", 12000},
    {"pg_sequence", 2224},    {"pg_settings", 12104},  {"pg_statistic_ext", 3381},
    {"pg_tables", 12033},     {"pg_tablespace", 1213}, {"pg_trigger", 2620},
    {"pg_type", 1247},        {"pg_views", 12028},
}};

inline std::optional<uint32_t> PgCatalogOid(std::string_view name) {
  for (const auto& [catalog_name, oid] : kPgCatalogOids) {
    if (catalog_name == name) {
      return oid;
    }
  }
  return std::nullopt;
}

}
