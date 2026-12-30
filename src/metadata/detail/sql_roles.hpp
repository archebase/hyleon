#pragma once

namespace hyleon::metadata::detail {

inline constexpr const char* kInsertRole =
    "INSERT INTO hyleon_role (name, superuser, can_login, password_verifier, created_at, "
    "updated_at) VALUES ($1, $2, $3, $4, $5, $5)";
inline constexpr const char* kGetRole =
    "SELECT id, name, superuser, can_login, password_verifier, created_at, updated_at "
    "FROM hyleon_role WHERE name = $1";
inline constexpr const char* kGetRoleById =
    "SELECT id, name, superuser, can_login, password_verifier, created_at, updated_at "
    "FROM hyleon_role WHERE id = $1";
inline constexpr const char* kListRoles =
    "SELECT id, name, superuser, can_login, password_verifier, created_at, updated_at "
    "FROM hyleon_role ORDER BY name";
inline constexpr const char* kUpdateRoleSuperuser =
    "UPDATE hyleon_role SET superuser = $1, updated_at = $2 WHERE name = $3";
inline constexpr const char* kUpdateRoleCanLogin =
    "UPDATE hyleon_role SET can_login = $1, updated_at = $2 WHERE name = $3";
inline constexpr const char* kUpdateRolePassword =
    "UPDATE hyleon_role SET password_verifier = $1, updated_at = $2 WHERE name = $3";
inline constexpr const char* kClearRolePassword =
    "UPDATE hyleon_role SET password_verifier = NULL, updated_at = $1 WHERE name = $2";
inline constexpr const char* kTouchRole = "UPDATE hyleon_role SET updated_at = $1 WHERE name = $2";
inline constexpr const char* kRenameRole =
    "UPDATE hyleon_role SET name = $1, updated_at = $2 WHERE name = $3";
inline constexpr const char* kDeleteRole = "DELETE FROM hyleon_role WHERE name = $1";
inline constexpr const char* kProbeRoleByName = "SELECT 1 FROM hyleon_role WHERE name = $1";
inline constexpr const char* kProbeRoleById = "SELECT 1 FROM hyleon_role WHERE id = $1";
inline constexpr const char* kRoleOwnsCatalog =
    "SELECT 1 FROM hyleon_catalog WHERE owner_id = $1 LIMIT 1";
inline constexpr const char* kRoleOwnsSchema =
    "SELECT 1 FROM hyleon_schema WHERE owner_id = $1 LIMIT 1";
inline constexpr const char* kRoleOwnsTable =
    "SELECT 1 FROM hyleon_table WHERE owner_id = $1 LIMIT 1";
inline constexpr const char* kRoleGrantorInMember =
    "SELECT 1 FROM hyleon_role_member WHERE grantor_id = $1 LIMIT 1";
inline constexpr const char* kRoleGrantorInPrivilege =
    "SELECT 1 FROM hyleon_privilege WHERE grantor_id = $1 LIMIT 1";
inline constexpr const char* kDeleteRoleMemberships =
    "DELETE FROM hyleon_role_member WHERE role_id = $1 OR member_id = $1";
inline constexpr const char* kDeleteRolePrivileges =
    "DELETE FROM hyleon_privilege WHERE role_id = $1";

inline constexpr const char* kReassignCatalogOwner =
    "UPDATE hyleon_catalog SET owner_id = $1, updated_at = $2 WHERE owner_id = $3";
inline constexpr const char* kReassignSchemaOwner =
    "UPDATE hyleon_schema SET owner_id = $1, updated_at = $2 WHERE owner_id = $3";
inline constexpr const char* kReassignTableOwner =
    "UPDATE hyleon_table SET owner_id = $1, updated_at = $2 WHERE owner_id = $3";
inline constexpr const char* kReassignPrivilegeGrantor =
    "UPDATE hyleon_privilege SET grantor_id = $1 WHERE grantor_id = $2";
inline constexpr const char* kReassignRoleMemberGrantor =
    "UPDATE hyleon_role_member SET grantor_id = $1 WHERE grantor_id = $2";

inline constexpr const char* kDeleteOwnedPrivileges =
    "DELETE FROM hyleon_privilege WHERE role_id = $1 OR grantor_id = $1 OR "
    "(object_type = 'table' AND object_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)) OR "
    "(object_type = 'schema' AND object_id IN ("
    "SELECT id FROM hyleon_schema WHERE owner_id = $1))";
inline constexpr const char* kDeleteOwnedRoleMemberGrantors =
    "DELETE FROM hyleon_role_member WHERE grantor_id = $1";
inline constexpr const char* kCloseOwnedTableVersions =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 "
    "AND object_type = 'table' AND ("
    "schema_id IN (SELECT id FROM hyleon_schema WHERE owner_id = $2) OR "
    "object_id IN (SELECT id FROM hyleon_table WHERE owner_id = $2))";
inline constexpr const char* kCloseOwnedSchemaVersions =
    "UPDATE hyleon_object_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 "
    "AND object_type = 'schema' AND object_id IN "
    "(SELECT id FROM hyleon_schema WHERE owner_id = $2)";
inline constexpr const char* kCloseOwnedIndexVersions =
    "UPDATE hyleon_index_version SET valid_to_tsn = $1 WHERE valid_to_tsn = 0 "
    "AND table_id IN (SELECT id FROM hyleon_table WHERE owner_id = $2 OR "
    "schema_id IN (SELECT id FROM hyleon_schema WHERE owner_id = $2))";
inline constexpr const char* kDeleteOwnedTableStatistics =
    "DELETE FROM hyleon_table_statistics WHERE table_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedPartitions =
    "DELETE FROM hyleon_partition WHERE table_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedPartitionedTables =
    "DELETE FROM hyleon_partitioned_table WHERE table_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedIndexes =
    "DELETE FROM hyleon_index WHERE table_id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedTables =
    "DELETE FROM hyleon_table WHERE id IN ("
    "SELECT t.id FROM hyleon_table t JOIN hyleon_schema s ON s.id = t.schema_id "
    "WHERE t.owner_id = $1 OR s.owner_id = $1)";
inline constexpr const char* kDeleteOwnedSchemas = "DELETE FROM hyleon_schema WHERE owner_id = $1";

inline constexpr const char* kInsertRoleMember =
    "INSERT INTO hyleon_role_member (role_id, member_id, grantor_id) VALUES ($1, $2, $3)";
inline constexpr const char* kGetRoleMember =
    "SELECT id, role_id, member_id, grantor_id FROM hyleon_role_member "
    "WHERE role_id = $1 AND member_id = $2";
inline constexpr const char* kListRoleMembers =
    "SELECT id, role_id, member_id, grantor_id FROM hyleon_role_member "
    "ORDER BY role_id, member_id";
inline constexpr const char* kListRoleMembersForMember =
    "SELECT id, role_id, member_id, grantor_id FROM hyleon_role_member "
    "WHERE member_id = $1 ORDER BY role_id";
inline constexpr const char* kDeleteRoleMember =
    "DELETE FROM hyleon_role_member WHERE role_id = $1 AND member_id = $2";

inline constexpr const char* kInsertPrivilege =
    "INSERT INTO hyleon_privilege (object_type, object_id, role_id, privilege, grantor_id) "
    "VALUES ($1, $2, $3, $4, $5) "
    "ON CONFLICT (object_type, object_id, role_id, privilege) DO NOTHING";
inline constexpr const char* kDeletePrivilege =
    "DELETE FROM hyleon_privilege WHERE object_type = $1 AND object_id = $2 "
    "AND role_id = $3 AND privilege = $4";
inline constexpr const char* kListPrivileges =
    "SELECT object_type, object_id, role_id, privilege, grantor_id FROM hyleon_privilege "
    "WHERE object_type = $1 AND object_id = $2 ORDER BY role_id, privilege";
inline constexpr const char* kListPrivilegesForRole =
    "SELECT object_type, object_id, role_id, privilege, grantor_id FROM hyleon_privilege "
    "WHERE role_id = $1 ORDER BY object_type, object_id, privilege";
inline constexpr const char* kDeletePrivilegesForObject =
    "DELETE FROM hyleon_privilege WHERE object_type = $1 AND object_id = $2";

inline constexpr const char* kSetCatalogOwner =
    "UPDATE hyleon_catalog SET owner_id = $1 WHERE id = $2 AND owner_id <> $1";
inline constexpr const char* kSetSchemaOwner =
    "UPDATE hyleon_schema SET owner_id = $1 WHERE id = $2 AND owner_id <> $1";
inline constexpr const char* kSetTableOwner =
    "UPDATE hyleon_table SET owner_id = $1 WHERE id = $2 AND owner_id <> $1";
inline constexpr const char* kProbeCatalogId = "SELECT 1 FROM hyleon_catalog WHERE id = $1";
inline constexpr const char* kProbeSchemaId = "SELECT 1 FROM hyleon_schema WHERE id = $1";
inline constexpr const char* kProbeAnyTableId = "SELECT 1 FROM hyleon_table WHERE id = $1";
inline constexpr const char* kListUnownedCatalogIds =
    "SELECT id FROM hyleon_catalog WHERE owner_id = 0";
inline constexpr const char* kListUnownedSchemaIds =
    "SELECT id FROM hyleon_schema WHERE owner_id = 0";
inline constexpr const char* kListUnownedTableIds =
    "SELECT id FROM hyleon_table WHERE owner_id = 0";
inline constexpr const char* kClaimUnownedCatalog =
    "UPDATE hyleon_catalog SET owner_id = $1 WHERE owner_id = 0";
inline constexpr const char* kClaimUnownedSchema =
    "UPDATE hyleon_schema SET owner_id = $1 WHERE owner_id = 0";
inline constexpr const char* kClaimUnownedTable =
    "UPDATE hyleon_table SET owner_id = $1 WHERE owner_id = 0";

inline constexpr const char* kPurgeCatalogPrivileges =
    "DELETE FROM hyleon_privilege WHERE "
    "(object_type = 'catalog' AND object_id = (SELECT id FROM hyleon_catalog WHERE name = $1 "
    "AND deleted = TRUE)) OR "
    "(object_type = 'schema' AND object_id IN (SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE))) OR "
    "(object_type = 'table' AND object_id IN (SELECT id FROM hyleon_table WHERE schema_id IN "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = "
    "(SELECT id FROM hyleon_catalog WHERE name = $1 AND deleted = TRUE))))";
inline constexpr const char* kPurgeSchemaPrivileges =
    "DELETE FROM hyleon_privilege WHERE "
    "(object_type = 'schema' AND object_id = (SELECT id FROM hyleon_schema WHERE catalog_id = $1 "
    "AND name = $2 AND deleted = TRUE)) OR "
    "(object_type = 'table' AND object_id IN (SELECT id FROM hyleon_table WHERE schema_id = "
    "(SELECT id FROM hyleon_schema WHERE catalog_id = $1 AND name = $2 AND deleted = TRUE)))";
inline constexpr const char* kPurgeTablePrivileges =
    "DELETE FROM hyleon_privilege WHERE object_type = 'table' AND object_id = "
    "(SELECT id FROM hyleon_table WHERE schema_id = $1 AND name = $2 AND deleted = TRUE)";

}
