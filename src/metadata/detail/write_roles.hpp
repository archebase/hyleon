#pragma once

#include "write_core.hpp"

namespace hyleon::metadata {

template <class Backend>
void MetadataWrites<Backend>::RequirePrivilegeObjectType(std::string_view object_type) {
  if (object_type == "catalog" || object_type == "schema" || object_type == "table") {
    return;
  }
  throw MetadataError("metadata: unknown privilege object type '" + std::string(object_type) + "'",
                      ::hyleon::common::failure::sqlstate::kInvalidParameterValue);
}

template <class Backend>
bool MetadataWrites<Backend>::ReadRoleByName(Backend& backend, const std::string& name,
                                             RoleInfo& role) {
  auto rows = backend.Read(detail::kGetRole, {ParamText(name)}, "read role");
  return ReadSingleRoleRow(rows, role);
}

template <class Backend>
bool MetadataWrites<Backend>::ReadRoleById(Backend& backend, int64_t id, RoleInfo& role) {
  auto rows = backend.Read(detail::kGetRoleById, {ParamNumber(id)}, "read role by id");
  return ReadSingleRoleRow(rows, role);
}

template <class Backend>
bool MetadataWrites<Backend>::ReadRoleMember(Backend& backend, int64_t role_id, int64_t member_id,
                                             RoleMemberInfo& member) {
  auto rows = backend.Read(detail::kGetRoleMember, {ParamNumber(role_id), ParamNumber(member_id)},
                           "read role member");
  return ReadSingleRoleMemberRow(rows, member);
}

template <class Backend>
WriteResult MetadataWrites<Backend>::CreateRole(Backend& backend, RoleInfo& role) {
  const auto now = NowIso8601();
  const RoleInfo input = role;
  role = RoleInfo();
  const MetadataWriteOutcome outcome = backend.ExecuteWrite(
      "create role", detail::kInsertRole,
      {ParamText(input.name), ParamBoolean(input.superuser), ParamBoolean(input.can_login),
       ParamText(input.password_verifier), ParamText(now)});
  if (outcome == MetadataWriteOutcome::Duplicate) {
    return WriteResult::Duplicate;
  }
  if (!ReadRoleByName(backend, input.name, role)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::Changed;
}

template <class Backend>
bool MetadataWrites<Backend>::GetRole(Backend& backend, const std::string& name, RoleInfo& role) {
  role = RoleInfo();
  return ReadRoleByName(backend, name, role);
}

template <class Backend>
bool MetadataWrites<Backend>::GetRoleById(Backend& backend, int64_t id, RoleInfo& role) {
  role = RoleInfo();
  return ReadRoleById(backend, id, role);
}

template <class Backend>
std::vector<RoleInfo> MetadataWrites<Backend>::ListRoles(Backend& backend) {
  auto rows = backend.Read(detail::kListRoles, {}, "list roles");
  return ReadRoleRows(rows);
}

template <class Backend>
WriteResult MetadataWrites<Backend>::AlterRole(Backend& backend, const std::string& name,
                                               const RoleUpdate& update, RoleInfo& role) {
  role = RoleInfo();
  bool found = false;
  bool changed = false;
  RunMetadataTransaction(backend, [&]() {
    auto rows = backend.Read(detail::kGetRole, {ParamText(name)}, "read role");
    if (rows.Rows() == 0) {
      return;
    }
    found = true;
    RoleInfo current;
    ReadSingleRoleRow(rows, current);
    role = current;
    const bool superuser = update.superuser.value_or(current.superuser);
    const bool can_login = update.can_login.value_or(current.can_login);
    std::string verifier = current.password_verifier;
    if (update.clear_password) {
      verifier.clear();
    } else if (update.password_verifier) {
      verifier = *update.password_verifier;
    }
    const bool superuser_changed = superuser != current.superuser;
    const bool can_login_changed = can_login != current.can_login;
    const bool verifier_changed = verifier != current.password_verifier;
    if (!superuser_changed && !can_login_changed && !verifier_changed) {
      return;
    }
    const auto now = NowIso8601();
    if (superuser_changed) {
      (void)backend.ExecuteWrite("set role superuser", detail::kUpdateRoleSuperuser,
                                 {ParamBoolean(superuser), ParamText(now), ParamText(name)});
    }
    if (can_login_changed) {
      (void)backend.ExecuteWrite("set role can_login", detail::kUpdateRoleCanLogin,
                                 {ParamBoolean(can_login), ParamText(now), ParamText(name)});
    }
    if (verifier_changed) {
      if (verifier.empty()) {
        (void)backend.ExecuteWrite("clear role password", detail::kClearRolePassword,
                                   {ParamText(now), ParamText(name)});
      } else {
        (void)backend.ExecuteWrite("set role password", detail::kUpdateRolePassword,
                                   {ParamText(verifier), ParamText(now), ParamText(name)});
      }
    }
    (void)backend.ExecuteWrite("touch role", detail::kTouchRole, {ParamText(now), ParamText(name)});
    changed = true;
  });
  if (!found) {
    return WriteResult::NotFound;
  }
  if (!changed) {
    return WriteResult::Unchanged;
  }
  if (!ReadRoleByName(backend, name, role)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::Changed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::DropRole(Backend& backend, const std::string& name) {
  MetadataWriteOutcome outcome = MetadataWriteOutcome::Unchanged;
  bool missing = false;
  RunMetadataTransaction(backend, [&]() {
    RoleInfo role;
    if (!ReadRoleByName(backend, name, role)) {
      missing = true;
      return;
    }
    const MetadataParams id_params{ParamNumber(role.id)};
    if (backend.ReadExists(detail::kRoleOwnsCatalog, id_params) ||
        backend.ReadExists(detail::kRoleOwnsSchema, id_params) ||
        backend.ReadExists(detail::kRoleOwnsTable, id_params)) {
      throw MetadataError("metadata: cannot drop role '" + name + "' because it still owns objects",
                          "2BP01");
    }
    if (backend.ReadExists(detail::kRoleGrantorInMember, id_params) ||
        backend.ReadExists(detail::kRoleGrantorInPrivilege, id_params)) {
      throw MetadataError(
          "metadata: cannot drop role '" + name + "' because it is still recorded as a grantor",
          "2BP01");
    }
    (void)backend.ExecuteWrite("drop role memberships", detail::kDeleteRoleMemberships, id_params);
    (void)backend.ExecuteWrite("drop role privileges", detail::kDeleteRolePrivileges, id_params);
    outcome = backend.ExecuteWrite("drop role", detail::kDeleteRole, {ParamText(name)});
  });
  if (missing) {
    return WriteResult::NotFound;
  }
  return outcome == MetadataWriteOutcome::Changed ? WriteResult::Changed : WriteResult::NotFound;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::RenameRole(Backend& backend, const std::string& name,
                                                const std::string& new_name, RoleInfo& role) {
  role = RoleInfo();
  bool found = false;
  bool duplicate = false;
  bool changed = false;
  RunMetadataTransaction(backend, [&]() {
    RoleInfo current;
    if (!ReadRoleByName(backend, name, current)) {
      return;
    }
    found = true;
    if (name == new_name) {
      role = current;
      return;
    }
    RoleInfo existing;
    if (ReadRoleByName(backend, new_name, existing)) {
      duplicate = true;
      return;
    }
    const MetadataWriteOutcome outcome =
        backend.ExecuteWrite("rename role", detail::kRenameRole,
                             {ParamText(new_name), ParamText(NowIso8601()), ParamText(name)});
    if (outcome == MetadataWriteOutcome::Duplicate) {
      duplicate = true;
      return;
    }
    changed = outcome == MetadataWriteOutcome::Changed;
  });
  if (!found) {
    return WriteResult::NotFound;
  }
  if (duplicate) {
    return WriteResult::Duplicate;
  }
  if (!changed) {
    return WriteResult::Unchanged;
  }
  if (!ReadRoleByName(backend, new_name, role)) {
    return WriteResult::Unchanged;
  }
  return WriteResult::Changed;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::ReassignOwned(Backend& backend, int64_t old_role_id,
                                                   int64_t new_role_id) {
  if (old_role_id == new_role_id) {
    return WriteResult::Unchanged;
  }
  bool changed = false;
  RunMetadataTransaction(backend, [&]() {
    const auto now = NowIso8601();
    const auto apply = [&](const char* action, const char* statement,
                           const MetadataParams& params) {
      if (backend.ExecuteWrite(action, statement, params) == MetadataWriteOutcome::Changed) {
        changed = true;
      }
    };
    apply("reassign catalogs", detail::kReassignCatalogOwner,
          {ParamNumber(new_role_id), ParamText(now), ParamNumber(old_role_id)});
    apply("reassign schemas", detail::kReassignSchemaOwner,
          {ParamNumber(new_role_id), ParamText(now), ParamNumber(old_role_id)});
    apply("reassign tables", detail::kReassignTableOwner,
          {ParamNumber(new_role_id), ParamText(now), ParamNumber(old_role_id)});
    apply("reassign privilege grantors", detail::kReassignPrivilegeGrantor,
          {ParamNumber(new_role_id), ParamNumber(old_role_id)});
    apply("reassign membership grantors", detail::kReassignRoleMemberGrantor,
          {ParamNumber(new_role_id), ParamNumber(old_role_id)});
  });
  return changed ? WriteResult::Changed : WriteResult::Unchanged;
}

template <class Backend>
WriteResult MetadataWrites<Backend>::DropOwned(Backend& backend, int64_t role_id) {
  bool changed = false;
  RunMetadataTransaction(backend, [&]() {
    const auto tsn = backend.NextCommitTsn();
    const auto close = [&](const char* action, const char* statement) {
      if (backend.ExecuteWrite(action, statement, {ParamNumber(tsn), ParamNumber(role_id)}) ==
          MetadataWriteOutcome::Changed) {
        changed = true;
      }
    };
    close("close owned table versions", detail::kCloseOwnedTableVersions);
    close("close owned schema versions", detail::kCloseOwnedSchemaVersions);
    close("close owned index versions", detail::kCloseOwnedIndexVersions);
    const auto apply = [&](const char* action, const char* statement) {
      if (backend.ExecuteWrite(action, statement, {ParamNumber(role_id)}) ==
          MetadataWriteOutcome::Changed) {
        changed = true;
      }
    };
    apply("revoke privileges of an owned role", detail::kDeleteOwnedPrivileges);
    apply("revoke membership grants of an owned role", detail::kDeleteOwnedRoleMemberGrantors);
    apply("delete owned table statistics", detail::kDeleteOwnedTableStatistics);
    apply("delete owned partitions", detail::kDeleteOwnedPartitions);
    apply("delete owned partitioned tables", detail::kDeleteOwnedPartitionedTables);
    apply("delete owned indexes", detail::kDeleteOwnedIndexes);
    apply("delete owned tables", detail::kDeleteOwnedTables);
    apply("delete owned schemas", detail::kDeleteOwnedSchemas);
  });
  return changed ? WriteResult::Changed : WriteResult::Unchanged;
}

}
