#pragma once

#include "write_core.hpp"

namespace hyleon::metadata {

template <class Backend>
WriteResult MetadataWrites<Backend>::GrantRole(Backend& backend, int64_t role_id, int64_t member_id,
                                               int64_t grantor_id, RoleMemberInfo& result) {
  result = RoleMemberInfo();
  bool missing = false;
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    if (!backend.ReadExists(detail::kProbeRoleById, {ParamNumber(role_id)}) ||
        !backend.ReadExists(detail::kProbeRoleById, {ParamNumber(member_id)}) ||
        !backend.ReadExists(detail::kProbeRoleById, {ParamNumber(grantor_id)})) {
      missing = true;
      return;
    }
    auto rows = backend.Read(detail::kListRoleMembers, {}, "list role members");
    const auto existing = ReadRoleMemberRows(rows);
    std::vector<int64_t> pending{role_id};
    std::vector<int64_t> seen;
    while (!pending.empty()) {
      const int64_t current = pending.back();
      pending.pop_back();
      if (current == member_id) {
        throw MetadataError("metadata: granting role " + std::to_string(role_id) + " to role " +
                                std::to_string(member_id) + " would create a membership cycle",
                            "2BP01");
      }
      if (std::find(seen.begin(), seen.end(), current) != seen.end()) {
        continue;
      }
      seen.push_back(current);
      for (const auto& entry : existing) {
        if (entry.member_id == current) {
          pending.push_back(entry.role_id);
        }
      }
    }
    outcome = backend.ExecuteWrite(
        "grant role", detail::kInsertRoleMember,
        {ParamNumber(role_id), ParamNumber(member_id), ParamNumber(grantor_id)});
  });
  if (missing) {
    return WriteResult::NotFound;
  }
  if (outcome == MetadataWriteOutcome::Duplicate) {
    return WriteResult::Duplicate;
  }
  if (outcome != MetadataWriteOutcome::Changed) {
    return WriteResult::Unchanged;
  }
  if (!ReadRoleMember(backend, role_id, member_id, result)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::Changed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::RevokeRole(Backend& backend, int64_t role_id,
                                                int64_t member_id) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("revoke role", detail::kDeleteRoleMember,
                                   {ParamNumber(role_id), ParamNumber(member_id)});
  });
  return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::NotFound;
}

template <class Backend>
std::vector<RoleMemberInfo> MetadataWrites<Backend>::ListRoleMembers(Backend& backend) {
  auto rows = backend.Read(detail::kListRoleMembers, {}, "list role members");
  return ReadRoleMemberRows(rows);
}

template <class Backend>
std::vector<RoleMemberInfo> MetadataWrites<Backend>::ListRoleMembersForMember(Backend& backend,
                                                                              int64_t member_id) {
  auto rows = backend.Read(detail::kListRoleMembersForMember, {ParamNumber(member_id)},
                           "list role memberships of a member");
  return ReadRoleMemberRows(rows);
}

template <class Backend>
WriteResult MetadataWrites<Backend>::GrantPrivilege(Backend& backend,
                                                    const PrivilegeInfo& privilege) {
  RequirePrivilegeObjectType(privilege.object_type);
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome =
        backend.ExecuteWrite("grant privilege", detail::kInsertPrivilege,
                             {ParamText(privilege.object_type), ParamNumber(privilege.object_id),
                              ParamNumber(privilege.role_id), ParamText(privilege.privilege),
                              ParamNumber(privilege.grantor_id)});
  });
  return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::Unchanged;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::RevokePrivilege(Backend& backend, std::string_view object_type,
                                                     int64_t object_id, int64_t role_id,
                                                     std::string_view privilege) {
  RequirePrivilegeObjectType(object_type);
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("revoke privilege", detail::kDeletePrivilege,
                                   {ParamText(std::string(object_type)), ParamNumber(object_id),
                                    ParamNumber(role_id), ParamText(std::string(privilege))});
  });
  return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::NotFound;
}

template <class Backend>
std::vector<PrivilegeInfo> MetadataWrites<Backend>::ListPrivileges(Backend& backend,
                                                                   std::string_view object_type,
                                                                   int64_t object_id) {
  RequirePrivilegeObjectType(object_type);
  auto rows = backend.Read(detail::kListPrivileges,
                           {ParamText(std::string(object_type)), ParamNumber(object_id)},
                           "list privileges");
  return ReadPrivilegeRows(rows);
}

template <class Backend>
std::vector<PrivilegeInfo> MetadataWrites<Backend>::ListPrivilegesForRole(Backend& backend,
                                                                          int64_t role_id) {
  auto rows = backend.Read(detail::kListPrivilegesForRole, {ParamNumber(role_id)},
                           "list privileges of a role");
  return ReadPrivilegeRows(rows);
}

template <class Backend>
WriteResult MetadataWrites<Backend>::SetOwner(Backend& backend, std::string_view object_type,
                                              int64_t object_id, int64_t owner_id) {
  RequirePrivilegeObjectType(object_type);
  const char* statement = nullptr;
  const char* probe = nullptr;
  if (object_type == "catalog") {
    statement = detail::kSetCatalogOwner;
    probe = detail::kProbeCatalogId;
  } else if (object_type == "schema") {
    statement = detail::kSetSchemaOwner;
    probe = detail::kProbeSchemaId;
  } else {
    statement = detail::kSetTableOwner;
    probe = detail::kProbeAnyTableId;
  }
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome = backend.ExecuteWrite("set object owner", statement,
                                   {ParamNumber(owner_id), ParamNumber(object_id)});
  });
  if (outcome == MetadataWriteOutcome::Changed) {
    return WriteResult::Changed;
  }
  return backend.ReadExists(probe, {ParamNumber(object_id)}) ? WriteResult::Unchanged
                                                             : WriteResult::NotFound;
}

template <class Backend>
int64_t MetadataWrites<Backend>::ClaimUnownedObjects(Backend& backend, int64_t owner_id) {
  int64_t claimed = 0;
  RunMetadataTransaction(backend, [&]() {
    auto catalogs = backend.Read(detail::kListUnownedCatalogIds, {}, "list unowned catalogs");
    auto schemas = backend.Read(detail::kListUnownedSchemaIds, {}, "list unowned schemas");
    auto tables = backend.Read(detail::kListUnownedTableIds, {}, "list unowned tables");
    claimed = static_cast<int64_t>(catalogs.Rows() + schemas.Rows() + tables.Rows());
    (void)backend.ExecuteWrite("claim unowned catalogs", detail::kClaimUnownedCatalog,
                               {ParamNumber(owner_id)});
    (void)backend.ExecuteWrite("claim unowned schemas", detail::kClaimUnownedSchema,
                               {ParamNumber(owner_id)});
    (void)backend.ExecuteWrite("claim unowned tables", detail::kClaimUnownedTable,
                               {ParamNumber(owner_id)});
  });
  return claimed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::DeletePrivilegesForObject(Backend& backend,
                                                               std::string_view object_type,
                                                               int64_t object_id) {
  RequirePrivilegeObjectType(object_type);
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  RunMetadataTransaction(backend, [&]() {
    outcome =
        backend.ExecuteWrite("delete privileges of an object", detail::kDeletePrivilegesForObject,
                             {ParamText(std::string(object_type)), ParamNumber(object_id)});
  });
  return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::Unchanged;
}

}
