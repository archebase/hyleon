#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "hyleon/auth/role_statements.hpp"
#include "hyleon/metadata/metadata_store.hpp"

namespace hyleon::auth {

TableFunction HyleonCreateRoleTableFunction();
TableFunction HyleonAlterRoleTableFunction();
TableFunction HyleonDropRoleTableFunction();
TableFunction HyleonRenameRoleTableFunction();
std::string ObjectTypeName(HyleonRoleObjectKind kind);
std::string ObjectDescription(const HyleonRoleParseData& data);
std::string JoinPrivileges(const std::vector<std::string>& privileges);
TableFunction HyleonGrantRoleTableFunction();
TableFunction HyleonRevokeRoleTableFunction();
TableFunction HyleonGrantPrivilegeTableFunction();
TableFunction HyleonRevokePrivilegeTableFunction();
TableFunction HyleonAlterOwnerTableFunction();
TableFunction HyleonReassignOwnedTableFunction();
TableFunction HyleonDropOwnedTableFunction();

}

namespace hyleon::auth {

[[noreturn]] void ThrowRoleNotFound(const std::string& name);
[[noreturn]] void ThrowRoleAlreadyExists(const std::string& name);
std::vector<std::string> SplitPrivileges(const std::string& text);
std::string ResolveRoleSpec(ClientContext& context, std::string_view requested);
int64_t GrantorId(ClientContext& context, ::hyleon::metadata::MetadataStore& store);
std::string ActorName(ClientContext& context);
int64_t ActorIdOrZero(ClientContext& context, ::hyleon::metadata::MetadataStore& store);

struct RoleStatementState final : public GlobalTableFunctionState {
  bool finished = false;
};

unique_ptr<GlobalTableFunctionState> RoleStatementInit(ClientContext& context,
                                                       TableFunctionInitInput& input);

template <class BIND_DATA>
const BIND_DATA* BeginRoleStatement(TableFunctionInput& data, DataChunk& output) {
  auto& state = data.global_state->Cast<RoleStatementState>();
  if (state.finished) {
    output.SetChildCardinality(0);
    return nullptr;
  }
  state.finished = true;
  return &data.bind_data->Cast<BIND_DATA>();
}

template <class BIND_DATA>
unique_ptr<FunctionData> FinishRoleBind(unique_ptr<BIND_DATA> bind_data,
                                        vector<LogicalType>& return_types,
                                        vector<Identifier>& names) {
  return_types = {LogicalType::BOOLEAN};
  names = {Identifier("ok")};
  return std::move(bind_data);
}

}
