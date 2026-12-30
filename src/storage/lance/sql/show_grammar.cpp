#include <cstdint>
#include <utility>
#include "hyleon/common/detail/internal_names.hpp"
#include "hyleon/common/detail/statement_grammar.hpp"

#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
using namespace ::hyleon::common::detail;

namespace duckdb::hyleon::storage::lance::sql {
namespace {

using Expr = unique_ptr<ParsedExpression>;

Expr Column(const char* name, const char* table = nullptr) {
  if (table == nullptr) {
    return make_uniq<ColumnRefExpression>(Identifier(name));
  }
  return make_uniq<ColumnRefExpression>(Identifier(name), Identifier(table));
}

Expr Aliased(Expr expression, const char* alias) {
  expression->SetAlias(Identifier(alias));
  return expression;
}

Expr StringValue(const string& value) {
  return ConstantExpression::String(value);
}

Expr IntegerValue(int64_t value) {
  return ConstantExpression::Integer(value);
}

Expr NullVarchar() {
  return make_uniq<CastExpression>(LogicalType::VARCHAR, ConstantExpression::Null());
}

Expr Equal(Expr left, Expr right) {
  return make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, std::move(left),
                                         std::move(right));
}

Expr NotEqual(Expr left, Expr right) {
  return make_uniq<ComparisonExpression>(ExpressionType::COMPARE_NOTEQUAL, std::move(left),
                                         std::move(right));
}

Expr And(vector<Expr> children) {
  return make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(children));
}

Expr Not(Expr child) {
  return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT, std::move(child));
}

Expr Function(const char* name, vector<Expr> arguments) {
  return make_uniq<FunctionExpression>(Identifier(name), std::move(arguments));
}

Expr HelperFunction(const char* name, vector<Expr> arguments) {
  return make_uniq<FunctionExpression>(
      QualifiedName(Identifier(::hyleon::common::detail::kHelperCatalogName),
                    Identifier(::hyleon::common::detail::kHelperSchemaName), Identifier(name)),
      std::move(arguments));
}

Expr OperatorFunction(const char* name, vector<Expr> arguments) {
  auto expression = make_uniq<FunctionExpression>(Identifier(name), std::move(arguments));
  expression->IsOperatorMutable() = true;
  return expression;
}

Expr CurrentDatabase() {
  return Function("current_database", vector<Expr>());
}

Expr CurrentSchema() {
  return Function("current_schema", vector<Expr>());
}

Expr DefaultCatalogExpression() {
  auto expression = make_uniq<CaseExpression>();
  CaseCheck check;
  check.when_expr = Equal(CurrentSchema(), StringValue("pg_catalog"));
  check.then_expr = StringValue("system");
  expression->CaseChecksMutable().push_back(std::move(check));
  expression->ElseMutable() = CurrentDatabase();
  return expression;
}

unique_ptr<TableRef> BaseTable(const char* schema, const char* table, const char* alias) {
  auto reference = make_uniq<BaseTableRef>();
  reference->SetQualifiedName(Identifier(), Identifier(schema), Identifier(table));
  reference->alias = Identifier(alias);
  return reference;
}

unique_ptr<TableRef> TableFunction(const char* name, vector<Expr> arguments, const char* alias) {
  auto reference = make_uniq<TableFunctionRef>();
  reference->function = make_uniq<FunctionExpression>(Identifier(name), std::move(arguments));
  if (alias != nullptr) {
    reference->alias = Identifier(alias);
  }
  return reference;
}

unique_ptr<TableRef> SubqueryTable(unique_ptr<SelectStatement> subquery, const char* alias) {
  return make_uniq<SubqueryRef>(std::move(subquery), Identifier(alias));
}

unique_ptr<SelectStatement> SelectStatementOf(unique_ptr<QueryNode> node) {
  auto statement = make_uniq<SelectStatement>();
  statement->node = std::move(node);
  return statement;
}

unique_ptr<QueryNode> MakeSelect(vector<Expr> list, unique_ptr<TableRef> from,
                                 Expr where = nullptr) {
  auto node = make_uniq<SelectNode>();
  node->select_list = std::move(list);
  node->from_table = std::move(from);
  node->where_clause = std::move(where);
  return node;
}

