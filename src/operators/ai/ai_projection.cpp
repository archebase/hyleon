#include "duckdb/hyleon/operators/ai/ai_projection.hpp"
#include <utility>

#include "duckdb/hyleon/functions/ai/ai_image_arguments.hpp"
#include "duckdb/hyleon/functions/ai/ai_internal.hpp"
#include "duckdb/hyleon/functions/ai/ai_options.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::operators::ai {

namespace {

struct PendingAIEval {
  idx_t row;
  string schema;
  string prompt;
  vector<ImagePayload> images;
  string system_prompt;
};

struct AIEvalBinding {
  bool json_output = false;
  bool with_image = false;
  idx_t schema_column = DConstants::INVALID_INDEX;
  idx_t image_column = DConstants::INVALID_INDEX;
  idx_t prompt_column = DConstants::INVALID_INDEX;
  idx_t options_column = DConstants::INVALID_INDEX;
  vector<idx_t> argument_columns;
};

bool HasAIColumn(idx_t column) {
  return column != DConstants::INVALID_INDEX;
}

void ExecuteRowsIndividually(ClientContext& context, const AIProviderConfig& config,
                             const vector<PendingAIEval>& items, bool json_output, Vector& result) {
  auto kind = json_output ? AIResultKind::JSON : AIResultKind::TEXT;
  for (const auto& item : items) {
    result.SetValue(item.row, Value(ExecuteAIEval(context, config, kind, item.schema, item.prompt,
                                                  item.images, item.system_prompt)));
  }
}

idx_t GetColumnIndex(const Expression& expression) {
  if (expression.GetExpressionClass() != ExpressionClass::BOUND_REF) {
    throw InternalException("AI projection expects column references resolved by the binder");
  }
  return expression.Cast<BoundReferenceExpression>().Index();
}

AIEvalBinding BindAIEvalCall(const BoundFunctionExpression& function) {
  AIEvalBinding binding;
  const auto& function_name = function.Function().GetName().GetIdentifierName();
  const auto& children = function.GetChildren();
  binding.json_output = IsAIEvalJSONName(function_name);
  binding.with_image = IsAIWithImgName(function_name);
  idx_t prompt_child_idx = 0;
  if (binding.json_output) {
    binding.schema_column = GetColumnIndex(*children[0]);
    prompt_child_idx = 1;
  }
  idx_t end_child_idx = children.size();
  if (end_child_idx > 0 && IsAIOptionsType(children[end_child_idx - 1]->GetReturnType())) {
    binding.options_column = GetColumnIndex(*children[end_child_idx - 1]);
    end_child_idx--;
  }
  if (binding.with_image) {
    end_child_idx--;
    binding.image_column = GetColumnIndex(*children[end_child_idx]);
  }
  binding.prompt_column = GetColumnIndex(*children[prompt_child_idx]);
  binding.argument_columns.reserve(end_child_idx - prompt_child_idx - 1);
  for (idx_t child_idx = prompt_child_idx + 1; child_idx < end_child_idx; child_idx++) {
    binding.argument_columns.push_back(GetColumnIndex(*children[child_idx]));
  }
  return binding;
}

}

PhysicalAIProjection::PhysicalAIProjection(PhysicalPlan& physical_plan, vector<LogicalType> types,
                                           vector<unique_ptr<Expression>> expressions,
                                           idx_t estimated_cardinality)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types),
                       estimated_cardinality),
      expressions(std::move(expressions)) {}

OperatorResultType PhysicalAIProjection::Execute(ExecutionContext& context, DataChunk& input,
                                                 DataChunk& chunk,
                                                 [[maybe_unused]] GlobalOperatorState& gstate,
                                                 [[maybe_unused]] OperatorState& state) const {
  chunk.SetChildCardinality(input.size());
  for (idx_t output_idx = 0; output_idx < expressions.size(); output_idx++) {
    auto& expression = *expressions[output_idx];
    if (expression.GetExpressionClass() == ExpressionClass::BOUND_REF) {
      chunk.data[output_idx].Reference(
          input.data[expression.Cast<BoundReferenceExpression>().Index()]);
      continue;
    }
    if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
      throw InternalException("AI projection only supports column references and AI functions");
    }
    auto& function = expression.Cast<BoundFunctionExpression>();
    if (!IsAIEvalName(function.Function().GetName().GetIdentifierName())) {
      throw InternalException("AI projection only supports AI eval functions");
    }
    ExecuteAIOutput(context.client, input, function, chunk.data[output_idx]);
  }
  return OperatorResultType::NEED_MORE_INPUT;
}

void PhysicalAIProjection::SetProviderFromContext(ClientContext& context) {
  ReadAIProviderNames(context, ai_secret, ai_model);
}

