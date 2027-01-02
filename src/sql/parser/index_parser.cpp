#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/index/index_type.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/peg/ast/generic_copy_option.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"

#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/sql/parser/parser_extension_plan.hpp"
#include "hyleon/sql/parser/statement_grammar.hpp"
#include "hyleon/storage/cache/dataset_cache.hpp"
#include "hyleon/storage/catalog/registry.hpp"
#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/arrow_compat.hpp"
#include "hyleon/storage/index/index_ddl.hpp"
#include "hyleon/storage/index/index_incremental.hpp"
#include "hyleon/storage/index/index_serverless.hpp"
#include "hyleon/storage/dag/observation_functions.hpp"
#include "hyleon/storage/index/index_list.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/sql/lance_metadata_store.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

using namespace ::duckdb;
using namespace hyleon::sql;
using namespace hyleon::storage;
using namespace ::hyleon::common;

namespace hyleon::storage {

namespace {

vector<string> StripMatchingColumnQualifier(const vector<string>& column_names,
                                            const vector<string>& table_qualifier) {
  if (column_names.size() <= 1 || table_qualifier.empty()) {
    return column_names;
  }

  auto max_prefix = std::min<idx_t>(column_names.size() - 1, table_qualifier.size());
  for (idx_t prefix_len = max_prefix; prefix_len > 0; prefix_len--) {
    auto qualifier_offset = table_qualifier.size() - prefix_len;
    bool matches = true;
    for (idx_t i = 0; i < prefix_len; i++) {
      if (!::hyleon::common::EqualFold(column_names[i], table_qualifier[qualifier_offset + i])) {
        matches = false;
        break;
      }
    }
    if (matches) {
      using column_diff_t = vector<string>::difference_type;

      auto prefix_len_diff = NumericCast<column_diff_t>(prefix_len);
      return {column_names.begin() + prefix_len_diff, column_names.end()};
    }
  }

  return column_names;
}

bool TryParseLanceFieldPathSegments(const string& path, vector<string>& out_segments) {
  out_segments.clear();
  auto s = ::hyleon::common::TrimSpaceCopy(path);
  if (s.empty()) {
    return false;
  }

  idx_t i = 0;
  while (i < s.size()) {
    string segment;
    if (s[i] == '`') {
      i++;
      bool closed = false;
      while (i < s.size()) {
        auto c = s[i];
        if (c != '`') {
          segment.push_back(c);
          i++;
          continue;
        }
        if (i + 1 < s.size() && s[i + 1] == '`') {
          segment.push_back('`');
          i += 2;
          continue;
        }
        i++;
        closed = true;
        break;
      }
      if (!closed) {
        return false;
      }
    } else {
      auto start = i;
      while (i < s.size() && s[i] != '.') {
        if (s[i] == '`') {
          return false;
        }
        i++;
      }
      segment = s.substr(start, i - start);
    }

    if (segment.empty()) {
      return false;
    }
    out_segments.push_back(std::move(segment));

    if (i == s.size()) {
      return true;
    }
    if (s[i] != '.') {
      return false;
    }
    i++;
    if (i == s.size()) {
      return false;
    }
  }

  return !out_segments.empty();
}

string NormalizeTableIndexColumnPath(const string& column, const QualifiedName& table_name) {
  vector<string> segments;
  if (!TryParseLanceFieldPathSegments(column, segments)) {
    return column;
  }

  vector<string> const table_qualifier = {table_name.Catalog().GetIdentifierName(),
                                          table_name.Schema().GetIdentifierName(),
                                          table_name.Name().GetIdentifierName()};
  return FormatLanceFieldPath(StripMatchingColumnQualifier(segments, table_qualifier));
}

}

enum class LanceIndexStmtKind : uint8_t { Create = 0, DropNamed = 1 };

struct LanceIndexParseData final : public ParserExtensionParseData {
  explicit LanceIndexParseData(LanceIndexStmtKind kind_p) : kind(kind_p) {}

  LanceIndexStmtKind kind;

  string index_name;
  string target_sql;
  bool target_is_path = false;
  bool has_target = false;

  vector<string> columns;
  string index_type;
  string params_json;
  string options_json;
  string mode = "create";
  bool replace = false;
  bool unique = false;
  bool if_not_exists = false;
  bool if_exists = false;
  bool has_from_clause = false;
  bool explain = false;
  bool explain_analyze = false;
  unique_ptr<SelectStatement> fragment_query;

