#include "function_library/function_statements.hpp"
#include "positional_arguments.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "exception_classify.hpp"
#include "function_library/function_type_list.hpp"
#include "function_library/library_path.hpp"
#include "lance_metadata_store.hpp"
#include "metadata/metadata_store.hpp"
#include "metadata/metadata_write_policy.hpp"
#include "parser_extension_plan.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/server_diagnostics.hpp"
#include "session_option.hpp"

namespace duckdb {

namespace {

constexpr const char* kTableReturnPrefix = "TABLE(";

vector<LogicalType> ParseTypes(ClientContext& context, const std::string& types,
                               const std::string& what) {
  vector<LogicalType> parsed;
  for (const auto& entry : function_library::SplitTypeList(types)) {
    try {
      parsed.push_back(TransformStringToLogicalType(entry, context));
    } catch (std::exception& error) {
      HyleonRethrowIfFatal(error, hyleon::pgwire::FailureGranularity::Row);
      throw ParserException("'%s' is not a type name in %s", entry, what);
    }
  }
  return parsed;
}

std::string TypeListOf(const vector<LogicalType>& types) {
  std::string list;
  for (const auto& type : types) {
    list += (list.empty() ? "" : ", ") + type.ToString();
  }
  return list;
}

std::string SignatureOf(const vector<LogicalType>& types) {
  return "(" + TypeListOf(types) + ")";
}

std::string StripBrackets(std::string types) {
  if (!types.empty() && types.front() == '[') {
    types.erase(types.begin());
  }
  if (!types.empty() && types.back() == ']') {
    types.pop_back();
  }
  return types;
}

void LoadLibrary(ClientContext& context, const std::string& path) {
  Connection connection(DatabaseInstance::GetDatabase(context));
  auto result = connection.Query("LOAD " + SQLString::ToString(path));
  if (hyleon::pgwire::Failed(result.get())) {
    throw InvalidInputException(
        "cannot load the shared library %s: %s\nA library has to be built against this engine's C "
        "API; a deployment that turns signature checking off accepts a library without one.",
        path, hyleon::pgwire::DescribeFailure(result.get()).message);
  }
}

struct RegisteredOverload {
  std::string symbol;
  std::string arguments;
  bool table = false;
};

vector<RegisteredOverload> InternalOverloads(ClientContext& context) {
  Connection connection(DatabaseInstance::GetDatabase(context));
  auto result = connection.Query(
      "SELECT function_name, parameter_types, function_type FROM duckdb_functions() "
      "WHERE database_name = 'system' AND internal");
  if (hyleon::pgwire::Failed(result.get())) {
    throw InvalidInputException("cannot read the functions the engine holds: %s",
                                hyleon::pgwire::DescribeFailure(result.get()).message);
  }
  vector<RegisteredOverload> overloads;
  for (auto chunk = result->Fetch(); chunk; chunk = result->Fetch()) {
    for (idx_t row = 0; row < chunk->size(); row++) {
      RegisteredOverload overload;
      overload.symbol = chunk->GetValue(0, row).ToString();
      overload.arguments = StripBrackets(chunk->GetValue(1, row).ToString());
      overload.table = chunk->GetValue(2, row).ToString() == "table";
      overloads.push_back(std::move(overload));
    }
  }
  return overloads;
}

bool HoldsDeclaredTypesFrom(ClientContext& context, const std::string& declared,
                            const RegisteredOverload& registered) {
  try {
    const auto declared_types = ParseTypes(context, StripBrackets(declared), registered.symbol);
    return TypeListOf(declared_types) == registered.arguments;
  } catch (std::exception& error) {
    HyleonRethrowIfFatal(error, hyleon::pgwire::FailureGranularity::Row);
    return false;
  }
}

bool HoldsDeclaredTypes(ClientContext& context, const std::string& declared,
                        const RegisteredOverload& registered) {
  return HoldsDeclaredTypesFrom(context, declared, registered);
}

bool HoldsOverload(const vector<RegisteredOverload>& overloads, const RegisteredOverload& wanted) {
  return std::any_of(overloads.begin(), overloads.end(), [&](const RegisteredOverload& overload) {
    return overload.symbol == wanted.symbol && overload.arguments == wanted.arguments;
  });
}

struct FunctionLibraryState {
  std::mutex lock;
  std::unordered_map<std::string, vector<RegisteredOverload>> overloads;
  std::unordered_map<std::string, std::string> builds;
};

FunctionLibraryState& FunctionLibrary() {
  static FunctionLibraryState state;
  return state;
}

vector<RegisteredOverload> LoadAndRecordOverloads(ClientContext& context, const std::string& path,
                                                  const std::string& content_digest,
                                                  const RegisteredOverload& declared) {
  auto& state = FunctionLibrary();
  std::lock_guard<std::mutex> const guard(state.lock);
  auto recorded = state.overloads.find(content_digest);
  if (recorded != state.overloads.end()) {
    return recorded->second;
  }
  auto loaded = state.builds.find(path);
  if (loaded != state.builds.end()) {
    throw InvalidInputException(
        "the shared library %s was already loaded with different bytes; the engine cannot unload "
        "code, so restart the server to load this build",
        path);
  }
  const auto before = InternalOverloads(context);
  if (HoldsOverload(before, declared)) {
    throw BinderException(
        "the shared library does not register %s: another shared library registered that symbol",
        declared.symbol);
  }
  LoadLibrary(context, path);
  state.builds[path] = content_digest;
  const auto after = InternalOverloads(context);
  vector<RegisteredOverload> added;
  for (const auto& overload : after) {
    if (!HoldsOverload(before, overload)) {
      added.push_back(overload);
    }
  }
  state.overloads[content_digest] = added;
  return added;
}

void RequireDeclaredOverload(ClientContext& context, const vector<RegisteredOverload>& registered,
                             const std::string& symbol, const vector<LogicalType>& arguments) {
  std::string available;
  std::string own;
  bool named = false;
  const auto declared = TypeListOf(arguments);
  for (const auto& overload : registered) {
    available += (available.empty() ? "" : ", ") + overload.symbol + "(" + overload.arguments + ")";
    if (overload.symbol != symbol) {
      continue;
    }
    named = true;
    own += (own.empty() ? "" : ", ") + overload.symbol + "(" + overload.arguments + ")";
    if (overload.arguments == declared) {
      return;
    }
  }
  if (named) {
    throw BinderException(
        "the shared library registers no function %s%s; it registers %s. A library exposes one "
        "signature per name, so a second one under the same name is not registered at all",
        symbol, SignatureOf(arguments), own);
  }
  const auto engine_wide = InternalOverloads(context);
  const bool elsewhere =
      std::any_of(engine_wide.begin(), engine_wide.end(),
                  [&](const RegisteredOverload& overload) { return overload.symbol == symbol; });
  if (elsewhere) {
    throw BinderException(
        "the shared library does not register %s: another shared library registered that symbol",
        symbol);
  }
  throw BinderException("the shared library registers no function named %s; it registers %s",
                        symbol, available.empty() ? std::string("nothing") : available);
}

bool IsTableReturn(const std::string& return_type) {
  return return_type.starts_with(kTableReturnPrefix);
}

void DropShadowMacro(ClientContext& context, const std::string& name);

std::string ShadowCatalog(ClientContext& context) {
  auto configured =
      physical_ai::ReadOptionText(context, function_library::HYLEON_FUNCTION_OPTIONS(),
                                  function_library::HYLEON_FUNCTION_OPTION_DEFAULT_CATALOG);
  if (!configured.empty()) {
    return configured;
  }
  return Catalog::GetCatalog(context, Identifier()).GetName().GetIdentifierName();
}

std::string ShadowSchema(ClientContext& context, const std::string& catalog) {
  for (auto name : {std::string("public"), std::string(DEFAULT_SCHEMA)}) {
    if (Catalog::GetSchema(context, Identifier(catalog), Identifier(name),
                           OnEntryNotFound::RETURN_NULL)) {
      return name;
    }
  }
  throw InvalidInputException("the catalog %s has no schema a shadow could be written to", catalog);
}

std::string ShadowName(ClientContext& context, const std::string& name) {
  const auto catalog = ShadowCatalog(context);
  return SQLQuotedIdentifier::ToString(catalog) + "." +
         SQLQuotedIdentifier::ToString(ShadowSchema(context, catalog)) + "." +
         SQLQuotedIdentifier::ToString(name);
}

void ShadowSymbol(ClientContext& context, const std::string& name,
                  const std::string& argument_types, bool table_function,
                  const std::string& message) {
  DropShadowMacro(context, name);
  std::string parameters;
  size_t index = 0;
  for (const auto& argument : function_library::SplitTypeList(argument_types)) {
    parameters += parameters.empty() ? "" : ", ";
    std::string parameter_name = "p";
    parameter_name += std::to_string(++index);
    parameters += SQLQuotedIdentifier::ToString(parameter_name);
    parameters += " ";
    parameters += argument;
  }
  std::string failure = "error(";
  failure += SQLString::ToString(message);
  failure += ")";
  Connection connection(DatabaseInstance::GetDatabase(context));
  auto created = connection.Query(
      "CREATE MACRO " + ShadowName(context, name) + "(" + parameters + ") " +
      (table_function ? "AS TABLE SELECT 1 AS dropped WHERE " + failure + " IS NULL"
                      : "AS " + failure));
  if (hyleon::pgwire::Failed(created.get())) {
    throw InvalidInputException("cannot shadow the function %s: %s", name,
                                hyleon::pgwire::DescribeFailure(created.get()).message);
  }
}

void ShadowFunction(ClientContext& context, const hyleon::metadata::FunctionInfo& function) {
  ShadowSymbol(context, function.name, function.argument_types, IsTableReturn(function.return_type),
               "function " + function.name + " has been dropped");
}

void ShadowUndeclaredFunctions(ClientContext& context,
                               const vector<RegisteredOverload>& overloads) {
  if (overloads.empty()) {
    return;
  }
  auto& store = GetMetadataStore(context);
  const auto declared = store.ListFunctions();
  for (const auto& overload : overloads) {
    const bool covered = std::any_of(
        declared.begin(), declared.end(), [&](const hyleon::metadata::FunctionInfo& function) {
          return !function.disabled && function.name == overload.symbol &&
                 HoldsDeclaredTypes(context, function.argument_types, overload);
        });
    if (covered) {
      continue;
    }
    ShadowSymbol(
        context, overload.symbol, overload.arguments, overload.table,
        "function " + overload.symbol + " has no declaration: run CREATE FUNCTION to declare it");
  }
}

void DropShadowMacro(ClientContext& context, const std::string& name) {
  Connection connection(DatabaseInstance::GetDatabase(context));
  auto kinds = connection.Query(
      "SELECT function_type FROM duckdb_functions() WHERE function_name = " +
      SQLString::ToString(name) +
      " AND database_name = " + SQLString::ToString(ShadowCatalog(context)) +
      " AND schema_name = " + SQLString::ToString(ShadowSchema(context, ShadowCatalog(context))) +
      " AND function_type IN ('macro', 'table_macro')");
  if (hyleon::pgwire::Failed(kinds.get())) {
    throw InvalidInputException("cannot read the functions named %s: %s", name,
                                hyleon::pgwire::DescribeFailure(kinds.get()).message);
  }
  if (kinds->Fetch() == nullptr) {
    return;
  }
  auto dropped = connection.Query("DROP MACRO IF EXISTS " + ShadowName(context, name));
  if (hyleon::pgwire::Failed(dropped.get())) {
    throw InvalidInputException("cannot clear the shadow of %s: %s", name,
                                hyleon::pgwire::DescribeFailure(dropped.get()).message);
  }
}

struct Declaration {
  std::string name;
  std::string argument_types;
  std::string return_type;
  std::string library;
};

vector<RegisteredOverload> LoadDeclared(ClientContext& context, const Declaration& declaration,
                                        const std::string& path,
                                        const std::string& content_digest) {
  auto arguments = ParseTypes(context, declaration.argument_types, declaration.name);
  RegisteredOverload wanted;
  wanted.symbol = declaration.name;
  wanted.arguments = TypeListOf(arguments);
  const auto registered = LoadAndRecordOverloads(context, path, content_digest, wanted);
  RequireDeclaredOverload(context, registered, declaration.name, arguments);
  return registered;
}

void RegisterFunction(ClientContext& context, const Declaration& declaration) {
  auto& store = GetMetadataStore(context);
  const auto path = function_library::ResolveLibraryPath(context, declaration.library);
  const auto content_digest = function_library::DigestOfFile(context, path);
  const auto registered = LoadDeclared(context, declaration, path, content_digest);
  ShadowUndeclaredFunctions(context, registered);
  DropShadowMacro(context, declaration.name);

  hyleon::metadata::FunctionInfo info;
  info.name = declaration.name;
  info.argument_types = declaration.argument_types;
  info.return_type = declaration.return_type;
  info.library = declaration.library;
  info.content_digest = content_digest;
  info.disabled = false;
  hyleon::metadata::RequireChanged(
      store.UpsertFunction(info),
      hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kCreate, "function",
                                         declaration.name});
}

struct CreateFunctionBindData : public TableFunctionData {
  std::string name;
  std::string argument_types;
  std::string return_type;
  std::string library;
  std::string symbol;
  bool or_replace = false;
  bool if_not_exists = false;
};

struct DropFunctionBindData : public TableFunctionData {
  std::string name;
  bool if_exists = false;
};

struct RunOnceState : public GlobalTableFunctionState {
  bool done = false;
};

unique_ptr<GlobalTableFunctionState> RunOnceInit([[maybe_unused]] ClientContext& context,
                                                 [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<RunOnceState>();
}

unique_ptr<FunctionData> CreateFunctionBind([[maybe_unused]] ClientContext& context,
                                            TableFunctionBindInput& input,
                                            vector<LogicalType>& return_types,
                                            vector<Identifier>& names) {
  auto data = make_uniq<CreateFunctionBindData>();
  data->name = physical_ai::ArgumentString(input, 0, "CreateFunctionBind");
  data->argument_types = physical_ai::ArgumentString(input, 1, "CreateFunctionBind");
  data->return_type = physical_ai::ArgumentString(input, 2, "CreateFunctionBind");
  data->library = physical_ai::ArgumentString(input, 3, "CreateFunctionBind");
  data->symbol = physical_ai::ArgumentString(input, 4, "CreateFunctionBind");
  data->or_replace = physical_ai::ArgumentBool(input, 5, "CreateFunctionBind");
  data->if_not_exists = physical_ai::ArgumentBool(input, 6, "CreateFunctionBind");
  return_types = {LogicalType::VARCHAR};
  names = {"name"};
  return data;
}

void CreateFunctionExec(ClientContext& context, TableFunctionInput& input, DataChunk& output) {
  auto& state = input.global_state->Cast<RunOnceState>();
  if (state.done) {
    output.CheckCardinality(0);
    return;
  }
  state.done = true;
  const auto& bind = input.bind_data->Cast<CreateFunctionBindData>();
  auto& store = GetMetadataStore(context);
  hyleon::metadata::FunctionInfo existing;
  const bool declared = store.GetFunction(bind.name, existing);
  if (declared && !bind.or_replace) {
    if (bind.if_not_exists) {
      output.data[0].Append(Value(bind.name));
      output.CheckCardinality(1);
      return;
    }
    throw CatalogException(
        "function %s already exists; CREATE OR REPLACE FUNCTION brings it back, DROP FUNCTION "
        "leaves the row that keeps the name taken",
        bind.name);
  }
  Declaration declaration;
  declaration.name = bind.name;
  declaration.argument_types = bind.argument_types;
  declaration.return_type = bind.return_type;
  declaration.library = bind.library;
  RegisterFunction(context, declaration);
  output.data[0].Append(Value(bind.name));
  output.CheckCardinality(1);
}

unique_ptr<FunctionData> DropFunctionBind([[maybe_unused]] ClientContext& context,
                                          TableFunctionBindInput& input,
                                          vector<LogicalType>& return_types,
                                          vector<Identifier>& names) {
  auto data = make_uniq<DropFunctionBindData>();
  data->name = physical_ai::ArgumentString(input, 0, "DropFunctionBind");
  data->if_exists = physical_ai::ArgumentBool(input, 1, "DropFunctionBind");
  return_types = {LogicalType::VARCHAR};
  names = {"name"};
  return data;
}

void DropFunctionExec(ClientContext& context, TableFunctionInput& input, DataChunk& output) {
  auto& state = input.global_state->Cast<RunOnceState>();
  if (state.done) {
    output.CheckCardinality(0);
    return;
  }
  state.done = true;
  const auto& bind = input.bind_data->Cast<DropFunctionBindData>();
  auto& store = GetMetadataStore(context);
  hyleon::metadata::FunctionInfo existing;
  if (!store.GetFunction(bind.name, existing)) {
    Connection connection(DatabaseInstance::GetDatabase(context));
    const auto dropped = connection.Query("DROP MACRO IF EXISTS " + ShadowName(context, bind.name));
    if (hyleon::pgwire::Failed(dropped.get())) {
      throw CatalogException("function %s does not exist: %s", bind.name,
                             hyleon::pgwire::DescribeFailure(dropped.get()).message);
    }
    output.CheckCardinality(0);
    return;
  }
  if (existing.disabled) {
    if (bind.if_exists) {
      output.CheckCardinality(0);
      return;
    }
    throw CatalogException("function %s was already dropped", bind.name);
  }
  const auto dropped_row = store.SetFunctionDisabled(bind.name, true);
  if (!hyleon::metadata::ChangedOrUnchanged(dropped_row)) {
    hyleon::metadata::RequireChanged(
        dropped_row, hyleon::metadata::WriteExpectation{hyleon::metadata::WriteOp::kUpdate,
                                                        "function", bind.name});
  }
  ShadowFunction(context, existing);
  output.data[0].Append(Value(bind.name));
  output.CheckCardinality(1);
}

TableFunction HyleonCreateFunctionTableFunction() {
  vector<LogicalType> arguments(7, LogicalType::VARCHAR);
  arguments[5] = LogicalType::BOOLEAN;
  arguments[6] = LogicalType::BOOLEAN;
  return {Identifier("__hyleon_create_function"), arguments, CreateFunctionExec, CreateFunctionBind,
          RunOnceInit};
}

TableFunction HyleonDropFunctionTableFunction() {
  vector<LogicalType> const arguments = {LogicalType::VARCHAR, LogicalType::BOOLEAN};
  return {Identifier("__hyleon_drop_function"), arguments, DropFunctionExec, DropFunctionBind,
          RunOnceInit};
}

struct ListFunctionsBindData : public TableFunctionData {};

struct ListFunctionsState : public GlobalTableFunctionState {
  bool finished = false;
};

std::string StateOf(const hyleon::metadata::FunctionInfo& function) {
  if (function.disabled) {
    return "disabled";
  }
  return function.restore_error.empty() ? "active" : "unavailable";
}

std::string ReasonOf(const std::exception& error) {
  const std::string text = error.what();
  const std::string reason = HyleonDecodedExceptionMessage(text);
  return reason.empty() ? text : reason;
}

void RecordRestoreErrorInto(const std::string& name, const std::string& error,
                            hyleon::metadata::MetadataStore& store) {
  std::string reason;
  try {
    const hyleon::metadata::WriteExpectation expectation{hyleon::metadata::WriteOp::kUpdate,
                                                         "function", name};
    const auto written = store.SetFunctionRestoreError(name, error);
    const auto failure = hyleon::metadata::DescribeWriteFailure(written, expectation);
    if (failure.has_value()) {
      reason = failure->message;
    }
  } catch (std::exception& failure) {
    HyleonRethrowIfFatal(failure, hyleon::pgwire::FailureGranularity::Row);
    reason = failure.what();
  }
  if (!reason.empty()) {
    hyleon::pgwire::LogServerDiagnostic("the reason ", name,
                                        " was not loaded could not be recorded: ", reason);
  }
}

void RecordRestoreError(const std::string& name, const std::string& error,
                        hyleon::metadata::MetadataStore& store) {
  RecordRestoreErrorInto(name, error, store);
}

unique_ptr<FunctionData> ListFunctionsBind([[maybe_unused]] ClientContext& context,
                                           [[maybe_unused]] TableFunctionBindInput& input,
                                           vector<LogicalType>& return_types,
                                           vector<Identifier>& names) {
  return_types.assign(8, LogicalType::VARCHAR);
  names = {"name",           "arguments", "returns",    "library",
           "content_digest", "state",     "created_at", "restore_error"};
  return make_uniq<ListFunctionsBindData>();
}

unique_ptr<GlobalTableFunctionState> ListFunctionsInit(
    [[maybe_unused]] ClientContext& context, [[maybe_unused]] TableFunctionInitInput& input) {
  return make_uniq<ListFunctionsState>();
}

void ListFunctionsExec(ClientContext& context, TableFunctionInput& input, DataChunk& output) {
  auto& state = input.global_state->Cast<ListFunctionsState>();
  if (state.finished) {
    output.CheckCardinality(0);
    return;
  }
  state.finished = true;
  auto& store = GetMetadataStore(context);
  idx_t row = 0;
  for (auto& function : store.ListFunctions()) {
    output.data[0].Append(Value(function.name));
    output.data[1].Append(Value(function.argument_types));
    output.data[2].Append(Value(function.return_type));
    output.data[3].Append(Value(function.library));
    output.data[4].Append(Value(function.content_digest));
    output.data[5].Append(Value(StateOf(function)));
    output.data[6].Append(Value(function.created_at));
    output.data[7].Append(Value(function.restore_error));
    row++;
  }
  output.CheckCardinality(row);
}

struct RestoreBindData : public TableFunctionData {};

unique_ptr<FunctionData> RestoreBind([[maybe_unused]] ClientContext& context,
                                     [[maybe_unused]] TableFunctionBindInput& input,
                                     vector<LogicalType>& return_types, vector<Identifier>& names) {
  return_types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT,
                  LogicalType::BIGINT};
  names = {"restored", "disabled", "changed", "skipped"};
  return make_uniq<RestoreBindData>();
}

void RestoreExec(ClientContext& context, TableFunctionInput& input, DataChunk& output) {
  auto& state = input.global_state->Cast<RunOnceState>();
  if (state.done) {
    output.CheckCardinality(0);
    return;
  }
  state.done = true;
  const auto result = RestoreRegisteredFunctions(DatabaseInstance::GetDatabase(context));
  output.data[0].Append(Value::BIGINT(static_cast<int64_t>(result.restored)));
  output.data[1].Append(Value::BIGINT(static_cast<int64_t>(result.disabled)));
  output.data[2].Append(Value::BIGINT(static_cast<int64_t>(result.changed)));
  output.data[3].Append(Value::BIGINT(static_cast<int64_t>(result.skipped)));
  output.CheckCardinality(1);
}

TableFunction HyleonRestoreFunctionsTableFunction() {
  vector<LogicalType> const arguments;
  return {Identifier("__hyleon_restore_functions"), arguments, RestoreExec, RestoreBind,
          RunOnceInit};
}

TableFunction HyleonFunctionsTableFunction() {
  vector<LogicalType> const arguments;
  return {Identifier("hyleon_functions"), arguments, ListFunctionsExec, ListFunctionsBind,
          ListFunctionsInit};
}

ParserExtensionPlanResult HyleonFunctionPlan([[maybe_unused]] ParserExtensionInfo* info,
                                             [[maybe_unused]] ClientContext& context,
                                             unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<HyleonFunctionParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("HyleonFunctionPlan received unexpected parse data");
  }
  ParserExtensionPlanResult result;
  if (parse_data->drop) {
    result.function = HyleonDropFunctionTableFunction();
    result.parameters = {Value(parse_data->name), Value::BOOLEAN(parse_data->if_exists)};
    return result;
  }
  if (!parse_data->catalog.empty() || !parse_data->schema.empty()) {
    throw BinderException(
        "a function is declared for the whole instance, so it has no catalog or schema: name it as "
        "%s",
        parse_data->name);
  }
  if (parse_data->symbol != parse_data->name) {
    throw BinderException(
        "the function has to be named the way the library registers it: %s registers %s, so "
        "declare "
        "%s",
        parse_data->library, parse_data->symbol, parse_data->symbol);
  }
  result.function = HyleonCreateFunctionTableFunction();
  result.parameters = {Value(parse_data->name),
                       Value(parse_data->argument_types),
                       Value(parse_data->return_type),
                       Value(parse_data->library),
                       Value(parse_data->symbol),
                       Value::BOOLEAN(parse_data->or_replace),
                       Value::BOOLEAN(parse_data->if_not_exists)};
  return result;
}

}