InsertionOrderPreservingMap<string> PhysicalAIProjection::ParamsToString() const {
  InsertionOrderPreservingMap<string> result;
  string projections;
  string ai_calls;
  idx_t ai_count = 0;
  for (idx_t i = 0; i < expressions.size(); i++) {
    if (i > 0) {
      projections += "\n";
    }
    projections += expressions[i]->GetName().GetIdentifierName();
    if (expressions[i]->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
      continue;
    }
    auto& function = expressions[i]->Cast<BoundFunctionExpression>();
    if (!IsAIFunctionName(function.Function().GetName().GetIdentifierName())) {
      continue;
    }
    ai_count++;
    auto call = BindAIEvalCall(function);
    const auto& children = function.GetChildren();
    const string prompt_column = call.prompt_column < children.size()
                                     ? children[call.prompt_column]->GetName().GetIdentifierName()
                                     : string("?");
    if (!ai_calls.empty()) {
      ai_calls += "\n";
    }
    ai_calls += function.Function().GetName().GetIdentifierName() +
                " prompt_column=" + prompt_column +
                " request=" + (call.with_image ? "per_row_image" : "batch");
  }
  result["__projections__"] = projections;
  result["ai_eval_count"] = to_string(ai_count);
  if (!ai_calls.empty()) {
    result["ai_calls"] = ai_calls;
  }
  result["ai_secret"] = ai_secret.empty() ? string("(default)") : ai_secret;
  result["ai_model"] = ai_model.empty() ? string("(from secret)") : ai_model;
  SetEstimatedCardinality(result, estimated_cardinality);
  return result;
}

void PhysicalAIProjection::ExecuteAIOutput(ClientContext& context, DataChunk& input,
                                           const BoundFunctionExpression& function,
                                           Vector& result) {
  auto call = BindAIEvalCall(function);
  vector<PendingAIEval> items;
  items.reserve(input.size());
  string batch_schema;
  string batch_system_prompt;
  bool initialized_schema = false;
  bool can_batch = !call.with_image;
  auto null_value = Value(call.json_output ? LogicalType::JSON() : LogicalType::VARCHAR);
  auto config = call.with_image ? GetAIProviderConfig(context) : nullptr;

  for (idx_t row = 0; row < input.size(); row++) {
    string system_prompt;
    if (HasAIColumn(call.options_column) &&
        !duckdb::hyleon::types::RowIsNull(input, call.options_column, row)) {
      system_prompt = ReadAISystemPrompt(input.data[call.options_column].GetValue(row));
    }
    string schema;
    if (HasAIColumn(call.schema_column)) {
      if (duckdb::hyleon::types::RowIsNull(input, call.schema_column, row)) {
        result.SetValue(row, null_value);
        continue;
      }
      schema = duckdb::hyleon::types::ReadString(input, call.schema_column, row);
    }

    if (duckdb::hyleon::types::RowIsNull(input, call.prompt_column, row)) {
      result.SetValue(row, null_value);
      continue;
    }

    vector<string> arguments;
    arguments.reserve(call.argument_columns.size());
    bool has_null_argument = false;
    for (auto column : call.argument_columns) {
      if (duckdb::hyleon::types::RowIsNull(input, column, row)) {
        has_null_argument = true;
        break;
      }
      arguments.push_back(duckdb::hyleon::types::ReadString(input, column, row));
    }
    if (has_null_argument) {
      result.SetValue(row, null_value);
      continue;
    }

    vector<ImagePayload> images;
    if (HasAIColumn(call.image_column)) {
      if (duckdb::hyleon::types::RowIsNull(input, call.image_column, row)) {
        result.SetValue(row, null_value);
        continue;
      }
      images = ParseAIImageArgument(config->max_images_per_call,
                                    input.data[call.image_column].GetValue(row));
    }

    if (!initialized_schema) {
      batch_schema = schema;
      batch_system_prompt = system_prompt;
      initialized_schema = true;
    } else if (batch_schema != schema || batch_system_prompt != system_prompt) {
      can_batch = false;
    }
    items.push_back(
        {row, schema,
         RenderAIPrompt(duckdb::hyleon::types::ReadString(input, call.prompt_column, row),
                        arguments),
         std::move(images), system_prompt});
  }

  if (items.empty()) {
    return;
  }

  if (config == nullptr) {
    config = GetAIProviderConfig(context);
  }
  if (!can_batch) {
    ExecuteRowsIndividually(context, *config, items, call.json_output, result);
    return;
  }

  vector<string> prompts;
  prompts.reserve(items.size());
  for (auto& item : items) {
    prompts.push_back(item.prompt);
  }

  auto results = ExecuteAIEvalBatch(context, *config, prompts, batch_schema, batch_system_prompt);
  for (idx_t i = 0; i < items.size(); i++) {
    result.SetValue(items[i].row, Value(results[i]));
  }
}

}
