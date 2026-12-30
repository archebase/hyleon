#include "hyleon/pgwire/catalog_display.hpp"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/catalog/default/default_functions.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include "../detail/catalog_display_internal.hpp"
#include "hyleon/pgwire/catalog_internal.hpp"

namespace hyleon::pgwire {

using namespace detail;

namespace detail {

std::string PgNamespaceSelect() {
  const std::string engine_schemas =
      "(SELECT database_name, schema_name, oid AS schema_oid FROM duckdb_schemas() "
      "WHERE database_name = current_database())";
  const std::string registry_schemas =
      "(SELECT catalog_name, object_name, location, state, object_id, owner_id, acl "
      "FROM pg_catalog." +
      std::string(kRelationRegistryView) +
      " WHERE object_type = 'schema' AND catalog_name = current_database())";
  return "SELECT schemas.schema_oid AS oid, schemas.schema_name AS nspname, "
         "COALESCE(relations.owner_id, 1::OID) AS nspowner, "
         "relations.acl AS nspacl, relations.location AS location, "
         "COALESCE(relations.state, 'live') AS state, "
         "schemas.database_name AS catalog_name FROM " +
         engine_schemas + " AS schemas LEFT JOIN " + registry_schemas +
         " AS relations ON relations.catalog_name = schemas.database_name AND "
         "relations.object_name = schemas.schema_name "
         "UNION ALL SELECT " +
         RegistryOidExpression("relations.object_id") +
         " AS oid, relations.object_name AS nspname, COALESCE(relations.owner_id, 1::OID) AS "
         "nspowner, relations.acl AS nspacl, relations.location AS location, "
         "relations.state AS state, relations.catalog_name AS catalog_name FROM " +
         registry_schemas +
         " AS relations WHERE relations.state = 'live' AND NOT EXISTS (SELECT 1 FROM " +
         engine_schemas +
         " AS engine WHERE engine.database_name = relations.catalog_name AND "
         "engine.schema_name = relations.object_name)";
}

std::string NormalizePrivilegeText(std::string value) {
  size_t begin = 0;
  while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    begin++;
  }
  size_t end = value.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0) {
    end--;
  }
  value = value.substr(begin, end - begin);
  for (char& character : value) {
    if (character >= 'a' && character <= 'z') {
      character = static_cast<char>(character - 'a' + 'A');
    }
  }
  return value;
}

const std::vector<std::pair<std::string, char>>& PrivilegeOrder(const std::string& object_type) {
  static const std::vector<std::pair<std::string, char>> kTable = {
      {"INSERT", 'a'}, {"SELECT", 'r'}, {"UPDATE", 'w'}, {"DELETE", 'd'}, {"TRUNCATE", 'D'}};
  static const std::vector<std::pair<std::string, char>> kSchema = {{"USAGE", 'U'},
                                                                    {"CREATE", 'C'}};
  static const std::vector<std::pair<std::string, char>> kCatalog = {{"CREATE", 'C'},
                                                                     {"CONNECT", 'c'}};
  static const std::vector<std::pair<std::string, char>> kEmpty;
  if (object_type == "table") {
    return kTable;
  }
  if (object_type == "schema") {
    return kSchema;
  }
  if (object_type == "catalog") {
    return kCatalog;
  }
  return kEmpty;
}

std::string PrivilegeLetters(const std::string& object_type, const std::set<std::string>& names) {
  std::string letters;
  for (const auto& entry : PrivilegeOrder(object_type)) {
    if (names.contains(entry.first)) {
      letters.push_back(entry.second);
    }
  }
  return letters;
}

std::string AllPrivilegeLetters(const std::string& object_type) {
  std::string letters;
  for (const auto& entry : PrivilegeOrder(object_type)) {
    letters.push_back(entry.second);
  }
  return letters;
}

std::string PrivilegeTypeForRelation(const std::string& relation_type) {
  if (relation_type == "database") {
    return "catalog";
  }
  if (relation_type == "schema" || relation_type == "table") {
    return relation_type;
  }
  return {};
}

std::optional<duckdb::Value> RoleTextField(const RoleDisplay& role, const std::string& field) {
  if (field == "name") {
    return duckdb::Value(role.name);
  }
  return std::nullopt;
}

std::optional<duckdb::Value> RoleBigintValue(const RoleDisplay& role, const std::string& field) {
  if (field == "id") {
    return duckdb::Value::BIGINT(role.id);
  }
  if (field == "superuser") {
    return duckdb::Value::BIGINT(role.superuser ? 1 : 0);
  }
  if (field == "can_login") {
    return duckdb::Value::BIGINT(role.can_login ? 1 : 0);
  }
  return std::nullopt;
}