unique_ptr<ParserExtensionParseData> HyleonFunctionParseData::Copy() const {
  auto copy = make_uniq<HyleonFunctionParseData>();
  copy->drop = drop;
  copy->or_replace = or_replace;
  copy->if_not_exists = if_not_exists;
  copy->if_exists = if_exists;
  copy->catalog = catalog;
  copy->schema = schema;
  copy->name = name;
  copy->argument_types = argument_types;
  copy->return_type = return_type;
  copy->library = library;
  copy->symbol = symbol;
  return copy;
}

std::string HyleonFunctionParseData::ToString() const {
  return (drop ? "DROP FUNCTION " : "CREATE FUNCTION ") + name;
}

ParserExtension HyleonFunctionParserExtension() {
  return physical_ai::StatementParserExtension(HyleonFunctionPlan);
}

void InitializeHyleonFunctionPlan() {
  physical_ai::InstallStatementParserExtension(
      physical_ai::StatementParserExtension(HyleonFunctionPlan), HyleonFunctionPlan);
}

void RegisterHyleonFunctionStatements(ExtensionLoader& loader) {
  InitializeHyleonFunctionPlan();
  loader.RegisterFunction(HyleonCreateFunctionTableFunction());
  loader.RegisterFunction(HyleonDropFunctionTableFunction());
  loader.RegisterFunction(HyleonFunctionsTableFunction());
  loader.RegisterFunction(HyleonRestoreFunctionsTableFunction());
}

