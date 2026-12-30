#include "duckdb.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/planner/bind_context.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder/where_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include "duckdb/hyleon/auth/access_control.hpp"
#include "duckdb/hyleon/extension/parser_extension_plan.hpp"
#include "duckdb/hyleon/extension/positional_arguments.hpp"
#include "duckdb/hyleon/storage/lance/catalog/registry.hpp"
#include "duckdb/hyleon/storage/lance/catalog/table_entry.hpp"
#include "duckdb/hyleon/storage/lance/dataset/dataset_cache.hpp"
#include "duckdb/hyleon/storage/lance/ffi/exception_runner.hpp"
#include "duckdb/hyleon/storage/lance/ffi/lance_ffi.hpp"
#include "duckdb/hyleon/storage/lance/index/index_incremental.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/maintenance/maintenance_op.hpp"
#include "duckdb/hyleon/storage/lance/maintenance/maintenance_table_functions.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/lance_metadata_store.hpp"
#include "duckdb/hyleon/storage/lance/sql/resolver.hpp"
#include "hyleon/common/detail/statement_grammar.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/bool_text.hpp"

#include <cstdint>
#include <string>
#include <utility>

namespace duckdb::hyleon::storage::lance::catalog {}
using namespace duckdb::hyleon::storage::lance::catalog;
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
namespace duckdb::hyleon::storage::lance::ffi {}
using namespace duckdb::hyleon::storage::lance::ffi;
namespace duckdb::hyleon::storage::lance::index {}
using namespace duckdb::hyleon::storage::lance::index;
namespace duckdb::hyleon::storage::lance::maintenance {}
using namespace duckdb::hyleon::storage::lance::maintenance;
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::auth {}
using namespace duckdb::hyleon::auth;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::json;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::maintenance {

enum class LanceMaintenanceStmtKind : uint8_t {
  OPTIMIZE = 1,
  VACUUM = 2,
};

struct LanceMaintenanceParseData final : public ParserExtensionParseData {
  explicit LanceMaintenanceParseData(LanceMaintenanceStmtKind kind_p) : kind(kind_p) {}

  LanceMaintenanceStmtKind kind;
  bool all_tables = false;
  bool target_is_path = false;
  string dataset_uri;
  string target_sql;
  string options_json;
  string index_name;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override {
    auto out = make_uniq<LanceMaintenanceParseData>(kind);
    out->all_tables = all_tables;
    out->target_is_path = target_is_path;
    out->dataset_uri = dataset_uri;
    out->target_sql = target_sql;
    out->options_json = options_json;
    out->index_name = index_name;
    return out;
  }

  [[nodiscard]] string ToString() const override {
    switch (kind) {
      case LanceMaintenanceStmtKind::OPTIMIZE:
        if (all_tables) {
          return "OPTIMIZE";
        }
        return "OPTIMIZE " + target_sql;
      case LanceMaintenanceStmtKind::VACUUM:
        if (all_tables) {
          return "VACUUM";
        }
        return "VACUUM " + target_sql;
      default:
        return "LANCE MAINTENANCE";
    }
  }
};

ParserExtensionPlanResult LanceMaintenancePlan([[maybe_unused]] ParserExtensionInfo* info,
                                               ClientContext& context,
                                               unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<LanceMaintenanceParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("LanceMaintenancePlan received unexpected parse data");
  }
  string target;
  if (!parse_data->all_tables) {
    if (parse_data->target_is_path) {
      target = parse_data->dataset_uri;
    } else {
      const auto qname =
          LanceQualifyTableName(context, QualifiedName::Parse(parse_data->target_sql));
      target = LanceQualifiedNameText(qname);
    }
  }

  const Value target_parameter =
      parse_data->all_tables ? Value(LogicalType::VARCHAR) : Value(target);

  ParserExtensionPlanResult result;
  switch (parse_data->kind) {
    case LanceMaintenanceStmtKind::OPTIMIZE:
      result.function = LanceInternalCompactTableFunction();
      result.parameters = {target_parameter, Value(parse_data->options_json)};
      result.return_type = StatementReturnType::QUERY_RESULT;
      break;
    case LanceMaintenanceStmtKind::VACUUM:
      result.function = LanceInternalCleanupTableFunction();
      result.parameters = {target_parameter, Value(parse_data->options_json)};
      result.return_type = StatementReturnType::QUERY_RESULT;
      break;
    default:
      throw InternalException("unknown maintenance statement kind");
  }
  return result;
}

