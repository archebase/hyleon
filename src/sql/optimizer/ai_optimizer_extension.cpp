#include "hyleon/sql/optimizer/ai_optimizer_extension.hpp"

#include <algorithm>
#include <utility>

#include "hyleon/sql/operators/ai_physical_common.hpp"
#include "hyleon/sql/operators/logical_ai_filter.hpp"
#include "hyleon/sql/operators/logical_ai_projection.hpp"
#include "sql/functions/ai/ai_internal.hpp"

#include <string>
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

using namespace ::duckdb;
using namespace hyleon::sql;

namespace hyleon::sql {

namespace {

bool IsAIEvalExpression(const unique_ptr<Expression>& expr) {
  if (!expr) {
    return false;
  }
  if (expr->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
    return false;
  }
  auto& func = expr->Cast<BoundFunctionExpression>();
  return IsAIEvalName(func.Function().GetName().GetIdentifierName());
}

bool ContainsFunctionMatching(const Expression& expr, bool (*matches)(const std::string&)) {
  if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
    const auto& func = expr.Cast<BoundFunctionExpression>();
    if (matches(func.Function().GetName().GetIdentifierName())) {
      return true;
    }
  }

  bool found = false;
  ExpressionIterator::EnumerateChildren(expr, [&](const Expression& child) {
    if (!found && ContainsFunctionMatching(child, matches)) {
      found = true;
    }
  });
  return found;
}

bool IsAIOperator(const LogicalOperator& op) {
  return dynamic_cast<const LogicalAIProjection*>(&op) != nullptr ||
         dynamic_cast<const LogicalAIFilter*>(&op) != nullptr;
}

void ValidateOperatorAllowsAIFunction(LogicalOperator& op) {
  auto allowed_expression_scope = op.type == LogicalOperatorType::LOGICAL_PROJECTION ||
                                  op.type == LogicalOperatorType::LOGICAL_FILTER ||
                                  IsAIOperator(op);
  if (!allowed_expression_scope) {
    for (auto& expr : op.expressions) {
      if (!expr) {
        continue;
      }
      if (ContainsFunctionMatching(*expr, IsAIFunctionName)) {
        throw NotImplementedException(
            "AI functions are only supported in SELECT list, WHERE clause, and HAVING clause");
      }
    }
  }
  if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
    auto& aggregate = op.Cast<LogicalAggregate>();
    for (auto& group : aggregate.groups) {
      if (!group) {
        continue;
      }
      if (ContainsFunctionMatching(*group, IsAIFunctionName)) {
        throw NotImplementedException(
            "AI functions are only supported in SELECT list, WHERE clause, and HAVING clause");
      }
    }
  }
}

bool IsAIEvalProjection(const LogicalOperator& op) {
  if (op.type != LogicalOperatorType::LOGICAL_PROJECTION) {
    return false;
  }
  const auto& projection = op.Cast<LogicalProjection>();
  return std::ranges::any_of(projection.expressions, [](const unique_ptr<Expression>& expr) {
    return IsAIEvalExpression(expr);
  });
}

bool IsAIPredFilter(const LogicalOperator& op) {
  if (op.type != LogicalOperatorType::LOGICAL_FILTER) {
    return false;
  }
  return std::ranges::any_of(op.expressions, [](const unique_ptr<Expression>& expr) {
    return expr && ContainsFunctionMatching(*expr, IsAIPredName);
  });
}

}

void AIOptimizerExtension::Optimize(OptimizerExtensionInput& input,
                                    unique_ptr<LogicalOperator>& plan) {
  if (!plan) {
    return;
  }
  ValidateOperatorAllowsAIFunction(*plan);
  for (auto& child : plan->children) {
    if (!child) {
      continue;
    }
    Optimize(input, child);
  }
  if (IsAIPredFilter(*plan)) {
    RewriteFilter(plan);
    return;
  }
  if (!IsAIEvalProjection(*plan)) {
    return;
  }
  RewriteProjection(input, plan);
}