void OrderByColumn(QueryNode& node, const char* column) {
  auto modifier = make_uniq<OrderModifier>();
  modifier->orders.emplace_back(OrderType::ORDER_DEFAULT, OrderByNullType::ORDER_DEFAULT,
                                Column(column));
  node.modifiers.push_back(std::move(modifier));
}

unique_ptr<QueryNode> UnionNode(vector<unique_ptr<QueryNode>> children, bool all) {
  auto node = make_uniq<SetOperationNode>();
  node->setop_type = SetOperationType::UNION;
  node->setop_all = all;
  node->children = std::move(children);
  return node;
}

Expr ExistsNotRegistered(const char* object_type, const char* engine_alias) {
  vector<Expr> list;
  list.push_back(IntegerValue(1));
  vector<Expr> where;
  where.push_back(Equal(Column("object_type", "registered"), StringValue(object_type)));
  where.push_back(
      Equal(Column("catalog_name", "registered"), Column("database_name", engine_alias)));
  auto subquery = make_uniq<SubqueryExpression>();
  subquery->SubqueryMutable() = SelectStatementOf(
      MakeSelect(std::move(list), BaseTable("pg_catalog", "pg_relations", "registered"),
                 And(std::move(where))));
  subquery->GetSubqueryTypeMutable() = SubqueryType::EXISTS;
  return Not(std::move(subquery));
}

unique_ptr<QueryNode> RegistryRelations(const char* object_type, vector<Expr> filters,
                                        bool include_dropped) {
  vector<Expr> list;
  list.push_back(Aliased(Column("object_name", "relations"), "name"));
  list.push_back(Aliased(Column("state", "relations"), "state"));
  list.push_back(Aliased(Column("location", "relations"), "location"));
  vector<Expr> where;
  where.push_back(Equal(Column("object_type", "relations"), StringValue(object_type)));
  if (!include_dropped) {
    where.push_back(Equal(Column("state", "relations"), StringValue("live")));
  }
  for (auto& filter : filters) {
    where.push_back(std::move(filter));
  }
  return MakeSelect(std::move(list), BaseTable("pg_catalog", "pg_relations", "relations"),
                    And(std::move(where)));
}

unique_ptr<QueryNode> EngineDatabases() {
  vector<Expr> list;
  list.push_back(Aliased(Column("database_name", "engine"), "name"));
  list.push_back(Aliased(StringValue("live"), "state"));
  list.push_back(Aliased(NullVarchar(), "location"));
  vector<Expr> where;
  where.push_back(NotEqual(Column("database_name", "engine"), StringValue("temp")));
  where.push_back(ExistsNotRegistered("database", "engine"));
  return MakeSelect(std::move(list), TableFunction("duckdb_databases", vector<Expr>(), "engine"),
                    And(std::move(where)));
}

unique_ptr<QueryNode> EngineTables(Expr catalog_expression, Expr schema_expression) {
  vector<Expr> list;
  list.push_back(Aliased(Column("name", "engine"), "name"));
  list.push_back(Aliased(StringValue("live"), "state"));
  list.push_back(Aliased(NullVarchar(), "location"));
  vector<Expr> where;
  vector<Expr> like_arguments;
  like_arguments.push_back(Column("name", "engine"));
  like_arguments.push_back(StringValue("__hyleon_%"));
  where.push_back(OperatorFunction("!~~", std::move(like_arguments)));
  where.push_back(Equal(Column("database_name", "engine"), std::move(catalog_expression)));
  where.push_back(Equal(Column("schema_name", "engine"), std::move(schema_expression)));
  where.push_back(ExistsNotRegistered("database", "engine"));
  vector<unique_ptr<QueryNode>> union_children;
  vector<Expr> tables_list;
  tables_list.push_back(Column("database_name"));
  tables_list.push_back(Column("schema_name"));
  tables_list.push_back(Aliased(Column("table_name"), "name"));
  union_children.push_back(
      MakeSelect(std::move(tables_list), TableFunction("duckdb_tables", vector<Expr>(), nullptr)));
  vector<Expr> views_list;
  views_list.push_back(Column("database_name"));
  views_list.push_back(Column("schema_name"));
  views_list.push_back(Aliased(Column("view_name"), "name"));
  union_children.push_back(
      MakeSelect(std::move(views_list), TableFunction("duckdb_views", vector<Expr>(), nullptr)));
  return MakeSelect(
      std::move(list),
      SubqueryTable(SelectStatementOf(UnionNode(std::move(union_children), false)), "engine"),
      And(std::move(where)));
}