namespace {

ParserExtension LanceMaintenanceParserExtension() {
  return duckdb::hyleon::extension::StatementParserExtension(LanceMaintenancePlan);
}

}
void InitializeLanceMaintenancePlan() {
  duckdb::hyleon::extension::InstallStatementParserExtension(
      duckdb::hyleon::extension::StatementParserExtension(LanceMaintenancePlan),
      LanceMaintenancePlan);
}

namespace {

ParseResult& HyleonMaintenanceAlternative(ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  return list.Child<ChoiceParseResult>(0).GetResult();
}

string HyleonMaintenanceOptionValueJson(const string& key, const ParsedExpression& value) {
  if (value.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
    const auto& column = value.Cast<ColumnRefExpression>();
    if (column.IsQualified()) {
      throw ParserException("WITH option \"%s\" must be a constant value", key);
    }
    return ::hyleon::common::json::JsonQuote(column.GetColumnName().GetIdentifierName());
  }
  if (value.GetExpressionClass() != ExpressionClass::CONSTANT) {
    throw ParserException("WITH option \"%s\" must be a constant value", key);
  }
  const auto literal = value.Cast<ConstantExpression>().GetLiteral().ToValue();
  if (literal.IsNull()) {
    throw ParserException("WITH option \"%s\" requires a value", key);
  }
  if (literal.type().id() == LogicalTypeId::BOOLEAN) {
    return std::string(::hyleon::common::text::BoolText(literal.GetValue<bool>()));
  }
  if (literal.type().IsNumeric()) {
    return literal.ToString();
  }
  if (literal.type().id() != LogicalTypeId::VARCHAR) {
    throw ParserException("WITH option \"%s\" is not a supported value", key);
  }
  return ::hyleon::common::json::JsonQuote(literal.GetValue<string>());
}

string HyleonMaintenanceOptionsJson(
    const case_insensitive_map_t<unique_ptr<ParsedExpression>>& options,
    const string& extra_key = string(), const string& extra_value_json = string()) {
  string json = "{";
  bool first = true;
  for (const auto& option : options) {
    if (::hyleon::common::text::EqualFold(option.first, "fragment_filter")) {
      throw ParserException("WITH option \"fragment_filter\" is reserved");
    }
    if (!extra_key.empty() && ::hyleon::common::text::EqualFold(option.first, extra_key)) {
      throw ParserException("%s conflicts with WITH option \"%s\"", extra_key, option.first);
    }
    ::hyleon::common::json::JsonAppendObjectField(
        json, first, option.first, HyleonMaintenanceOptionValueJson(option.first, *option.second));
  }
  if (!extra_key.empty()) {
    ::hyleon::common::json::JsonAppendObjectField(json, first, extra_key, extra_value_json);
  }
  if (first) {
    return {};
  }
  json.push_back('}');
  return json;
}

arena_ptr<TransformResultValue> FinalizeHyleonMaintenanceTarget(PEGTransformer& transformer,
                                                                ParseResult& parse_result) {
  auto& choice = HyleonMaintenanceAlternative(parse_result);
  if (choice.Name() == "StringLiteral") {
    auto path = transformer.Transform<string>(choice);
    return transformer.MakeResult<pair<string, bool>>(std::make_pair(std::move(path), true));
  }
  auto table = transformer.Transform<unique_ptr<BaseTableRef>>(choice);
  return transformer.MakeResult<pair<string, bool>>(
      std::make_pair(table->GetQualifiedName().ToString(), false));
}

pair<string, bool> ParseHyleonFragmentsClause(PEGTransformer& transformer,
                                              ParseResult& parse_result) {
  auto& choice = HyleonMaintenanceAlternative(parse_result);
  auto& list = choice.Cast<ListParseResult>();
  if (choice.Name() == "HyleonFragmentListClause") {
    auto& items = list.Child<OptionalParseResult>(2);
    string json = "[";
    bool first = true;
    if (items.HasResult()) {
      for (auto& item : PEGTransformerFactory::ExtractParseResultsFromList(items.GetResult())) {
        auto literal = transformer.Transform<unique_ptr<ParsedExpression>>(item.get());
        int64_t fragment_id = 0;
        if (!literal->Cast<ConstantExpression>().GetLiteral().TryGetInt64(fragment_id)) {
          throw ParserException("FRAGMENTS list entries must be integer literals");
        }
        json += ::hyleon::common::json::JsonArrayElementPrefix(first, false);
        json += std::to_string(fragment_id);
      }
    }
    return {json + "]", true};
  }
  auto expression = transformer.Transform<unique_ptr<ParsedExpression>>(list.GetChild(2));
  return {::hyleon::common::json::JsonQuote(expression->ToString()), false};
}

void SetHyleonMaintenanceTarget(LanceMaintenanceParseData& data, const pair<string, bool>& target) {
  data.target_is_path = target.second;
  if (target.second) {
    data.dataset_uri = target.first;
  } else {
    data.target_sql = target.first;
  }
}

arena_ptr<TransformResultValue> FinalizeHyleonOptimize(PEGTransformer& transformer,
                                                       ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto& body = list.Child<OptionalParseResult>(1);
  if (!body.HasResult()) {
    auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::OPTIMIZE);
    data->all_tables = true;
    return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                          std::move(data));
  }
  auto& alternative = HyleonMaintenanceAlternative(body.GetResult());
  const auto& name = alternative.Name();
  if (name == "HyleonOptimizeIndexRemoved") {
    throw ParserException(
        "OPTIMIZE INDEX was removed: use CREATE INDEX <index> WITH (mode = "
        "'append'|'merge'|'retrain'|'consolidate')");
  }
  if (name == "HyleonOptimizeWithOnly") {
    throw ParserException("OPTIMIZE takes WITH (...) only with a target");
  }
  if (name == "HyleonOptimizeTableOnly") {
    throw ParserException("expected dataset path or table identifier");
  }
  auto& fields = alternative.Cast<ListParseResult>();
  if (name == "HyleonOptimizeFragmentedTargetClause") {
    auto target = transformer.Transform<pair<string, bool>>(fields, 1);
    auto clause = ParseHyleonFragmentsClause(transformer, fields.GetChild(2));
    case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
    transformer.TransformOptional(fields, 3, options);
    auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::OPTIMIZE);
    SetHyleonMaintenanceTarget(*data, target);
    data->options_json = HyleonMaintenanceOptionsJson(
        options, clause.second ? "fragments" : "fragment_filter", clause.first);
    return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                          std::move(data));
  }
  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(fields, 2, options);
  auto target = transformer.Transform<pair<string, bool>>(fields, 1);
  auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::OPTIMIZE);
  SetHyleonMaintenanceTarget(*data, target);
  data->options_json = HyleonMaintenanceOptionsJson(options);
  return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                        std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonVacuum(PEGTransformer& transformer,
                                                     ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto& body = list.Child<OptionalParseResult>(1);
  if (!body.HasResult()) {
    auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::VACUUM);
    data->all_tables = true;
    return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                          std::move(data));
  }
  auto& alternative = HyleonMaintenanceAlternative(body.GetResult());
  const auto& name = alternative.Name();
  if (name == "HyleonVacuumFull") {
    throw ParserException("VACUUM FULL is gone: run OPTIMIZE <target>");
  }
  if (name == "HyleonVacuumWithOnly") {
    throw ParserException("VACUUM takes WITH (...) only with a target");
  }
  if (name == "HyleonVacuumParens" || name == "HyleonVacuumUnsupported" ||
      name == "HyleonVacuumTableOnly") {
    throw ParserException("expected dataset path or table identifier");
  }
  auto& fields = alternative.Cast<ListParseResult>();
  auto target = transformer.Transform<pair<string, bool>>(fields, 1);
  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(fields, 2, options);
  auto data = make_uniq<LanceMaintenanceParseData>(LanceMaintenanceStmtKind::VACUUM);
  SetHyleonMaintenanceTarget(*data, target);
  data->options_json = HyleonMaintenanceOptionsJson(options);
  return HyleonExtensionStatementResult(transformer, LanceMaintenanceParserExtension(),
                                        std::move(data));
}

}
vector<GrammarChange> HyleonMaintenanceGrammarChanges() {
  vector<GrammarChange> changes;
  changes.push_back(
      GrammarChange::AddRule("HyleonMaintenanceTarget <- StringLiteral / BaseTableName",
                             StartHyleonRule<FinalizeHyleonMaintenanceTarget>));
  changes.push_back(GrammarChange::AddRule("HyleonOptimizeIndexRemoved <- 'INDEX' + WithList?"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonFragmentListClause <- 'FRAGMENTS' '[' List(NumberLiteral)? ']'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonFragmentWhereClause <- 'FRAGMENTS' 'WHERE' Expression"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeFragmentsClause <- HyleonFragmentListClause / "
                             "HyleonFragmentWhereClause"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeFragmentedTargetClause <- 'TABLE'? "
                             "HyleonMaintenanceTarget "
                             "HyleonOptimizeFragmentsClause WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeTargetClause <- 'TABLE'? "
                             "HyleonMaintenanceTarget WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeWithOnly <- 'WITH' Parens(List(RelOption))"));
  changes.push_back(GrammarChange::AddRule("HyleonOptimizeTableOnly <- 'TABLE'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeBody <- HyleonOptimizeIndexRemoved / "
                             "HyleonOptimizeFragmentedTargetClause / "
                             "HyleonOptimizeTargetClause / HyleonOptimizeWithOnly / "
                             "HyleonOptimizeTableOnly"));
  changes.push_back(
      GrammarChange::AddRule("HyleonOptimizeStatement <- 'OPTIMIZE' HyleonOptimizeBody?",
                             StartHyleonRule<FinalizeHyleonOptimize>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonOptimizeStatement"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumFull <- 'FULL' HyleonMaintenanceTarget? WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumParens <- Parens(List(RelOption)) WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumEngineOption <- 'VERBOSE' / 'FREEZE' / 'ANALYZE'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumUnsupported <- HyleonVacuumEngineOption+ "
                             "HyleonMaintenanceTarget? WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumTargetClause <- 'TABLE'? "
                             "HyleonMaintenanceTarget WithList?"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumWithOnly <- 'WITH' Parens(List(RelOption))"));
  changes.push_back(GrammarChange::AddRule("HyleonVacuumTableOnly <- 'TABLE'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonVacuumBody <- HyleonVacuumFull / "
                             "HyleonVacuumParens / HyleonVacuumUnsupported / "
                             "HyleonVacuumTargetClause / HyleonVacuumWithOnly "
                             "/ HyleonVacuumTableOnly"));
  changes.push_back(GrammarChange::AddRule("HyleonVacuumStatement <- 'VACUUM' HyleonVacuumBody?",
                                           StartHyleonRule<FinalizeHyleonVacuum>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonVacuumStatement"));
  return changes;
}

}

namespace hyleon::common::detail {

vector<GrammarChange> HyleonMaintenanceGrammarChanges() {
  return ::duckdb::hyleon::storage::lance::maintenance::HyleonMaintenanceGrammarChanges();
}

}
