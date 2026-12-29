#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace hyleon::pgwire {

void LogAuthEvent(bool success, std::string_view role, std::string_view method,
                  std::string_view remote, std::string_view sqlstate);
void LogAuthorizationDenied(std::string_view role, std::string_view object_type,
                            std::int64_t object_id, std::string_view privilege,
                            std::string_view statement);
void LogRoleEvent(std::string_view event, std::string_view actor, std::string_view role);
void LogRoleMembershipEvent(std::string_view event, std::string_view actor, std::string_view role,
                            std::string_view member, std::int64_t grantor_id);
void LogPrivilegeEvent(std::string_view event, std::string_view actor, std::string_view grantee,
                       std::string_view object_type, std::int64_t object_id,
                       std::string_view privilege, std::int64_t grantor_id);
void LogOwnerTransfer(std::string_view actor, std::string_view object_type, std::int64_t object_id,
                      std::string_view owner);
void LogMetadataStartup(std::int64_t previous_version, std::int64_t current_version,
                        bool roles_empty);
std::string RedactSqlForLog(std::string_view sql);

}