unique_ptr<QueryNode> EngineSchemas(Expr catalog_expression) {
  vector<Expr> list;
  list.push_back(Aliased(Column("schema_name", "schemas"), "name"));
  list.push_back(Aliased(StringValue("live"), "state"));
  list.push_back(Aliased(NullVarchar(), "location"));
  vector<Expr> where;
  where.push_back(Equal(Column("database_name", "schemas"), std::move(catalog_expression)));
  where.push_back(ExistsNotRegistered("database", "schemas"));
  vector<unique_ptr<QueryNode>> union_children;
  for (const char* const function_name : {"duckdb_tables", "duckdb_views", "duckdb_sequences"}) {
    vector<Expr> branch_list;
    branch_list.push_back(Column("database_name"));
    branch_list.push_back(Column("schema_name"));
    union_children.push_back(
        MakeSelect(std::move(branch_list), TableFunction(function_name, vector<Expr>(), nullptr)));
  }
  auto node = MakeSelect(
      std::move(list),
      SubqueryTable(SelectStatementOf(UnionNode(std::move(union_children), false)), "schemas"),
      And(std::move(where)));
  node->AddDistinct();
  return node;
}

unique_ptr<SelectStatement> AssembledQuery(unique_ptr<QueryNode> registry,
                                           unique_ptr<QueryNode> engine, const char* order_column) {
  unique_ptr<QueryNode> node;
  if (engine == nullptr) {
    node = std::move(registry);
  } else {
    vector<unique_ptr<QueryNode>> children;
    children.push_back(std::move(registry));
    children.push_back(std::move(engine));
    vector<Expr> list;
    list.push_back(Column("name"));
    list.push_back(Column("state"));
    list.push_back(Column("location"));
    node =
        MakeSelect(std::move(list),
                   SubqueryTable(SelectStatementOf(UnionNode(std::move(children), true)), "shown"));
  }
  OrderByColumn(*node, order_column);
  return SelectStatementOf(std::move(node));
}

unique_ptr<SelectStatement> ShowDatabases(bool include_dropped) {
  return AssembledQuery(RegistryRelations("database", vector<Expr>(), include_dropped),
                        EngineDatabases(), "name");
}

unique_ptr<SelectStatement> ShowSchemas(const optional<string>& catalog, bool include_dropped) {
  auto catalog_expression =
      catalog.has_value() ? Expr(StringValue(*catalog)) : DefaultCatalogExpression();
  vector<Expr> registry_filters;
  registry_filters.push_back(
      Equal(Column("catalog_name", "relations"), catalog_expression->Copy()));
  return AssembledQuery(RegistryRelations("schema", std::move(registry_filters), include_dropped),
                        EngineSchemas(std::move(catalog_expression)), "name");
}

unique_ptr<SelectStatement> ShowTables(const optional<string>& catalog,
                                       const optional<string>& schema, bool include_dropped) {
  auto catalog_expression =
      catalog.has_value() ? Expr(StringValue(*catalog)) : DefaultCatalogExpression();
  auto schema_expression = schema.has_value() ? Expr(StringValue(*schema)) : CurrentSchema();
  vector<Expr> registry_filters;
  registry_filters.push_back(
      Equal(Column("catalog_name", "relations"), catalog_expression->Copy()));
  registry_filters.push_back(Equal(Column("schema_name", "relations"), schema_expression->Copy()));
  return AssembledQuery(RegistryRelations("table", std::move(registry_filters), include_dropped),
                        EngineTables(std::move(catalog_expression), std::move(schema_expression)),
                        "name");
}

