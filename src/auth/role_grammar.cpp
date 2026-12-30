#include "duckdb/hyleon/auth/role_grammar.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/hyleon/auth/role_statements.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "hyleon/common/detail/statement_grammar.hpp"
#include "hyleon/common/text/ascii_case.hpp"
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::auth {

namespace {

void RequireNameParts(const QualifiedName& name, size_t max_parts, const char* statement) {
  if (name.Path().size() > max_parts) {
    throw ParserException("%s expects a name with at most %llu parts", statement,
                          static_cast<uint64_t>(max_parts));
  }
}

void AssignSchemaName(const QualifiedName& name, HyleonRoleParseData& data, const char* statement) {
  RequireNameParts(name, 2, statement);
  const auto& path = name.Path();
  if (path.size() == 2) {
    data.catalog = path[0].GetIdentifierName();
    data.schema = path[1].GetIdentifierName();
    return;
  }
  data.schema = path.back().GetIdentifierName();
}

void AssignTableName(const QualifiedName& name, HyleonRoleParseData& data, const char* statement) {
  RequireNameParts(name, 3, statement);
  const auto& path = name.Path();
  data.table = path.back().GetIdentifierName();
  if (path.size() >= 2) {
    data.schema = path[path.size() - 2].GetIdentifierName();
  }
  if (path.size() == 3) {
    data.catalog = path[0].GetIdentifierName();
  }
}

bool PrivilegeAllowed(HyleonRoleObjectKind kind, const std::string& privilege) {
  if (kind == HyleonRoleObjectKind::Catalog) {
    return privilege == "CONNECT" || privilege == "CREATE";
  }
  if (kind == HyleonRoleObjectKind::Schema) {
    return privilege == "USAGE" || privilege == "CREATE";
  }
  return privilege == "SELECT" || privilege == "INSERT" || privilege == "UPDATE" ||
         privilege == "DELETE" || privilege == "TRUNCATE";
}

std::vector<std::string> NormalizePrivileges(const std::vector<std::string>& privileges,
                                             HyleonRoleObjectKind kind, const char* object_name) {
  if (privileges.empty()) {
    throw ParserException("expected at least one privilege");
  }
  std::vector<std::string> normalized;
  normalized.reserve(privileges.size());
  for (const auto& raw : privileges) {
    auto privilege = ::hyleon::common::text::UnfoldAscii(raw);
    if (privilege == "ALL") {
      throw NotImplementedException("GRANT ALL is not supported; name each privilege explicitly");
    }
    if (!PrivilegeAllowed(kind, privilege)) {
      throw ParserException("privilege \"%s\" is not valid for %s", raw.c_str(), object_name);
    }
    normalized.push_back(std::move(privilege));
  }
  return normalized;
}

struct ParsedRoleOptions {
  std::optional<bool> can_login;
  std::optional<bool> superuser;
  bool password_seen = false;
  bool password_null = false;
  std::string password;
  size_t count = 0;
};

struct OptionTokens {
  std::vector<std::string> words;
  std::vector<std::string> strings;
};

void GatherOptionTokens(PEGTransformer& transformer, ParseResult& result, OptionTokens& tokens) {
  switch (result.type) {
    case ParseResultType::KEYWORD:
      tokens.words.push_back(
          ::hyleon::common::text::UnfoldAscii(result.Cast<KeywordParseResult>().keyword));
      return;
    case ParseResultType::IDENTIFIER:
      tokens.words.push_back(::hyleon::common::text::UnfoldAscii(
          result.Cast<IdentifierParseResult>().identifier.GetIdentifierName()));
      return;
    case ParseResultType::STRING:
      tokens.strings.push_back(transformer.Transform<std::string>(result));
      return;
    case ParseResultType::LIST: {
      auto& list = result.Cast<ListParseResult>();
      for (auto& child : list.GetChildren()) {
        GatherOptionTokens(transformer, child.get(), tokens);
      }
      return;
    }
    case ParseResultType::REPEAT: {
      auto& repeat = result.Cast<RepeatParseResult>();
      for (auto& child : repeat.GetChildren()) {
        GatherOptionTokens(transformer, child.get(), tokens);
      }
      return;
    }
    case ParseResultType::OPTIONAL: {
      auto& optional = result.Cast<OptionalParseResult>();
      if (optional.HasResult()) {
        GatherOptionTokens(transformer, optional.GetResult(), tokens);
      }
      return;
    }
    case ParseResultType::CHOICE:
      GatherOptionTokens(transformer, result.Cast<ChoiceParseResult>().GetResult(), tokens);
      return;
    default:
      return;
  }
}

std::string RoleTargetText(ParseResult& result) {
  switch (result.type) {
    case ParseResultType::KEYWORD:
      return ::hyleon::common::text::UnfoldAscii(result.Cast<KeywordParseResult>().keyword);
    case ParseResultType::IDENTIFIER:
      return result.Cast<IdentifierParseResult>().identifier.GetIdentifierName();
    case ParseResultType::LIST: {
      auto& list = result.Cast<ListParseResult>();
      for (auto& child : list.GetChildren()) {
        auto text = RoleTargetText(child.get());
        if (!text.empty()) {
          return text;
        }
      }
      return {};
    }
    case ParseResultType::OPTIONAL: {
      auto& optional = result.Cast<OptionalParseResult>();
      return optional.HasResult() ? RoleTargetText(optional.GetResult()) : std::string();
    }
    case ParseResultType::CHOICE:
      return RoleTargetText(result.Cast<ChoiceParseResult>().GetResult());
    case ParseResultType::REPEAT: {
      auto& repeat = result.Cast<RepeatParseResult>();
      for (auto& child : repeat.GetChildren()) {
        auto text = RoleTargetText(child.get());
        if (!text.empty()) {
          return text;
        }
      }
      return {};
    }
    default:
      return {};
  }
}

void SetRoleBoolean(std::optional<bool>& target, bool value, const char* clause) {
  if (target.has_value()) {
    throw ParserException("conflicting or redundant %s clauses", clause);
  }
  target = value;
}

void ApplyRoleOption(PEGTransformer& transformer, ParseResult& option, ParsedRoleOptions& options) {
  OptionTokens tokens;
  GatherOptionTokens(transformer, option, tokens);
  if (tokens.words.size() == 1 && tokens.words[0] == "LOGIN") {
    SetRoleBoolean(options.can_login, true, "LOGIN/NOLOGIN");
    options.count++;
    return;
  }
  if (tokens.words.size() == 1 && tokens.words[0] == "NOLOGIN") {
    SetRoleBoolean(options.can_login, false, "LOGIN/NOLOGIN");
    options.count++;
    return;
  }
  if (tokens.words.size() == 1 && tokens.words[0] == "SUPERUSER") {
    SetRoleBoolean(options.superuser, true, "SUPERUSER/NOSUPERUSER");
    options.count++;
    return;
  }
  if (tokens.words.size() == 1 && tokens.words[0] == "NOSUPERUSER") {
    SetRoleBoolean(options.superuser, false, "SUPERUSER/NOSUPERUSER");
    options.count++;
    return;
  }
  if (!tokens.words.empty() && tokens.words[0] == "PASSWORD") {
    if (options.password_seen) {
      throw ParserException("multiple PASSWORD clauses are not allowed");
    }
    options.password_seen = true;
    if (tokens.strings.size() == 1) {
      options.password_null = false;
      options.password = tokens.strings[0];
    } else if (tokens.words.size() == 2 && tokens.words[1] == "NULL") {
      options.password_null = true;
    } else {
      throw ParserException("PASSWORD expects a string literal or NULL");
    }
    options.count++;
    return;
  }
  throw ParserException("unrecognized role option");
}

void ApplyOptionContainer(PEGTransformer& transformer, ParseResult& node,
                          ParsedRoleOptions& options) {
  if (node.type == ParseResultType::OPTIONAL) {
    auto& optional = node.Cast<OptionalParseResult>();
    if (optional.HasResult()) {
      ApplyOptionContainer(transformer, optional.GetResult(), options);
    }
    return;
  }
  if (node.type == ParseResultType::REPEAT) {
    auto& repeat = node.Cast<RepeatParseResult>();
    for (auto& child : repeat.GetChildren()) {
      ApplyOptionContainer(transformer, child.get(), options);
    }
    return;
  }
  if (node.type == ParseResultType::LIST &&
      node.Cast<ListParseResult>().GetChildren().size() == 1) {
    ApplyOptionContainer(transformer, node.Cast<ListParseResult>().GetChild(0), options);
    return;
  }
  ApplyRoleOption(transformer, node, options);
}

ParsedRoleOptions ParseRoleOptions(PEGTransformer& transformer, ListParseResult& list) {
  ParsedRoleOptions options;
  ApplyOptionContainer(transformer, list.GetChild(4), options);
  return options;
}

arena_ptr<TransformResultValue> MakeRoleStatement(PEGTransformer& transformer,
                                                  unique_ptr<HyleonRoleParseData> data) {
  return HyleonExtensionStatementResult(transformer, HyleonRoleParserExtension(), std::move(data));
}

arena_ptr<TransformResultValue> FinalizePrivilegeList(PEGTransformer& transformer,
                                                      ParseResult& parse_result) {
  auto& outer = parse_result.Cast<ListParseResult>();
  ParseResult* list = &outer;
  if (outer.GetChildren().size() == 1) {
    list = &outer.GetChild(0);
  }
  vector<string> privileges;
  if (list->type == ParseResultType::LIST) {
    for (auto& child : PEGTransformerFactory::ExtractParseResultsFromList(*list)) {
      privileges.push_back(transformer.Transform<std::string>(child.get()));
    }
  }
  return transformer.MakeResult<vector<string>>(std::move(privileges));
}

arena_ptr<TransformResultValue> FinalizeCreateRole(PEGTransformer& transformer,
                                                   ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto options = ParseRoleOptions(transformer, list);
  if (options.password_seen && options.password_null) {
    throw ParserException("CREATE ROLE does not support PASSWORD NULL");
  }
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::CreateRole;
  data->role = transformer.Transform<std::string>(list, 2);
  data->can_login = options.can_login;
  data->superuser = options.superuser;
  data->password_set = options.password_seen && !options.password_null;
  data->password_null = options.password_null;
  data->password = std::move(options.password);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeAlterRole(PEGTransformer& transformer,
                                                  ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto options = ParseRoleOptions(transformer, list);
  if (options.count == 0) {
    throw ParserException("ALTER ROLE requires at least one option");
  }
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::AlterRole;
  data->role = RoleTargetText(list.GetChild(2));
  data->can_login = options.can_login;
  data->superuser = options.superuser;
  data->password_set = options.password_seen && !options.password_null;
  data->password_null = options.password_null;
  data->password = std::move(options.password);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeRoleNameList(PEGTransformer& transformer,
                                                     ParseResult& parse_result) {
  auto& outer = parse_result.Cast<ListParseResult>();
  ParseResult* list = &outer;
  if (outer.GetChildren().size() == 1) {
    list = &outer.GetChild(0);
  }
  vector<string> roles;
  if (list->type == ParseResultType::LIST) {
    for (auto& child : PEGTransformerFactory::ExtractParseResultsFromList(*list)) {
      roles.push_back(transformer.Transform<std::string>(child.get()));
    }
  } else {
    roles.push_back(transformer.Transform<std::string>(*list));
  }
  return transformer.MakeResult<vector<string>>(std::move(roles));
}

arena_ptr<TransformResultValue> FinalizeOwnedRoleSpec(PEGTransformer& transformer,
                                                      ParseResult& parse_result) {
  return transformer.MakeResult<std::string>(RoleTargetText(parse_result));
}

arena_ptr<TransformResultValue> FinalizeRenameRole(PEGTransformer& transformer,
                                                   ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::RenameRole;
  data->role = transformer.Transform<std::string>(list, 2);
  data->new_name = transformer.Transform<std::string>(list, 5);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeReassignOwned(PEGTransformer& transformer,
                                                      ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::ReassignOwned;
  data->roles = transformer.Transform<vector<string>>(list, 3);
  data->role = transformer.Transform<std::string>(list, 5);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeDropOwned(PEGTransformer& transformer,
                                                  ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::DropOwned;
  data->roles = transformer.Transform<vector<string>>(list, 3);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeDropRole(PEGTransformer& transformer,
                                                 ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  if (list.Child<OptionalParseResult>(3).HasResult()) {
    throw NotImplementedException("DROP ROLE CASCADE/RESTRICT is not supported");
  }
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::DropRole;
  data->role = transformer.Transform<std::string>(list, 2);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeGrantRole(PEGTransformer& transformer,
                                                  ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  if (list.Child<OptionalParseResult>(4).HasResult()) {
    throw NotImplementedException("GRANT role WITH GRANT OPTION is not supported");
  }
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::GrantRole;
  data->role = transformer.Transform<std::string>(list, 1);
  data->member = transformer.Transform<std::string>(list, 3);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeRevokeRole(PEGTransformer& transformer,
                                                   ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  if (list.Child<OptionalParseResult>(1).HasResult()) {
    throw NotImplementedException("REVOKE role ADMIN OPTION FOR is not supported");
  }
  if (list.Child<OptionalParseResult>(5).HasResult()) {
    throw NotImplementedException("REVOKE role CASCADE/RESTRICT is not supported");
  }
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::RevokeRole;
  data->role = transformer.Transform<std::string>(list, 2);
  data->member = transformer.Transform<std::string>(list, 4);
  return MakeRoleStatement(transformer, std::move(data));
}

unique_ptr<HyleonRoleParseData> ParsePrivilegeStatement(PEGTransformer& transformer,
                                                        ListParseResult& list, bool grant,
                                                        HyleonRoleObjectKind kind) {
  if (grant) {
    if (list.Child<OptionalParseResult>(7).HasResult()) {
      throw NotImplementedException("GRANT ... WITH GRANT OPTION is not supported");
    }
    if (list.Child<OptionalParseResult>(8).HasResult()) {
      throw NotImplementedException("GRANT ... CASCADE/RESTRICT is not supported");
    }
  } else {
    if (list.Child<OptionalParseResult>(1).HasResult()) {
      throw NotImplementedException("REVOKE GRANT OPTION FOR is not supported");
    }
    if (list.Child<OptionalParseResult>(8).HasResult()) {
      throw NotImplementedException("REVOKE ... CASCADE/RESTRICT is not supported");
    }
  }
  const size_t privilege_index = grant ? 1 : 2;
  const size_t name_index = grant ? 4 : 5;
  const size_t role_index = grant ? 6 : 7;
  const char* object_name = "TABLE";
  if (kind == HyleonRoleObjectKind::Catalog) {
    object_name = "DATABASE";
  } else if (kind == HyleonRoleObjectKind::Schema) {
    object_name = "SCHEMA";
  }
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = grant ? HyleonRoleParseData::Kind::GrantPrivilege
                     : HyleonRoleParseData::Kind::RevokePrivilege;
  data->object_kind = kind;
  auto raw_privileges = transformer.Transform<vector<string>>(list, privilege_index);
  data->privileges = NormalizePrivileges(raw_privileges, kind, object_name);
  if (kind == HyleonRoleObjectKind::Catalog) {
    data->catalog = transformer.Transform<std::string>(list, name_index);
  } else if (kind == HyleonRoleObjectKind::Schema) {
    const auto name = transformer.Transform<QualifiedName>(list, name_index);
    AssignSchemaName(name, *data, "SCHEMA");
  } else {
    const auto name = transformer.Transform<QualifiedName>(list, name_index);
    AssignTableName(name, *data, "TABLE");
  }
  data->role = transformer.Transform<std::string>(list, role_index);
  return data;
}

arena_ptr<TransformResultValue> FinalizeGrantDatabasePrivilege(PEGTransformer& transformer,
                                                               ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  return MakeRoleStatement(
      transformer, ParsePrivilegeStatement(transformer, list, true, HyleonRoleObjectKind::Catalog));
}

arena_ptr<TransformResultValue> FinalizeGrantSchemaPrivilege(PEGTransformer& transformer,
                                                             ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  return MakeRoleStatement(
      transformer, ParsePrivilegeStatement(transformer, list, true, HyleonRoleObjectKind::Schema));
}

arena_ptr<TransformResultValue> FinalizeGrantTablePrivilege(PEGTransformer& transformer,
                                                            ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  return MakeRoleStatement(
      transformer, ParsePrivilegeStatement(transformer, list, true, HyleonRoleObjectKind::Table));
}

arena_ptr<TransformResultValue> FinalizeRevokeDatabasePrivilege(PEGTransformer& transformer,
                                                                ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  return MakeRoleStatement(transformer, ParsePrivilegeStatement(transformer, list, false,
                                                                HyleonRoleObjectKind::Catalog));
}

arena_ptr<TransformResultValue> FinalizeRevokeSchemaPrivilege(PEGTransformer& transformer,
                                                              ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  return MakeRoleStatement(
      transformer, ParsePrivilegeStatement(transformer, list, false, HyleonRoleObjectKind::Schema));
}

arena_ptr<TransformResultValue> FinalizeRevokeTablePrivilege(PEGTransformer& transformer,
                                                             ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  return MakeRoleStatement(
      transformer, ParsePrivilegeStatement(transformer, list, false, HyleonRoleObjectKind::Table));
}

arena_ptr<TransformResultValue> FinalizeAlterDatabaseOwner(PEGTransformer& transformer,
                                                           ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::AlterOwner;
  data->object_kind = HyleonRoleObjectKind::Catalog;
  data->catalog = transformer.Transform<std::string>(list, 2);
  data->role = transformer.Transform<std::string>(list, 5);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeAlterSchemaOwner(PEGTransformer& transformer,
                                                         ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::AlterOwner;
  data->object_kind = HyleonRoleObjectKind::Schema;
  AssignSchemaName(transformer.Transform<QualifiedName>(list, 2), *data, "SCHEMA");
  data->role = transformer.Transform<std::string>(list, 5);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeAlterTableOwner(PEGTransformer& transformer,
                                                        ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto data = make_uniq<HyleonRoleParseData>();
  data->kind = HyleonRoleParseData::Kind::AlterOwner;
  data->object_kind = HyleonRoleObjectKind::Table;
  AssignTableName(transformer.Transform<QualifiedName>(list, 2), *data, "TABLE");
  data->role = transformer.Transform<std::string>(list, 5);
  return MakeRoleStatement(transformer, std::move(data));
}

arena_ptr<TransformResultValue> FinalizeCreateUser([[maybe_unused]] PEGTransformer& transformer,
                                                   [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException("CREATE USER is not supported; use CREATE ROLE");
}

arena_ptr<TransformResultValue> FinalizeGrantAllInSchema(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException("GRANT ... ON ALL ... IN SCHEMA is not supported");
}

arena_ptr<TransformResultValue> FinalizeRevokeAllInSchema(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException("REVOKE ... ON ALL ... IN SCHEMA is not supported");
}

arena_ptr<TransformResultValue> FinalizeAlterDefaultPrivileges(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException("ALTER DEFAULT PRIVILEGES is not supported");
}

arena_ptr<TransformResultValue> FinalizeSetRole([[maybe_unused]] PEGTransformer& transformer,
                                                [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException("SET ROLE is not supported");
}

arena_ptr<TransformResultValue> FinalizeResetRole([[maybe_unused]] PEGTransformer& transformer,
                                                  [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException("RESET ROLE is not supported");
}

arena_ptr<TransformResultValue> FinalizeRowLevelSecurity(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException("row level security is not supported");
}

arena_ptr<TransformResultValue> FinalizePolicyStatement(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException("row level security policies are not supported");
}

}

std::vector<GrammarChange> HyleonRoleGrammarChanges() {
  std::vector<GrammarChange> changes;
  changes.push_back(GrammarChange::AddRule(
      "HyleonRoleOption <- 'LOGIN' / 'NOLOGIN' / 'SUPERUSER' / 'NOSUPERUSER' / "
      "('PASSWORD' 'NULL') / ('PASSWORD' StringLiteral)"));
  changes.push_back(GrammarChange::AddRule("HyleonPrivilegeList <- List(ColLabel)",
                                           StartHyleonRule<FinalizePrivilegeList>));
  changes.push_back(GrammarChange::AddRule("HyleonGrantOptionTail <- 'WITH' 'GRANT' 'OPTION'"));
  changes.push_back(GrammarChange::AddRule("HyleonDropBehaviorTail <- 'CASCADE' / 'RESTRICT'"));
  changes.push_back(GrammarChange::AddRule("HyleonGrantOptionFor <- 'GRANT' 'OPTION' 'FOR'"));
  changes.push_back(GrammarChange::AddRule("HyleonAdminOptionFor <- 'ADMIN' 'OPTION' 'FOR'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonRoleGrantTail <- 'WITH' ('GRANT' / 'ADMIN') 'OPTION'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonAllObjectKind <- 'TABLES' / 'SEQUENCES' / 'FUNCTIONS' / "
                             "'PROCEDURES' / 'ROUTINES'"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonPolicyClause <- 'AS' ('PERMISSIVE' / 'RESTRICTIVE') / 'FOR' ('ALL' / 'SELECT' / "
      "'INSERT' / 'UPDATE' / 'DELETE') / 'TO' List(ColLabel) / 'USING' Parens(Expression) / "
      "'WITH' 'CHECK' Parens(Expression)"));
  changes.push_back(
      GrammarChange::AddRule("HyleonRoleTarget <- Identifier / StringLiteral / 'NONE' / "
                             "'DEFAULT' / 'CURRENT_USER' / 'SESSION_USER' / 'PUBLIC'"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonDefaultPrivilegesFor <- 'FOR' ('ROLE' / 'USER') Identifier (',' Identifier)*"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonDefaultPrivilegesIn <- 'IN' 'SCHEMA' Identifier (',' Identifier)*"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateRoleStatement <- 'CREATE' 'ROLE' Identifier 'WITH'? HyleonRoleOption*",
      StartHyleonRule<FinalizeCreateRole>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateUserStatement <- 'CREATE' 'USER' Identifier 'WITH'? HyleonRoleOption*",
      StartHyleonRule<FinalizeCreateUser>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterRoleName <- Identifier / 'CURRENT_USER' / 'SESSION_USER'"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterRoleStatement <- 'ALTER' 'ROLE' HyleonAlterRoleName 'WITH'? HyleonRoleOption*",
      StartHyleonRule<FinalizeAlterRole>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterRoleRenameStatement <- 'ALTER' 'ROLE' Identifier 'RENAME' 'TO' Identifier",
      StartHyleonRule<FinalizeRenameRole>));
  changes.push_back(
      GrammarChange::AddRule("HyleonOwnedRoleSpec <- Identifier / 'CURRENT_USER' / 'SESSION_USER'",
                             StartHyleonRule<FinalizeOwnedRoleSpec>));
  changes.push_back(GrammarChange::AddRule("HyleonRoleNameList <- List(HyleonOwnedRoleSpec)",
                                           StartHyleonRule<FinalizeRoleNameList>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonReassignOwnedStatement <- 'REASSIGN' 'OWNED' 'BY' HyleonRoleNameList 'TO' "
      "HyleonOwnedRoleSpec",
      StartHyleonRule<FinalizeReassignOwned>));
  changes.push_back(
      GrammarChange::AddRule("HyleonDropOwnedStatement <- 'DROP' 'OWNED' 'BY' HyleonRoleNameList",
                             StartHyleonRule<FinalizeDropOwned>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonDropRoleStatement <- 'DROP' 'ROLE' Identifier HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeDropRole>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonGrantRoleStatement <- 'GRANT' Identifier 'TO' Identifier HyleonRoleGrantTail?",
      StartHyleonRule<FinalizeGrantRole>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonRevokeRoleStatement <- 'REVOKE' HyleonAdminOptionFor? Identifier 'FROM' Identifier "
      "HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeRevokeRole>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonGrantDatabasePrivilegeStatement <- 'GRANT' HyleonPrivilegeList 'ON' 'DATABASE' "
      "Identifier 'TO' Identifier HyleonGrantOptionTail? HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeGrantDatabasePrivilege>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonGrantSchemaPrivilegeStatement <- 'GRANT' HyleonPrivilegeList 'ON' 'SCHEMA' "
      "QualifiedName 'TO' Identifier HyleonGrantOptionTail? HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeGrantSchemaPrivilege>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonGrantTablePrivilegeStatement <- 'GRANT' HyleonPrivilegeList 'ON' 'TABLE' "
      "QualifiedName 'TO' Identifier HyleonGrantOptionTail? HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeGrantTablePrivilege>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonGrantAllInSchemaStatement <- 'GRANT' HyleonPrivilegeList 'ON' 'ALL' "
      "HyleonAllObjectKind 'IN' 'SCHEMA' List(Identifier) 'TO' Identifier HyleonGrantOptionTail? "
      "HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeGrantAllInSchema>));
  changes.push_back(
      GrammarChange::AddRule("HyleonRevokeDatabasePrivilegeStatement <- 'REVOKE' "
                             "HyleonGrantOptionFor? HyleonPrivilegeList "
                             "'ON' 'DATABASE' Identifier 'FROM' Identifier HyleonDropBehaviorTail?",
                             StartHyleonRule<FinalizeRevokeDatabasePrivilege>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonRevokeSchemaPrivilegeStatement <- 'REVOKE' HyleonGrantOptionFor? HyleonPrivilegeList "
      "'ON' 'SCHEMA' QualifiedName 'FROM' Identifier HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeRevokeSchemaPrivilege>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonRevokeTablePrivilegeStatement <- 'REVOKE' HyleonGrantOptionFor? HyleonPrivilegeList "
      "'ON' 'TABLE' QualifiedName 'FROM' Identifier HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeRevokeTablePrivilege>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonRevokeAllInSchemaStatement <- 'REVOKE' HyleonGrantOptionFor? HyleonPrivilegeList "
      "'ON' 'ALL' HyleonAllObjectKind 'IN' 'SCHEMA' List(Identifier) 'FROM' Identifier "
      "HyleonDropBehaviorTail?",
      StartHyleonRule<FinalizeRevokeAllInSchema>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterDatabaseOwnerStatement <- 'ALTER' 'DATABASE' Identifier 'OWNER' 'TO' Identifier",
      StartHyleonRule<FinalizeAlterDatabaseOwner>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterSchemaOwnerStatement <- 'ALTER' 'SCHEMA' QualifiedName 'OWNER' 'TO' Identifier",
      StartHyleonRule<FinalizeAlterSchemaOwner>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterTableOwnerStatement <- 'ALTER' 'TABLE' QualifiedName 'OWNER' 'TO' Identifier",
      StartHyleonRule<FinalizeAlterTableOwner>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonSetRoleStatement <- 'SET' ('SESSION' / 'LOCAL')? 'ROLE' HyleonRoleTarget",
      StartHyleonRule<FinalizeSetRole>));
  changes.push_back(GrammarChange::AddRule("HyleonResetRoleStatement <- 'RESET' 'ROLE'",
                                           StartHyleonRule<FinalizeResetRole>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreatePolicyStatement <- 'CREATE' 'POLICY' Identifier 'ON' QualifiedName "
      "HyleonPolicyClause*",
      StartHyleonRule<FinalizePolicyStatement>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterPolicyStatement <- 'ALTER' 'POLICY' Identifier 'ON' QualifiedName "
      "HyleonPolicyClause*",
      StartHyleonRule<FinalizePolicyStatement>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonDropPolicyStatement <- 'DROP' 'POLICY' IfExists? Identifier 'ON' QualifiedName",
      StartHyleonRule<FinalizePolicyStatement>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterTableRowLevelSecurityStatement <- 'ALTER' 'TABLE' IfExists? QualifiedName "
      "('ENABLE' / 'DISABLE' / 'FORCE' / 'NO' 'FORCE') 'ROW' 'LEVEL' 'SECURITY'",
      StartHyleonRule<FinalizeRowLevelSecurity>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonAlterDefaultPrivilegesStatement <- 'ALTER' 'DEFAULT' 'PRIVILEGES' "
      "HyleonDefaultPrivilegesFor? HyleonDefaultPrivilegesIn? ('GRANT' / 'REVOKE') "
      "HyleonPrivilegeList 'ON' ('TABLES' / 'SEQUENCES' / 'FUNCTIONS' / 'TYPES' / 'SCHEMAS' / "
      "'PROCEDURES' / 'ROUTINES') ('TO' / 'FROM') Identifier (HyleonGrantOptionTail / "
      "HyleonDropBehaviorTail)?",
      StartHyleonRule<FinalizeAlterDefaultPrivileges>));
  for (const char* const rule : {"HyleonAlterDefaultPrivilegesStatement",
                                 "HyleonAlterTableRowLevelSecurityStatement",
                                 "HyleonDropPolicyStatement",
                                 "HyleonAlterPolicyStatement",
                                 "HyleonCreatePolicyStatement",
                                 "HyleonResetRoleStatement",
                                 "HyleonSetRoleStatement",
                                 "HyleonAlterTableOwnerStatement",
                                 "HyleonAlterSchemaOwnerStatement",
                                 "HyleonAlterDatabaseOwnerStatement",
                                 "HyleonRevokeAllInSchemaStatement",
                                 "HyleonRevokeTablePrivilegeStatement",
                                 "HyleonRevokeSchemaPrivilegeStatement",
                                 "HyleonRevokeDatabasePrivilegeStatement",
                                 "HyleonGrantAllInSchemaStatement",
                                 "HyleonGrantTablePrivilegeStatement",
                                 "HyleonGrantSchemaPrivilegeStatement",
                                 "HyleonGrantDatabasePrivilegeStatement",
                                 "HyleonRevokeRoleStatement",
                                 "HyleonGrantRoleStatement",
                                 "HyleonDropOwnedStatement",
                                 "HyleonReassignOwnedStatement",
                                 "HyleonDropRoleStatement",
                                 "HyleonAlterRoleStatement",
                                 "HyleonAlterRoleRenameStatement",
                                 "HyleonCreateUserStatement",
                                 "HyleonCreateRoleStatement"}) {
    changes.push_back(GrammarChange::PrependChoice("Statement", rule));
  }
  return changes;
}

}