std::optional<duckdb::Value> RoleMemberBigintValue(const RoleMemberDisplay& member,
                                                   const std::string& field) {
  if (field == "id") {
    return duckdb::Value::BIGINT(member.id);
  }
  if (field == "role_id") {
    return duckdb::Value::BIGINT(member.role_id);
  }
  if (field == "member_id") {
    return duckdb::Value::BIGINT(member.member_id);
  }
  if (field == "grantor_id") {
    return duckdb::Value::BIGINT(member.grantor_id);
  }
  return std::nullopt;
}

std::optional<std::vector<std::string>> BuildAcl(duckdb::ClientContext& context,
                                                 CatalogDisplaySource& source,
                                                 const RelationDisplay& relation) {
  const std::string privilege_type = PrivilegeTypeForRelation(relation.object_type);
  if (privilege_type.empty()) {
    return std::nullopt;
  }
  auto& query_state = QueryState(context);
  const auto privileges =
      query_state.ObjectPrivileges(context, source, privilege_type, relation.object_id);
  if (privileges.empty()) {
    return std::nullopt;
  }
  const auto& roles = query_state.Roles(context, source);
  std::map<int64_t, std::string> names;
  for (const auto& role : roles) {
    names.emplace(role.id, role.name);
  }
  auto role_name = [&](int64_t id) {
    const auto found = names.find(id);
    return found == names.end() ? std::to_string(id) : found->second;
  };
  std::map<std::pair<int64_t, int64_t>, std::set<std::string>> grants;
  for (const auto& privilege : privileges) {
    grants[{privilege.role_id, privilege.grantor_id}].insert(
        NormalizePrivilegeText(privilege.privilege));
  }
  std::vector<std::string> acl;
  const std::string owner = role_name(relation.owner_id);
  acl.push_back(owner + "=" + AllPrivilegeLetters(privilege_type) + "/" + owner);
  for (const auto& entry : grants) {
    const std::string letters = PrivilegeLetters(privilege_type, entry.second);
    if (letters.empty()) {
      continue;
    }
    acl.push_back(role_name(entry.first.first) + "=" + letters + "/" +
                  role_name(entry.first.second));
  }
  return acl;
}

duckdb::ScalarFunction MakeAclAccessorFunction(const char* name,
                                               DisplayListAccess<RelationDisplay> access) {
  const auto list_type = duckdb::LogicalType::LIST(duckdb::LogicalType::VARCHAR);
  return duckdb::ScalarFunction(
      duckdb::Identifier(name), {duckdb::LogicalType::BIGINT, duckdb::LogicalType::VARCHAR},
      list_type,
      [access, list_type](duckdb::DataChunk& args, duckdb::ExpressionState& state,
                          duckdb::Vector& result) {
        auto& context = state.GetContext();
        const auto source = GetCatalogDisplaySource();
        ForEachRow(args, [&](duckdb::idx_t row) {
          const auto index = args.GetValue(0, row);
          const auto field = args.GetValue(1, row);
          const RelationDisplay* entry = nullptr;
          if (!index.IsNull() && !field.IsNull() && source) {
            entry = FindLoadedRow(context, index.GetValue<int64_t>(), access);
          }
          if (entry == nullptr || !source) {
            SetNull(result, row, list_type);
            return;
          }
          const auto acl = BuildAcl(context, *source, *entry);
          if (!acl.has_value()) {
            SetNull(result, row, list_type);
            return;
          }
          duckdb::vector<duckdb::Value> values;
          values.reserve(acl->size());
          for (const auto& item : *acl) {
            values.emplace_back(item);
          }
          result.SetValue(row,
                          duckdb::Value::LIST(duckdb::LogicalType::VARCHAR, std::move(values)));
        });
      });
}

