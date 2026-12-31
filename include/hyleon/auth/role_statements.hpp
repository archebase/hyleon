#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "duckdb.hpp"
#include "duckdb/parser/parser_extension.hpp"

namespace hyleon::auth {

using duckdb::ExtensionLoader;
using duckdb::ParserExtension;
using duckdb::ParserExtensionParseData;
using duckdb::unique_ptr;

enum class HyleonRoleObjectKind : uint8_t { Catalog, Schema, Table };

struct HyleonRoleParseData final : public ParserExtensionParseData {
  enum class Kind : uint8_t {
    CreateRole,
    AlterRole,
    DropRole,
    GrantRole,
    RevokeRole,
    GrantPrivilege,
    RevokePrivilege,
    AlterOwner,
    RenameRole,
    ReassignOwned,
    DropOwned
  };

  Kind kind = Kind::CreateRole;
  HyleonRoleObjectKind object_kind = HyleonRoleObjectKind::Catalog;
  std::string role;
  std::string member;
  std::string catalog;
  std::string schema;
  std::string table;
  std::vector<std::string> privileges;
  std::optional<bool> can_login;
  std::optional<bool> superuser;
  bool password_set = false;
  bool password_null = false;
  std::string password;
  std::string new_name;
  std::vector<std::string> roles;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override;
  [[nodiscard]] std::string ToString() const override;
};

ParserExtension HyleonRoleParserExtension();
void InitializeHyleonRolePlan();
void RegisterHyleonRoleStatements(ExtensionLoader& loader);

}