unique_ptr<SelectStatement> ShowIndexes(const vector<string>& parts) {
  auto text_field = [](const char* field) {
    vector<Expr> arguments;
    arguments.push_back(Column("range", "indexes"));
    arguments.push_back(StringValue(field));
    return HelperFunction("__hyleon_index_text", std::move(arguments));
  };
  auto bigint_field = [](const char* field) {
    vector<Expr> arguments;
    arguments.push_back(Column("range", "indexes"));
    arguments.push_back(StringValue(field));
    return HelperFunction("__hyleon_index_bigint", std::move(arguments));
  };
  vector<Expr> list;
  list.push_back(Aliased(text_field("index_name"), "index_name"));
  list.push_back(Aliased(text_field("index_type"), "index_type"));
  list.push_back(Aliased(text_field("columns"), "columns"));
  list.push_back(Aliased(bigint_field("rows_indexed"), "rows_indexed"));
  list.push_back(Aliased(bigint_field("size_bytes"), "size_bytes"));
  list.push_back(Aliased(text_field("details"), "details"));
  vector<Expr> where;
  if (parts.size() == 3) {
    where.push_back(Equal(text_field("catalog_name"), StringValue(parts[0])));
    where.push_back(Equal(text_field("schema_name"), StringValue(parts[1])));
    where.push_back(Equal(text_field("table_name"), StringValue(parts[2])));
  } else if (parts.size() == 2) {
    where.push_back(Equal(text_field("schema_name"), StringValue(parts[0])));
    where.push_back(Equal(text_field("table_name"), StringValue(parts[1])));
  } else {
    where.push_back(Equal(text_field("table_name"), StringValue(parts[0])));
  }
  vector<Expr> range_arguments;
  range_arguments.push_back(IntegerValue(0));
  range_arguments.push_back(HelperFunction("__hyleon_index_count", vector<Expr>()));
  auto node =
      MakeSelect(std::move(list), TableFunction("range", std::move(range_arguments), "indexes"),
                 And(std::move(where)));
  OrderByColumn(*node, "index_name");
  return SelectStatementOf(std::move(node));
}

unique_ptr<SelectStatement> ShowCreateTable(const vector<string>& parts) {
  const string& table = parts.back();
  const bool has_catalog = parts.size() == 3;
  const bool has_schema = parts.size() >= 2;
  Expr catalog_expression;
  if (has_catalog) {
    catalog_expression = StringValue(parts[0]);
  } else {
    catalog_expression = DefaultCatalogExpression();
  }
  Expr schema_expression;
  if (has_schema) {
    schema_expression = StringValue(parts[parts.size() - 2]);
  } else {
    schema_expression = CurrentSchema();
  }
  Expr table_expression = StringValue(table);
  vector<Expr> list;
  list.push_back(Aliased(StringValue(table), "table_name"));
  vector<Expr> create_arguments;
  create_arguments.push_back(catalog_expression->Copy());
  create_arguments.push_back(schema_expression->Copy());
  create_arguments.push_back(table_expression->Copy());
  list.push_back(
      Aliased(HelperFunction("__hyleon_create_table", std::move(create_arguments)), "create_sql"));
  vector<Expr> where;
  where.push_back(Equal(Column("object_type", "relations"), StringValue("table")));
  where.push_back(Equal(Column("state", "relations"), StringValue("live")));
  where.push_back(Equal(Column("object_name", "relations"), std::move(table_expression)));
  where.push_back(Equal(Column("catalog_name", "relations"), std::move(catalog_expression)));
  where.push_back(Equal(Column("schema_name", "relations"), std::move(schema_expression)));
  return SelectStatementOf(MakeSelect(std::move(list),
                                      BaseTable("pg_catalog", "pg_relations", "relations"),
                                      And(std::move(where))));
}

optional<vector<string>> QualifiedNameParts(PEGTransformer& transformer, ParseResult& group) {
  auto& list = group.Cast<ListParseResult>();
  auto name = transformer.Transform<QualifiedName>(list, 1);
  vector<string> parts;
  for (const auto& part : name.Path()) {
    parts.push_back(part.GetIdentifierName());
  }
  return parts;
}

struct ShowArguments {
  optional<vector<string>> from;
  bool include_dropped = false;
};

ShowArguments ShowBody(PEGTransformer& transformer, ParseResult& parse_result, int from_index,
                       int include_index) {
  ShowArguments arguments;
  auto& list = parse_result.Cast<ListParseResult>();
  auto& from = list.Child<OptionalParseResult>(from_index);
  if (from.HasResult()) {
    arguments.from = QualifiedNameParts(transformer, from.GetResult());
  }
  auto& include = list.Child<OptionalParseResult>(include_index);
  arguments.include_dropped = include.HasResult();
  return arguments;
}

arena_ptr<TransformResultValue> FinishSelect(PEGTransformer& transformer,
                                             unique_ptr<SelectStatement> statement) {
  return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statement));
}

arena_ptr<TransformResultValue> FinalizeHyleonShowDatabases(PEGTransformer& transformer,
                                                            ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  const bool include_dropped = list.Child<OptionalParseResult>(2).HasResult();
  return FinishSelect(transformer, ShowDatabases(include_dropped));
}

