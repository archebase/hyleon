#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "../../detail/metadata_duckdb_store.hpp"
#include "hyleon/metadata/metadata_types.hpp"

using namespace ::hyleon::metadata::detail;

namespace hyleon::metadata {

WriteResult DuckdbMetadataStore::CreateRole(RoleInfo& role) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::CreateRole(*this, role);
}

bool DuckdbMetadataStore::GetRole(const std::string& name, RoleInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::GetRole(*this, name, result);
}

bool DuckdbMetadataStore::GetRoleById(int64_t id, RoleInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::GetRoleById(*this, id, result);
}

std::vector<RoleInfo> DuckdbMetadataStore::ListRoles() {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::ListRoles(*this);
}

WriteResult DuckdbMetadataStore::AlterRole(const std::string& name, const RoleUpdate& update,
                                           RoleInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::AlterRole(*this, name, update, result);
}

WriteResult DuckdbMetadataStore::RenameRole(const std::string& name, const std::string& new_name,
                                            RoleInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::RenameRole(*this, name, new_name, result);
}

WriteResult DuckdbMetadataStore::DropRole(const std::string& name) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::DropRole(*this, name);
}

WriteResult DuckdbMetadataStore::ReassignOwned(int64_t old_role_id, int64_t new_role_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::ReassignOwned(*this, old_role_id, new_role_id);
}

WriteResult DuckdbMetadataStore::DropOwned(int64_t role_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::DropOwned(*this, role_id);
}

WriteResult DuckdbMetadataStore::GrantRole(int64_t role_id, int64_t member_id, int64_t grantor_id,
                                           RoleMemberInfo& result) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::GrantRole(*this, role_id, member_id, grantor_id,
                                                        result);
}

WriteResult DuckdbMetadataStore::RevokeRole(int64_t role_id, int64_t member_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::RevokeRole(*this, role_id, member_id);
}

std::vector<RoleMemberInfo> DuckdbMetadataStore::ListRoleMembers() {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::ListRoleMembers(*this);
}

std::vector<RoleMemberInfo> DuckdbMetadataStore::ListRoleMembersForMember(int64_t member_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::ListRoleMembersForMember(*this, member_id);
}

WriteResult DuckdbMetadataStore::GrantPrivilege(const PrivilegeInfo& privilege) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::GrantPrivilege(*this, privilege);
}

WriteResult DuckdbMetadataStore::RevokePrivilege(std::string_view object_type, int64_t object_id,
                                                 int64_t role_id, std::string_view privilege) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::RevokePrivilege(*this, object_type, object_id,
                                                              role_id, privilege);
}

std::vector<PrivilegeInfo> DuckdbMetadataStore::ListPrivileges(std::string_view object_type,
                                                               int64_t object_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::ListPrivileges(*this, object_type, object_id);
}

std::vector<PrivilegeInfo> DuckdbMetadataStore::ListPrivilegesForRole(int64_t role_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::ListPrivilegesForRole(*this, role_id);
}

WriteResult DuckdbMetadataStore::SetOwner(std::string_view object_type, int64_t object_id,
                                          int64_t owner_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::SetOwner(*this, object_type, object_id, owner_id);
}

int64_t DuckdbMetadataStore::ClaimUnownedObjects(int64_t owner_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::ClaimUnownedObjects(*this, owner_id);
}

WriteResult DuckdbMetadataStore::DeletePrivilegesForObject(std::string_view object_type,
                                                           int64_t object_id) {
  const auto lease = Acquire();
  return MetadataWrites<DuckdbMetadataStore>::DeletePrivilegesForObject(*this, object_type,
                                                                        object_id);
}

}