void AIOptimizerExtension::RewriteFilter(unique_ptr<LogicalOperator>& op) {
  auto& filter = op->Cast<LogicalFilter>();
  auto estimated_cardinality = filter.estimated_cardinality;
  auto original_child = std::move(filter.children[0]);
  auto projection_map = std::move(filter.projection_map);

  vector<unique_ptr<Expression>> ordinary_expressions;
  vector<unique_ptr<Expression>> ai_expressions;
  for (auto& expr : filter.expressions) {
    if (expr && ContainsFunctionMatching(*expr, IsAIPredName)) {
      ai_expressions.push_back(std::move(expr));
    } else {
      ordinary_expressions.push_back(std::move(expr));
    }
  }

  unique_ptr<LogicalOperator> ai_child;
  if (ordinary_expressions.empty()) {
    ai_child = std::move(original_child);
  } else {
    auto ordinary_filter = make_uniq<LogicalFilter>();
    ordinary_filter->expressions = std::move(ordinary_expressions);
    ordinary_filter->children.push_back(std::move(original_child));
    ordinary_filter->SetEstimatedCardinality(estimated_cardinality);
    ordinary_filter->ResolveOperatorTypes();
    ai_child = std::move(ordinary_filter);
  }

  auto ai_filter = make_uniq<LogicalAIFilter>(std::move(ai_expressions), std::move(projection_map),
                                              estimated_cardinality);
  ai_filter->children.push_back(std::move(ai_child));
  ai_filter->ResolveOperatorTypes();
  op = std::move(ai_filter);
}

void AIOptimizerExtension::RewriteProjection(OptimizerExtensionInput& input,
                                             unique_ptr<LogicalOperator>& op) {
  auto& projection = op->Cast<LogicalProjection>();
  auto output_table_index = projection.table_index;
  auto child_table_index = input.optimizer.binder.GenerateTableIndex();
  auto estimated_cardinality = projection.estimated_cardinality;

  vector<unique_ptr<Expression>> child_expressions;
  vector<unique_ptr<Expression>> output_expressions;
  child_expressions.reserve(projection.expressions.size());
  output_expressions.reserve(projection.expressions.size());

  auto reference_child = [&](unique_ptr<Expression> child) {
    auto reference = make_uniq<BoundColumnRefExpression>(
        child->GetName(), child->GetReturnType(),
        ColumnBinding(child_table_index, ProjectionIndex(child_expressions.size())));
    child_expressions.push_back(std::move(child));
    return reference;
  };

  for (auto& expr : projection.expressions) {
    if (!IsAIEvalExpression(expr)) {
      output_expressions.push_back(reference_child(std::move(expr)));
      continue;
    }

    auto& ai_eval = expr->Cast<BoundFunctionExpression>();
    const auto& function_name = ai_eval.Function().GetName().GetIdentifierName();
    auto& children = ai_eval.GetChildrenMutable();
    auto json_output = IsAIEvalJSONName(function_name);
    auto with_image = IsAIWithImgName(function_name);
    duckdb::idx_t const min_children = (json_output ? 2 : 1) + (with_image ? 1 : 0);
    if (children.size() < min_children) {
      throw BinderException("%s expects %s%s%s", function_name, json_output ? "schema and " : "",
                            "prompt_template",
                            with_image ? " followed by an image BLOB or BLOB[]" : "");
    }

    vector<unique_ptr<Expression>> ai_children;
    duckdb::idx_t prompt_child_idx = 0;
    if (json_output) {
      ai_children.push_back(reference_child(std::move(children[0])));
      prompt_child_idx = 1;
    }
    ai_children.push_back(reference_child(std::move(children[prompt_child_idx])));
    for (duckdb::idx_t child_idx = prompt_child_idx + 1; child_idx < children.size(); child_idx++) {
      ai_children.push_back(reference_child(std::move(children[child_idx])));
    }
    children = std::move(ai_children);
    output_expressions.push_back(std::move(expr));
  }

  auto original_child = std::move(projection.children[0]);
  auto child_projection =
      make_uniq<LogicalProjection>(child_table_index, std::move(child_expressions));
  child_projection->children.push_back(std::move(original_child));
  auto ai_projection = make_uniq<LogicalAIProjection>(
      output_table_index, std::move(output_expressions), estimated_cardinality);
  ai_projection->children.push_back(std::move(child_projection));
  ai_projection->ResolveOperatorTypes();
  op = std::move(ai_projection);
}

void RegisterAIOptimizer(DatabaseInstance& instance) {
  auto& config = DBConfig::GetConfig(instance);
  OptimizerExtension::Register(config, AIOptimizerExtension());
}

}
