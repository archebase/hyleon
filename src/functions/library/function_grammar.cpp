#include "duckdb/hyleon/functions/library/function_grammar.hpp"

#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/hyleon/functions/library/function_statements.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "hyleon/common/detail/statement_grammar.hpp"
#include "hyleon/common/text/ascii_case.hpp"
using namespace ::hyleon::common::detail;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::functions::library {

namespace {

void AssignFunctionName(const QualifiedName& qualified_name, HyleonFunctionParseData& parse_data) {
  parse_data.catalog = qualified_name.Catalog().GetIdentifierName();
  parse_data.schema = qualified_name.Schema().GetIdentifierName();
  parse_data.name = qualified_name.Name().GetIdentifierName();
}

arena_ptr<TransformResultValue> FinalizeNamedFunctionParameter(PEGTransformer& transformer,
                                                               ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto type = transformer.Transform<LogicalType>(list, 1);
  return transformer.MakeResult<std::string>(type.ToString());
}

arena_ptr<TransformResultValue> FinalizeMultiWordFunctionParameter(PEGTransformer& transformer,
                                                                   ParseResult& parse_result) {
  auto& choice = parse_result.Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
  auto& words = choice.Cast<ListParseResult>();
  const auto& keyword = words.GetChild(0).Cast<KeywordParseResult>().keyword;
  LogicalType type;
  if (::hyleon::common::text::EqualFold(keyword, "TIME")) {
    type = LogicalType::TIME;
  } else if (::hyleon::common::text::EqualFold(keyword, "TIMESTAMP")) {
    type = LogicalType::TIMESTAMP;
  } else if (::hyleon::common::text::EqualFold(keyword, "BIT")) {
    type = LogicalType::BIT;
  } else if (::hyleon::common::text::EqualFold(keyword, "INTERVAL")) {
    type = LogicalType::INTERVAL;
  } else {
    type = LogicalType::VARCHAR;
  }
  return transformer.MakeResult<std::string>(type.ToString());
}

arena_ptr<TransformResultValue> FinalizeFunctionParameter(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto& choice = parse_result.Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
  if (!::hyleon::common::text::EqualFold(choice.Name(), "Type")) {
    return transformer.MakeResult<std::string>(transformer.Transform<std::string>(choice));
  }
  auto type = transformer.Transform<LogicalType>(choice);
  return transformer.MakeResult<std::string>(type.ToString());
}

arena_ptr<TransformResultValue> FinalizeFunctionParameters(PEGTransformer& transformer,
                                                           ParseResult& parse_result) {
  auto& inner = parse_result.Cast<ListParseResult>().GetChild(0);
  vector<string> types;
  for (auto& child : PEGTransformerFactory::ExtractParseResultsFromList(inner)) {
    types.push_back(transformer.Transform<std::string>(child.get()));
  }
  return transformer.MakeResult<vector<string>>(std::move(types));
}

arena_ptr<TransformResultValue> FinalizeTableFunctionReturn(PEGTransformer& transformer,
                                                            ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto& inner = PEGTransformerFactory::ExtractResultFromParens(list.GetChild(1));
  auto& optional = inner.Cast<OptionalParseResult>();
  vector<string> types;
  if (optional.HasResult()) {
    types = transformer.Transform<vector<string>>(optional.GetResult());
  }
  std::string text = "TABLE(";
  for (idx_t index = 0; index < types.size(); index++) {
    if (index > 0) {
      text += ",";
    }
    text += types[index];
  }
  text += ")";
  return transformer.MakeResult<std::string>(std::move(text));
}

arena_ptr<TransformResultValue> FinalizeFunctionReturn(PEGTransformer& transformer,
                                                       ParseResult& parse_result) {
  auto& choice = parse_result.Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
  if (::hyleon::common::text::EqualFold(choice.Name(), "HyleonTableFunctionReturn")) {
    return transformer.MakeResult<std::string>(transformer.Transform<std::string>(choice));
  }
  auto type = transformer.Transform<LogicalType>(choice);
  return transformer.MakeResult<std::string>(type.ToString());
}

arena_ptr<TransformResultValue> FinalizeCreateFunction(PEGTransformer& transformer,
                                                       ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto parse_data = make_uniq<HyleonFunctionParseData>();
  transformer.TransformOptional<bool>(list, 1, parse_data->or_replace);
  transformer.TransformOptional<bool>(list, 3, parse_data->if_not_exists);
  AssignFunctionName(transformer.Transform<QualifiedName>(list, 4), *parse_data);

  auto& arguments_inner = PEGTransformerFactory::ExtractResultFromParens(list.GetChild(5));
  auto& arguments = arguments_inner.Cast<OptionalParseResult>();
  vector<string> argument_types;
  if (arguments.HasResult()) {
    argument_types = transformer.Transform<vector<string>>(arguments.GetResult());
  }
  for (idx_t index = 0; index < argument_types.size(); index++) {
    if (index > 0) {
      parse_data->argument_types += ",";
    }
    parse_data->argument_types += argument_types[index];
  }

  parse_data->return_type = transformer.Transform<std::string>(list, 7);
  parse_data->library = transformer.Transform<std::string>(list, 9);
  auto& symbol = list.Child<OptionalParseResult>(10);
  if (symbol.HasResult()) {
    auto& symbol_list = symbol.GetResult().Cast<ListParseResult>();
    parse_data->symbol = transformer.Transform<std::string>(symbol_list, 1);
  }
  if (parse_data->symbol.empty()) {
    parse_data->symbol = parse_data->name;
  }

  const auto language = transformer.Transform<std::string>(list, 12);
  if (!::hyleon::common::text::EqualFold(language, "C")) {
    throw ParserException("only LANGUAGE C is supported, found '%s'", language);
  }
  return HyleonExtensionStatementResult(transformer, HyleonFunctionParserExtension(),
                                        std::move(parse_data));
}

arena_ptr<TransformResultValue> FinalizeDropFunction(PEGTransformer& transformer,
                                                     ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto parse_data = make_uniq<HyleonFunctionParseData>();
  parse_data->drop = true;
  transformer.TransformOptional<bool>(list, 2, parse_data->if_exists);
  AssignFunctionName(transformer.Transform<QualifiedName>(list, 3), *parse_data);
  return HyleonExtensionStatementResult(transformer, HyleonFunctionParserExtension(),
                                        std::move(parse_data));
}

}

std::vector<GrammarChange> HyleonFunctionGrammarChanges() {
  std::vector<GrammarChange> changes;
  changes.push_back(GrammarChange::AddRule("HyleonNamedFunctionParameter <- ColId Type",
                                           StartHyleonRule<FinalizeNamedFunctionParameter>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonMultiWordFunctionParameter <- 'CHARACTER' 'VARYING' TypeModifiers? ArrayBounds* "
      "/ 'CHAR' 'VARYING' TypeModifiers? ArrayBounds* "
      "/ 'NCHAR' 'VARYING' TypeModifiers? ArrayBounds* "
      "/ 'BIT' 'VARYING' Parens(List(Expression))? ArrayBounds* "
      "/ 'TIME' TypeModifiers? 'WITHOUT' 'TIME' 'ZONE' ArrayBounds* "
      "/ 'TIMESTAMP' TypeModifiers? 'WITHOUT' 'TIME' 'ZONE' ArrayBounds* "
      "/ 'INTERVAL' Interval ArrayBounds*",
      StartHyleonRule<FinalizeMultiWordFunctionParameter>));
  changes.push_back(
      GrammarChange::AddRule("HyleonFunctionParameter <- HyleonMultiWordFunctionParameter / "
                             "HyleonNamedFunctionParameter / Type",
                             StartHyleonRule<FinalizeFunctionParameter>));
  changes.push_back(
      GrammarChange::AddRule("HyleonFunctionParameters <- List(HyleonFunctionParameter)",
                             StartHyleonRule<FinalizeFunctionParameters>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonTableFunctionReturn <- 'TABLE' Parens(HyleonFunctionParameters?)",
      StartHyleonRule<FinalizeTableFunctionReturn>));
  changes.push_back(
      GrammarChange::AddRule("HyleonFunctionReturn <- HyleonTableFunctionReturn / Type",
                             StartHyleonRule<FinalizeFunctionReturn>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateFunction <- 'CREATE' OrReplace? 'FUNCTION' IfNotExists? QualifiedName "
      "Parens(HyleonFunctionParameters?) 'RETURNS' HyleonFunctionReturn 'AS' StringLiteral "
      "(',' StringLiteral)? 'LANGUAGE' ColId",
      StartHyleonRule<FinalizeCreateFunction>, true));
  changes.push_back(
      GrammarChange::AddRule("HyleonDropFunction <- 'DROP' 'FUNCTION' IfExists? QualifiedName",
                             StartHyleonRule<FinalizeDropFunction>, true));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonDropFunction"));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonCreateFunction"));
  return changes;
}

}
