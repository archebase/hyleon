#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "../../detail/metadata_postgres_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

using namespace ::hyleon::metadata::detail;

namespace hyleon::metadata {

WriteResult PostgresMetadataStore::CreateRole(RoleInfo& role) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::CreateRole(*this, role);
}

bool PostgresMetadataStore::GetRole(const std::string& name, RoleInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::GetRole(*this, name, result);
}

bool PostgresMetadataStore::GetRoleById(int64_t id, RoleInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::GetRoleById(*this, id, result);
}

std::vector<RoleInfo> PostgresMetadataStore::ListRoles() {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::ListRoles(*this);
}

WriteResult PostgresMetadataStore::AlterRole(const std::string& name, const RoleUpdate& update,
                                             RoleInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::AlterRole(*this, name, update, result);
}

WriteResult PostgresMetadataStore::RenameRole(const std::string& name, const std::string& new_name,
                                              RoleInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::RenameRole(*this, name, new_name, result);
}

WriteResult PostgresMetadataStore::DropRole(const std::string& name) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::DropRole(*this, name);
}

WriteResult PostgresMetadataStore::ReassignOwned(int64_t old_role_id, int64_t new_role_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::ReassignOwned(*this, old_role_id, new_role_id);
}

WriteResult PostgresMetadataStore::DropOwned(int64_t role_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::DropOwned(*this, role_id);
}

WriteResult PostgresMetadataStore::GrantRole(int64_t role_id, int64_t member_id, int64_t grantor_id,
                                             RoleMemberInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::GrantRole(*this, role_id, member_id, grantor_id,
                                                          result);
}

WriteResult PostgresMetadataStore::RevokeRole(int64_t role_id, int64_t member_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::RevokeRole(*this, role_id, member_id);
}

std::vector<RoleMemberInfo> PostgresMetadataStore::ListRoleMembers() {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::ListRoleMembers(*this);
}

std::vector<RoleMemberInfo> PostgresMetadataStore::ListRoleMembersForMember(int64_t member_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::ListRoleMembersForMember(*this, member_id);
}

WriteResult PostgresMetadataStore::GrantPrivilege(const PrivilegeInfo& privilege) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::GrantPrivilege(*this, privilege);
}

WriteResult PostgresMetadataStore::RevokePrivilege(std::string_view object_type, int64_t object_id,
                                                   int64_t role_id, std::string_view privilege) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::RevokePrivilege(*this, object_type, object_id,
                                                                role_id, privilege);
}

std::vector<PrivilegeInfo> PostgresMetadataStore::ListPrivileges(std::string_view object_type,
                                                                 int64_t object_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::ListPrivileges(*this, object_type, object_id);
}

std::vector<PrivilegeInfo> PostgresMetadataStore::ListPrivilegesForRole(int64_t role_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::ListPrivilegesForRole(*this, role_id);
}

WriteResult PostgresMetadataStore::SetOwner(std::string_view object_type, int64_t object_id,
                                            int64_t owner_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::SetOwner(*this, object_type, object_id, owner_id);
}

int64_t PostgresMetadataStore::ClaimUnownedObjects(int64_t owner_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::ClaimUnownedObjects(*this, owner_id);
}

WriteResult PostgresMetadataStore::DeletePrivilegesForObject(std::string_view object_type,
                                                             int64_t object_id) {
  const auto lease = Acquire();
  return MetadataWrites<PostgresMetadataStore>::DeletePrivilegesForObject(*this, object_type,
                                                                          object_id);
}

}