arena_ptr<TransformResultValue> FinalizeHyleonShowSchemas(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto arguments = ShowBody(transformer, parse_result, 2, 3);
  const auto& parts = arguments.from;
  optional<string> catalog;
  if (parts.has_value()) {
    if (parts->size() != 1) {
      throw ParserException("SHOW SCHEMAS FROM takes one catalog name");
    }
    catalog = parts->front();
  }
  return FinishSelect(transformer, ShowSchemas(catalog, arguments.include_dropped));
}

arena_ptr<TransformResultValue> FinalizeHyleonShowTables(PEGTransformer& transformer,
                                                         ParseResult& parse_result) {
  auto arguments = ShowBody(transformer, parse_result, 2, 3);
  const auto& parts = arguments.from;
  optional<string> catalog;
  optional<string> schema;
  if (parts.has_value()) {
    if (parts->size() > 2) {
      throw ParserException("SHOW TABLES FROM takes a catalog and a schema");
    }
    if (parts->size() == 2) {
      catalog = parts->front();
    }
    schema = parts->back();
  }
  return FinishSelect(transformer, ShowTables(catalog, schema, arguments.include_dropped));
}

arena_ptr<TransformResultValue> FinalizeHyleonShowIndexes(PEGTransformer& transformer,
                                                          ParseResult& parse_result) {
  auto arguments = ShowBody(transformer, parse_result, 2, 3);
  if (!arguments.from.has_value() || arguments.from->empty() || arguments.from->size() > 3) {
    throw ParserException("SHOW INDEXES requires FROM <table>");
  }
  return FinishSelect(transformer, ShowIndexes(*arguments.from));
}

arena_ptr<TransformResultValue> FinalizeHyleonShowCreateTable(PEGTransformer& transformer,
                                                              ParseResult& parse_result) {
  auto& list = parse_result.Cast<ListParseResult>();
  auto name = transformer.Transform<QualifiedName>(list, 3);
  vector<string> parts;
  for (const auto& part : name.Path()) {
    parts.push_back(part.GetIdentifierName());
  }
  if (parts.empty() || parts.size() > 3) {
    throw ParserException("SHOW CREATE TABLE requires a table name");
  }
  return FinishSelect(transformer, ShowCreateTable(parts));
}

}

vector<GrammarChange> HyleonShowGrammarChanges() {
  vector<GrammarChange> changes;
  changes.push_back(GrammarChange::AddRule("HyleonShowIncludeDropped <- 'INCLUDE' 'DROPPED'"));
  changes.push_back(
      GrammarChange::AddRule("HyleonShowDatabasesStatement <- 'SHOW' ('DATABASES' / 'CATALOGS') "
                             "HyleonShowIncludeDropped?",
                             StartHyleonRule<FinalizeHyleonShowDatabases>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonShowSchemasStatement <- 'SHOW' 'SCHEMAS' ('FROM' QualifiedName)? "
      "HyleonShowIncludeDropped?",
      StartHyleonRule<FinalizeHyleonShowSchemas>));
  changes.push_back(
      GrammarChange::AddRule("HyleonShowTablesStatement <- 'SHOW' 'TABLES' ('FROM' QualifiedName)? "
                             "HyleonShowIncludeDropped?",
                             StartHyleonRule<FinalizeHyleonShowTables>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonShowIndexesStatement <- 'SHOW' 'INDEXES' ('FROM' QualifiedName)? "
      "HyleonShowIncludeDropped?",
      StartHyleonRule<FinalizeHyleonShowIndexes>));
  changes.push_back(GrammarChange::AddRule(
      "HyleonShowCreateTableStatement <- 'SHOW' 'CREATE' 'TABLE' QualifiedName",
      StartHyleonRule<FinalizeHyleonShowCreateTable>));
  for (const char* const rule :
       {"HyleonShowCreateTableStatement", "HyleonShowDatabasesStatement",
        "HyleonShowSchemasStatement", "HyleonShowTablesStatement", "HyleonShowIndexesStatement"}) {
    changes.push_back(GrammarChange::PrependChoice("Statement", rule));
  }
  return changes;
}

}

namespace hyleon::common::detail {

vector<GrammarChange> HyleonShowGrammarChanges() {
  return ::duckdb::hyleon::storage::lance::sql::HyleonShowGrammarChanges();
}

}