void RegisterHyleonFunctionOptions(DatabaseInstance& db) {
  auto& config = DBConfig::GetConfig(db);
  physical_ai::RegisterSessionOptions(config, function_library::HYLEON_FUNCTION_OPTIONS());
}

bool ReplayFunction(ClientContext& context, hyleon::metadata::FunctionInfo& function,
                    hyleon::metadata::MetadataStore& store) {
  const auto path = function_library::ResolveLibraryPath(context, function.library);
  const auto content_digest = function_library::DigestOfFile(context, path);
  const bool changed = content_digest != function.content_digest;
  Declaration declaration;
  declaration.name = function.name;
  declaration.argument_types = function.argument_types;
  declaration.return_type = function.return_type;
  declaration.library = function.library;
  const auto registered = LoadDeclared(context, declaration, path, content_digest);
  ShadowUndeclaredFunctions(context, registered);
  if (changed) {
    function.content_digest = content_digest;
    const hyleon::metadata::WriteExpectation expectation{hyleon::metadata::WriteOp::kUpdate,
                                                         "function", function.name};
    const auto written = store.UpsertFunction(function);
    if (!hyleon::metadata::ChangedOrUnchanged(written)) {
      hyleon::metadata::RequireChanged(written, expectation);
    }
  }
  return changed;
}