  [[nodiscard]] unique_ptr<ParserExtensionParseData> Copy() const override {
    auto out = make_uniq<LanceIndexParseData>(kind);
    out->index_name = index_name;
    out->target_sql = target_sql;
    out->target_is_path = target_is_path;
    out->has_target = has_target;
    out->columns = columns;
    out->index_type = index_type;
    out->params_json = params_json;
    out->options_json = options_json;
    out->mode = mode;
    out->replace = replace;
    out->unique = unique;
    out->if_not_exists = if_not_exists;
    out->if_exists = if_exists;
    out->has_from_clause = has_from_clause;
    out->explain = explain;
    out->explain_analyze = explain_analyze;
    if (fragment_query) {
      out->fragment_query = unique_ptr_cast<SQLStatement, SelectStatement>(fragment_query->Copy());
    }
    return out;
  }

  [[nodiscard]] string ToString() const override {
    string text;
    switch (kind) {
      case LanceIndexStmtKind::Create:
        text = "CREATE ";
        if (unique) {
          text += "UNIQUE ";
        }
        text += "INDEX ";
        if (if_not_exists) {
          text += "IF NOT EXISTS ";
        }
        text += index_name;
        if (has_target) {
          text += " ON " + target_sql;
          if (!index_type.empty()) {
            text += " USING " + index_type;
          }
          text += " (" + StringUtil::Join(columns, ", ") + ")";
        }
        if (!options_json.empty()) {
          text += " WITH (mode = '" + mode + "')";
        }
        if (has_from_clause) {
          text += " FROM (...)";
        }
        return text;
      case LanceIndexStmtKind::DropNamed:
        text = "DROP INDEX ";
        if (if_exists) {
          text += "IF EXISTS ";
        }
        return text + index_name;
      default:
        return "LANCE INDEX STMT";
    }
  }
};

namespace {

ParserExtensionPlanResult LanceIndexPlan([[maybe_unused]] ParserExtensionInfo* info,
                                         ClientContext& context,
                                         unique_ptr<ParserExtensionParseData> parse_data_p) {
  auto* parse_data = dynamic_cast<LanceIndexParseData*>(parse_data_p.get());
  if (parse_data == nullptr) {
    throw InternalException("LanceIndexPlan received unexpected parse data");
  }

  ParserExtensionPlanResult result;
  optional_ptr<QualifiedName> qname;
  QualifiedName parsed;
  if (!parse_data->target_is_path && !parse_data->target_sql.empty()) {
    parsed = LanceQualifyTableName(context, QualifiedName::Parse(parse_data->target_sql));
    qname = &parsed;
  }
  switch (parse_data->kind) {
    case LanceIndexStmtKind::Create: {
      if (parse_data->unique) {
        throw NotImplementedException(
            "UNIQUE is not supported: a Lance index is not a unique constraint");
      }
      if (parse_data->target_is_path) {
        throw NotImplementedException(
            "CREATE INDEX requires a table name: indexes are catalog objects; create the table "
            "first");
      }
      if (parse_data->columns.size() > 1) {
        throw NotImplementedException("Lance CREATE INDEX currently supports a single column");
      }
      if (parse_data->mode == "create" && !parse_data->has_target) {
        throw ParserException("CREATE INDEX requires ON <table>");
      }
      if (parse_data->if_not_exists && parse_data->mode != "create") {
        throw BinderException("IF NOT EXISTS is only valid with mode=create");
      }
      if (parse_data->has_from_clause && parse_data->mode != "append") {
        throw BinderException("FROM is only valid with mode=append");
      }
      string catalog;
      string schema;
      string table;
      string column;
      if (parse_data->has_target && qname) {
        catalog = qname->Catalog().GetIdentifierName();
        schema = qname->Schema().GetIdentifierName();
        table = qname->Name().GetIdentifierName();
        if (!parse_data->columns.empty()) {
          column = NormalizeTableIndexColumnPath(parse_data->columns[0], *qname);
        }
      }
      auto function = LanceIndexCreatePlanTableFunction();
      function.function_info = make_shared_ptr<LanceIndexPlanInfo>(
          std::move(parse_data->fragment_query), parse_data->explain,
          parse_data->explain_analyze);
      result.function = std::move(function);
      result.parameters = {
          Value(catalog),
          Value(schema),
          Value(table),
          Value(parse_data->index_name),
          Value(std::move(column)),
          Value(parse_data->index_type),
          Value(parse_data->params_json),
          Value(parse_data->options_json),
          Value(parse_data->mode),
          Value::BOOLEAN(parse_data->replace),
          Value::BOOLEAN(parse_data->if_not_exists),
          Value::BOOLEAN(parse_data->has_from_clause),
      };
      result.return_type = StatementReturnType::QUERY_RESULT;
      break;
    }
    case LanceIndexStmtKind::DropNamed: {
      result.function = LanceDropIndexNamedTableFunction();
      result.parameters = {Value(parse_data->index_name), Value::BOOLEAN(parse_data->if_exists)};
      result.return_type = StatementReturnType::NOTHING;
      break;
    }
    default:
      throw InternalException("unknown Lance index statement kind");
  }

  return result;
}

}

namespace {

ParserExtension LanceIndexParserExtension() {
  return hyleon::sql::StatementParserExtension(LanceIndexPlan);
}

}

void RegisterLanceIndex([[maybe_unused]] DBConfig& config, ExtensionLoader& loader) {
  hyleon::sql::InstallStatementParserExtension(
      hyleon::sql::StatementParserExtension(LanceIndexPlan), LanceIndexPlan);

  hyleon::storage::RegisterServerlessIndexOperators();

  RegisterLanceIndexListFunctions(loader);
  hyleon::storage::RegisterDagObservationFunctions(loader);
}

namespace {

string IndexColumnText(const ParsedExpression& expression) {
  if (expression.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
    return expression.ToString();
  }
  const auto& column_ref = expression.Cast<ColumnRefExpression>();
  vector<string> names;
  names.reserve(column_ref.ColumnNames().size());
  for (const auto& name : column_ref.ColumnNames()) {
    names.push_back(name.GetIdentifierName());
  }
  return FormatLanceFieldPath(names);
}

case_insensitive_map_t<Value> WithOptionsToValues(
    const case_insensitive_map_t<unique_ptr<ParsedExpression>>& options) {
  case_insensitive_map_t<Value> values;
  for (const auto& entry : options) {
    const auto& expression = *entry.second;
    if (expression.GetExpressionClass() == ExpressionClass::CONSTANT) {
      values.emplace(entry.first, expression.Cast<ConstantExpression>().GetLiteral().ToValue());
      continue;
    }
    if (expression.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
      const auto& column_ref = expression.Cast<ColumnRefExpression>();
      if (!column_ref.IsQualified()) {
        values.emplace(entry.first, Value(column_ref.GetColumnName().GetIdentifierName()));
        continue;
      }
    }
    values.emplace(entry.first, Value(expression.ToString()));
  }
  return values;
}

arena_ptr<TransformResultValue> FinalizeHyleonIndexTarget(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto& target = list.Child<ChoiceParseResult>(0).GetResult();
  if (::hyleon::common::EqualFold(target.Name(), "StringLiteral")) {
    auto path = transformer.Transform<string>(target);
    return transformer.MakeResult<pair<string, bool>>(make_pair(std::move(path), true));
  }
  auto table = transformer.Transform<unique_ptr<BaseTableRef>>(target);
  return transformer.MakeResult<pair<string, bool>>(
      make_pair(table->GetQualifiedName().ToString(), false));
}

arena_ptr<TransformResultValue> FinalizeHyleonCreateIndex(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  bool if_not_exists = false;
  transformer.TransformOptional(list, 3, if_not_exists);

  const auto index_name = transformer.Transform<QualifiedName>(list, 4).ToString();
  const auto target = transformer.Transform<pair<string, bool>>(list, 6);

  string index_type = "BTREE";
  auto& using_clause = list.Child<OptionalParseResult>(7);
  if (using_clause.HasResult()) {
    auto& using_list = using_clause.GetResult().Cast<ListParseResult>();
    index_type = NormalizeLanceIndexType(
        transformer.Transform<Identifier>(using_list, 1).GetIdentifierName());
  }

  vector<string> columns;
  auto& column_list = PEGTransformerFactory::ExtractResultFromParens(list.GetChild(8));
  for (auto& element : PEGTransformerFactory::ExtractParseResultsFromList(column_list)) {
    auto expression = transformer.Transform<unique_ptr<ParsedExpression>>(element.get());
    columns.push_back(IndexColumnText(*expression));
  }

  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(list, 9, options);
  LanceIndexStatementOptions build_options;
  LanceBuildIndexStatementOptions(WithOptionsToValues(options), index_type, build_options);

  auto data = make_uniq<LanceIndexParseData>(LanceIndexStmtKind::Create);
  data->index_name = index_name;
  data->target_sql = target.first;
  data->target_is_path = target.second;
  data->has_target = true;
  data->columns = std::move(columns);
  data->index_type = std::move(index_type);
  data->params_json = std::move(build_options.params_json);
  data->options_json = std::move(build_options.options_json);
  data->mode = std::move(build_options.mode);
  data->replace = build_options.replace;
  data->unique = list.Child<OptionalParseResult>(1).HasResult();
  data->if_not_exists = if_not_exists;
  auto& from_clause = list.Child<OptionalParseResult>(10);
  if (from_clause.HasResult()) {
    auto& from_list = from_clause.GetResult().Cast<ListParseResult>();
    auto& inner = PEGTransformerFactory::ExtractResultFromParens(from_list.GetChild(1));
    data->fragment_query = transformer.Transform<unique_ptr<SelectStatement>>(inner);
    data->has_from_clause = true;
  }
  return HyleonExtensionStatementResult(transformer, LanceIndexParserExtension(), std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonCreateIndexExisting(PEGTransformer& transformer,
                                                                  ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  bool if_not_exists = false;
  transformer.TransformOptional(list, 3, if_not_exists);
  const auto index_name = transformer.Transform<QualifiedName>(list, 4).ToString();

  case_insensitive_map_t<unique_ptr<ParsedExpression>> options;
  transformer.TransformOptional(list, 5, options);
  LanceIndexStatementOptions build_options;
  LanceBuildIndexStatementOptions(WithOptionsToValues(options), "", build_options);
  if (build_options.mode == "create") {
    throw ParserException("CREATE INDEX requires ON <table> for mode=create");
  }
  auto data = make_uniq<LanceIndexParseData>(LanceIndexStmtKind::Create);
  data->index_name = index_name;
  data->has_target = false;
  data->params_json = std::move(build_options.params_json);
  data->options_json = std::move(build_options.options_json);
  data->mode = std::move(build_options.mode);
  data->replace = build_options.replace;
  data->unique = list.Child<OptionalParseResult>(1).HasResult();
  data->if_not_exists = if_not_exists;
  auto& from_clause = list.Child<OptionalParseResult>(6);
  if (from_clause.HasResult()) {
    auto& from_list = from_clause.GetResult().Cast<ListParseResult>();
    auto& inner = PEGTransformerFactory::ExtractResultFromParens(from_list.GetChild(1));
    data->fragment_query = transformer.Transform<unique_ptr<SelectStatement>>(inner);
    data->has_from_clause = true;
  }
  return HyleonExtensionStatementResult(transformer, LanceIndexParserExtension(), std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonCreateIndexDiagnostic(
    [[maybe_unused]] PEGTransformer& transformer, ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  if (!list.Child<OptionalParseResult>(4).HasResult()) {
    throw ParserException("CREATE INDEX requires an index name");
  }
  if (!list.Child<OptionalParseResult>(6).HasResult()) {
    throw ParserException("CREATE INDEX requires ON <table>");
  }
  auto& using_clause = list.Child<OptionalParseResult>(7);
  if (using_clause.HasResult()) {
    auto& using_list = using_clause.GetResult().Cast<ListParseResult>();
    if (!using_list.Child<OptionalParseResult>(1).HasResult()) {
      throw ParserException("CREATE INDEX requires USING <type>");
    }
  }
  throw ParserException("CREATE INDEX requires a non-empty column list");
}

arena_ptr<TransformResultValue> FinalizeHyleonExplainIndex(PEGTransformer& transformer,
                                                             ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  bool analyze = list.Child<OptionalParseResult>(1).HasResult();
  auto& options = list.Child<OptionalParseResult>(2);
  if (options.HasResult()) {
    auto parsed_options =
        transformer.Transform<vector<GenericCopyOption>>(options.GetResult());
    for (const auto& option : parsed_options) {
      if (EqualFold(option.name.GetIdentifierName(), "analyze")) {
        analyze = true;
        continue;
      }
      throw NotImplementedException(
          "EXPLAIN CREATE INDEX only supports the ANALYZE option");
    }
  }
  auto inner = transformer.Transform<unique_ptr<SQLStatement>>(list.GetChild(3));
  auto* extension = dynamic_cast<ExtensionStatement*>(inner.get());
  if (extension == nullptr) {
    throw InternalException("EXPLAIN CREATE INDEX did not produce an extension statement");
  }
  auto parse_data = unique_ptr<LanceIndexParseData>(
      dynamic_cast<LanceIndexParseData*>(extension->parse_data.release()));
  if (!parse_data) {
    throw InternalException("EXPLAIN CREATE INDEX received unexpected parse data");
  }
  parse_data->explain = true;
  parse_data->explain_analyze = analyze;
  return HyleonExtensionStatementResult(transformer, LanceIndexParserExtension(),
                                        std::move(parse_data));
}


arena_ptr<TransformResultValue> FinalizeHyleonDropIndex(PEGTransformer& transformer,
                                                        ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  bool if_exists = false;
  transformer.TransformOptional(list, 2, if_exists);

  auto data = make_uniq<LanceIndexParseData>(LanceIndexStmtKind::DropNamed);
  data->index_name = transformer.Transform<QualifiedName>(list, 3).ToString();
  data->if_exists = if_exists;
  return HyleonExtensionStatementResult(transformer, LanceIndexParserExtension(), std::move(data));
}

arena_ptr<TransformResultValue> FinalizeHyleonDropIndexTarget(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw ParserException(
      "DROP INDEX names an index only: an index is a catalog object, so it takes no target");
}

arena_ptr<TransformResultValue> FinalizeHyleonDropIndexWithoutName(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw ParserException("DROP INDEX requires an index name");
}

arena_ptr<TransformResultValue> FinalizeHyleonShowIndexesPath(
    [[maybe_unused]] PEGTransformer& transformer, [[maybe_unused]] ParseResult& parse_result) {
  throw NotImplementedException(
      "SHOW INDEXES requires a table name: indexes are catalog objects, so a dataset path cannot "
      "be a target");
}

}

vector<GrammarChange> HyleonIndexGrammarChanges() {
  vector<GrammarChange> changes;
  changes.push_back(GrammarChange::AddRule("HyleonIndexTarget <- StringLiteral / BaseTableName",
                                           StartHyleonRule<FinalizeHyleonIndexTarget>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateIndexDiagnostic <- 'CREATE' 'UNIQUE'? 'INDEX' IfNotExists? QualifiedName? "
      "'ON'? HyleonIndexTarget? ('USING' Identifier?)? ('(' List(IndexElement)? ')')? WithList?",
      StartHyleonRule<FinalizeHyleonCreateIndexDiagnostic>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonCreateIndexDiagnostic"));
  changes.push_back(
      GrammarChange::AddRule("HyleonIndexFromClause <- 'FROM' Parens(SelectStatementInternal)"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateIndexExistingStatement <- 'CREATE' 'UNIQUE'? 'INDEX' IfNotExists? QualifiedName "
      "WithList? HyleonIndexFromClause?",
      StartHyleonRule<FinalizeHyleonCreateIndexExisting>));
  changes.push_back(
      GrammarChange::PrependChoice("Statement", "HyleonCreateIndexExistingStatement"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonCreateIndexStatement <- 'CREATE' 'UNIQUE'? 'INDEX' IfNotExists? QualifiedName 'ON' "
      "HyleonIndexTarget ('USING' Identifier)? Parens(List(IndexElement)) WithList? "
      "HyleonIndexFromClause?",
      StartHyleonRule<FinalizeHyleonCreateIndex>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonCreateIndexStatement"));
  changes.push_back(GrammarChange::AddRule("HyleonDropIndexWithoutName <- 'DROP' 'INDEX' IfExists?",
                                           StartHyleonRule<FinalizeHyleonDropIndexWithoutName>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonDropIndexWithoutName"));
  changes.push_back(
      GrammarChange::AddRule("HyleonDropIndexStatement <- 'DROP' 'INDEX' IfExists? QualifiedName",
                             StartHyleonRule<FinalizeHyleonDropIndex>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonDropIndexStatement"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonDropIndexTarget <- 'DROP' 'INDEX' IfExists? QualifiedName 'ON' HyleonIndexTarget?",
      StartHyleonRule<FinalizeHyleonDropIndexTarget>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonDropIndexTarget"));
  changes.push_back(
      GrammarChange::AddRule("HyleonShowIndexesPath <- 'SHOW' 'INDEXES' 'FROM' StringLiteral",
                             StartHyleonRule<FinalizeHyleonShowIndexesPath>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonShowIndexesPath"));
  changes.push_back(GrammarChange::AddRule(
      "HyleonExplainIndexStatement <- 'EXPLAIN' AnalyzeKeyword? ExplainOptionList? "
      "HyleonCreateIndexStatement",
      StartHyleonRule<FinalizeHyleonExplainIndex>));
  changes.push_back(GrammarChange::PrependChoice("Statement", "HyleonExplainIndexStatement"));
  return changes;
}

}

namespace hyleon::sql {

vector<GrammarChange> HyleonIndexGrammarChanges() {
  return ::hyleon::storage::HyleonIndexGrammarChanges();
}

}