std::vector<std::string> SplitQualifiedName(const std::string& text) {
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

std::string CurrentDatabaseName(duckdb::ClientContext& context) {
  return duckdb::DatabaseManager::TryGetDefaultDatabase(context).GetIdentifierName();
}

std::string DefaultSchemaName(duckdb::ClientContext& context) {
  auto& client_data = duckdb::ClientData::Get(context);
  if (!client_data.catalog_search_path) {
    return "public";
  }
  return client_data.catalog_search_path->GetDefault().GetSchema().GetIdentifierName();
}

const RoleDisplay* FindRole(const std::vector<RoleDisplay>& roles, const duckdb::Value& argument) {
  if (argument.IsNull()) {
    return nullptr;
  }
  if (argument.type().id() == duckdb::LogicalTypeId::VARCHAR) {
    const auto name = argument.GetValue<std::string>();
    for (const auto& role : roles) {
      if (role.name == name) {
        return &role;
      }
    }
    return nullptr;
  }
  const auto id = argument.GetValue<int64_t>();
  for (const auto& role : roles) {
    if (role.id == id) {
      return &role;
    }
  }
  return nullptr;
}

const RelationDisplay* ResolveObject(duckdb::ClientContext& context,
                                     const std::vector<RelationDisplay>& relations,
                                     PrivilegeObjectKind kind, const duckdb::Value& argument) {
  if (argument.IsNull()) {
    return nullptr;
  }
  const char* type = "database";
  if (kind == PrivilegeObjectKind::Table) {
    type = "table";
  } else if (kind == PrivilegeObjectKind::Schema) {
    type = "schema";
  }
  if (argument.type().id() != duckdb::LogicalTypeId::VARCHAR) {
    const auto oid = argument.GetValue<int64_t>();
    for (const auto& relation : relations) {
      if (relation.object_type != type) {
        continue;
      }
      if (relation.object_id == oid) {
        return &relation;
      }
      if (relation.object_id >= 2147483648LL && (relation.object_id % 2147483647LL) + 1 == oid) {
        return &relation;
      }
    }
    if (kind == PrivilegeObjectKind::Schema) {
      for (const auto& schema_entry : duckdb::Catalog::GetAllSchemas(context)) {
        const auto& entry = schema_entry.get();
        if (static_cast<int64_t>(entry.oid) != oid) {
          continue;
        }
        const auto catalog_name = entry.catalog.GetName().GetIdentifierName();
        const auto schema_name = entry.name.GetIdentifierName();
        for (const auto& relation : relations) {
          if (relation.object_type == "schema" && relation.catalog_name == catalog_name &&
              relation.object_name == schema_name) {
            return &relation;
          }
        }
      }
    }
    return nullptr;
  }
  const auto parts = SplitQualifiedName(argument.GetValue<std::string>());
  if (kind == PrivilegeObjectKind::Table) {
    std::string catalog_name = CurrentDatabaseName(context);
    std::string schema_name = DefaultSchemaName(context);
    std::string table_name;
    if (parts.size() == 1) {
      table_name = parts[0];
    } else if (parts.size() == 2) {
      schema_name = parts[0];
      table_name = parts[1];
    } else if (parts.size() == 3) {
      catalog_name = parts[0];
      schema_name = parts[1];
      table_name = parts[2];
    } else {
      return nullptr;
    }
    for (const auto& relation : relations) {
      if (relation.object_type == "table" && relation.catalog_name == catalog_name &&
          relation.schema_name == schema_name && relation.object_name == table_name) {
        return &relation;
      }
    }
    if (parts.size() == 1) {
      const RelationDisplay* found = nullptr;
      for (const auto& relation : relations) {
        if (relation.object_type == "table" && relation.catalog_name == catalog_name &&
            relation.object_name == table_name) {
          if (found != nullptr) {
            return nullptr;
          }
          found = &relation;
        }
      }
      return found;
    }
    return nullptr;
  }
  if (kind == PrivilegeObjectKind::Schema) {
    std::string catalog_name = CurrentDatabaseName(context);
    std::string schema_name;
    if (parts.size() == 1) {
      schema_name = parts[0];
    } else if (parts.size() == 2) {
      catalog_name = parts[0];
      schema_name = parts[1];
    } else {
      return nullptr;
    }
    for (const auto& relation : relations) {
      if (relation.object_type == "schema" && relation.catalog_name == catalog_name &&
          relation.object_name == schema_name) {
        return &relation;
      }
    }
    return nullptr;
  }
  if (parts.size() != 1) {
    return nullptr;
  }
  for (const auto& relation : relations) {
    if (relation.object_type == "database" && relation.object_name == parts[0]) {
      return &relation;
    }
  }
  return nullptr;
}

std::optional<bool> EvaluateObjectPrivilege(duckdb::ClientContext& context,
                                            CatalogDisplaySource& source, PrivilegeObjectKind kind,
                                            const duckdb::Value& role_argument,
                                            const duckdb::Value& object_argument,
                                            const duckdb::Value& privilege_argument) {
  if (role_argument.IsNull() || object_argument.IsNull() || privilege_argument.IsNull()) {
    return std::nullopt;
  }
  auto& query_state = QueryState(context);
  const auto& roles = query_state.Roles(context, source);
  const auto& members = query_state.RoleMembers(context, source);
  const auto& relations = query_state.Relations(context, source);
  const RoleDisplay* const role = FindRole(roles, role_argument);
  if (role == nullptr) {
    return std::nullopt;
  }
  const RelationDisplay* const relation = ResolveObject(context, relations, kind, object_argument);
  if (relation == nullptr) {
    return std::nullopt;
  }
  const std::string privilege = NormalizePrivilegeText(privilege_argument.GetValue<std::string>());
  const std::string privilege_type = PrivilegeTypeForRelation(relation->object_type);
  bool supported = false;
  for (const auto& entry : PrivilegeOrder(privilege_type)) {
    if (entry.first == privilege) {
      supported = true;
      break;
    }
  }
  if (!supported) {
    return false;
  }
  if (role->superuser) {
    return true;
  }
  std::map<int64_t, std::vector<int64_t>> inherited;
  for (const auto& member : members) {
    inherited[member.member_id].push_back(member.role_id);
  }
  std::set<int64_t> effective;
  std::vector<int64_t> pending{role->id};
  while (!pending.empty()) {
    const int64_t current = pending.back();
    pending.pop_back();
    if (!effective.insert(current).second) {
      continue;
    }
    const auto found = inherited.find(current);
    if (found == inherited.end()) {
      continue;
    }
    for (const int64_t role_id : found->second) {
      pending.push_back(role_id);
    }
  }
  if (effective.contains(relation->owner_id)) {
    return true;
  }
  for (const auto& held :
       query_state.ObjectPrivileges(context, source, privilege_type, relation->object_id)) {
    if (effective.contains(held.role_id) && NormalizePrivilegeText(held.privilege) == privilege) {
      return true;
    }
  }
  return false;
}

void ResolvePrivilegeArgumentTypes(duckdb::ResolveScalarFunctionTypesInput& input) {
  auto& arguments = input.GetBoundFunction().GetArguments();
  auto resolve = [](const duckdb::LogicalType& type) {
    return type.id() == duckdb::LogicalTypeId::VARCHAR ? duckdb::LogicalType::VARCHAR
                                                       : duckdb::LogicalType::BIGINT;
  };
  arguments[0] = resolve(input.GetArgumentType(0));
  arguments[1] = resolve(input.GetArgumentType(1));
  arguments[2] = resolve(input.GetArgumentType(2));
}

duckdb::ScalarFunction MakePrivilegeFunction(const char* name, PrivilegeObjectKind kind) {
  duckdb::ScalarFunction function(
      duckdb::Identifier(name),
      {duckdb::LogicalType::ANY, duckdb::LogicalType::ANY, duckdb::LogicalType::ANY},
      duckdb::LogicalType::BOOLEAN,
      [kind](duckdb::DataChunk& args, duckdb::ExpressionState& state, duckdb::Vector& result) {
        auto& context = state.GetContext();
        const auto source = GetCatalogDisplaySource();
        ForEachRow(args, [&](duckdb::idx_t row) {
          std::optional<bool> value;
          if (source) {
            value = EvaluateObjectPrivilege(context, *source, kind, args.GetValue(0, row),
                                            args.GetValue(1, row), args.GetValue(2, row));
          }
          if (value.has_value()) {
            result.SetValue(row, duckdb::Value::BOOLEAN(*value));
          } else {
            SetNull(result, row, duckdb::LogicalType::BOOLEAN);
          }
        });
      });
  function.SetResolveTypesCallback(ResolvePrivilegeArgumentTypes);
  return function;
}

struct RoleListBindData final : public duckdb::TableFunctionData {};

struct RoleListGlobalState final : public duckdb::GlobalTableFunctionState {
  std::vector<RoleDisplay> rows;
  duckdb::idx_t offset = 0;
};

struct RoleMemberListGlobalState final : public duckdb::GlobalTableFunctionState {
  std::vector<RoleMemberDisplay> rows;
  duckdb::idx_t offset = 0;
};

duckdb::unique_ptr<duckdb::FunctionData> BindRoleList(
    [[maybe_unused]] duckdb::ClientContext& context,
    [[maybe_unused]] duckdb::TableFunctionBindInput& input,
    duckdb::vector<duckdb::LogicalType>& return_types, duckdb::vector<duckdb::Identifier>& names) {
  return_types = {duckdb::LogicalType::BIGINT, duckdb::LogicalType::VARCHAR,
                  duckdb::LogicalType::BOOLEAN, duckdb::LogicalType::BOOLEAN};
  names = {duckdb::Identifier("id"), duckdb::Identifier("name"), duckdb::Identifier("superuser"),
           duckdb::Identifier("can_login")};
  return duckdb::make_uniq<RoleListBindData>();
}

duckdb::unique_ptr<duckdb::GlobalTableFunctionState> InitRoleList(
    duckdb::ClientContext& context, [[maybe_unused]] duckdb::TableFunctionInitInput& input) {
  auto state = duckdb::make_uniq<RoleListGlobalState>();
  const auto source = GetCatalogDisplaySource();
  if (source) {
    state->rows = QueryState(context).Roles(context, *source);
  }
  return state;
}

void ScanRoleList([[maybe_unused]] duckdb::ClientContext& context, duckdb::TableFunctionInput& data,
                  duckdb::DataChunk& output) {
  auto& state = data.global_state->Cast<RoleListGlobalState>();
  duckdb::idx_t count = 0;
  while (state.offset < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
    const auto& row = state.rows[state.offset++];
    output.data[0].SetValue(count, duckdb::Value::BIGINT(row.id));
    output.data[1].SetValue(count, duckdb::Value(row.name));
    output.data[2].SetValue(count, duckdb::Value::BOOLEAN(row.superuser));
    output.data[3].SetValue(count, duckdb::Value::BOOLEAN(row.can_login));
    count++;
  }
  output.SetChildCardinality(count);
}

duckdb::unique_ptr<duckdb::FunctionData> BindRoleMemberList(
    [[maybe_unused]] duckdb::ClientContext& context,
    [[maybe_unused]] duckdb::TableFunctionBindInput& input,
    duckdb::vector<duckdb::LogicalType>& return_types, duckdb::vector<duckdb::Identifier>& names) {
  return_types = {duckdb::LogicalType::BIGINT, duckdb::LogicalType::BIGINT,
                  duckdb::LogicalType::BIGINT, duckdb::LogicalType::BIGINT};
  names = {duckdb::Identifier("id"), duckdb::Identifier("role_id"), duckdb::Identifier("member_id"),
           duckdb::Identifier("grantor_id")};
  return duckdb::make_uniq<RoleListBindData>();
}

duckdb::unique_ptr<duckdb::GlobalTableFunctionState> InitRoleMemberList(
    duckdb::ClientContext& context, [[maybe_unused]] duckdb::TableFunctionInitInput& input) {
  auto state = duckdb::make_uniq<RoleMemberListGlobalState>();
  const auto source = GetCatalogDisplaySource();
  if (source) {
    state->rows = QueryState(context).RoleMembers(context, *source);
  }
  return state;
}

void ScanRoleMemberList([[maybe_unused]] duckdb::ClientContext& context,
                        duckdb::TableFunctionInput& data, duckdb::DataChunk& output) {
  auto& state = data.global_state->Cast<RoleMemberListGlobalState>();
  duckdb::idx_t count = 0;
  while (state.offset < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
    const auto& row = state.rows[state.offset++];
    output.data[0].SetValue(count, duckdb::Value::BIGINT(row.id));
    output.data[1].SetValue(count, duckdb::Value::BIGINT(row.role_id));
    output.data[2].SetValue(count, duckdb::Value::BIGINT(row.member_id));
    output.data[3].SetValue(count, duckdb::Value::BIGINT(row.grantor_id));
    count++;
  }
  output.SetChildCardinality(count);
}

duckdb::TableFunction MakeRoleListTableFunction() {
  auto function = duckdb::TableFunction(duckdb::Identifier("__hyleon_roles"),
                                        duckdb::vector<duckdb::LogicalType>{}, ScanRoleList,
                                        BindRoleList, InitRoleList);
  function.projection_pushdown = false;
  return function;
}

duckdb::TableFunction MakeRoleMemberListTableFunction() {
  auto function = duckdb::TableFunction(duckdb::Identifier("__hyleon_role_members"),
                                        duckdb::vector<duckdb::LogicalType>{}, ScanRoleMemberList,
                                        BindRoleMemberList, InitRoleMemberList);
  function.projection_pushdown = false;
  return function;
}

duckdb::ScalarFunction MakeRoleTextFunction() {
  return MakeFieldAccessorFunction("__hyleon_role_text", &CatalogDisplayQueryState::Roles,
                                   duckdb::LogicalType::VARCHAR, RoleTextField);
}

duckdb::ScalarFunction MakeRoleBigintFunction() {
  return MakeFieldAccessorFunction("__hyleon_role_bigint", &CatalogDisplayQueryState::Roles,
                                   duckdb::LogicalType::BIGINT, RoleBigintValue);
}

duckdb::ScalarFunction MakeRoleMemberBigintFunction() {
  return MakeFieldAccessorFunction("__hyleon_role_member_bigint",
                                   &CatalogDisplayQueryState::RoleMembers,
                                   duckdb::LogicalType::BIGINT, RoleMemberBigintValue);
}

}

}