RestoreResult RestoreRegisteredFunctions(DatabaseInstance& db) {
  Connection const connection(db);
  RestoreResult result;
  auto& context = *connection.context;
  auto& store = GetMetadataStore(context);
  for (auto& function : store.ListFunctions()) {
    if (function.disabled) {
      result.disabled++;
      try {
        connection.context->RunFunctionInTransaction([&]() { ShadowFunction(context, function); });
      } catch (std::exception& error) {
        if (dynamic_cast<const IOException*>(&error) == nullptr) {
          HyleonRethrowIfFatal(error, hyleon::pgwire::FailureGranularity::Row);
        }
        result.skipped++;
        hyleon::pgwire::LogServerDiagnostic("shadow of ", function.name,
                                            " was not restored: ", error.what());
        RecordRestoreError(function.name, ReasonOf(error), store);
      }
      continue;
    }
    try {
      bool changed = false;
      connection.context->RunFunctionInTransaction(
          [&]() { changed = ReplayFunction(context, function, store); });
      result.restored++;
      if (changed) {
        result.changed++;
      }
      if (!function.restore_error.empty()) {
        RecordRestoreError(function.name, "", store);
      }
    } catch (std::exception& error) {
      if (dynamic_cast<const IOException*>(&error) == nullptr) {
        HyleonRethrowIfFatal(error, hyleon::pgwire::FailureGranularity::Row);
      }
      result.skipped++;
      hyleon::pgwire::LogServerDiagnostic("function ", function.name,
                                          " was not restored: ", error.what());
      RecordRestoreError(function.name, ReasonOf(error), store);
    }
  }
  return result;
}

}
