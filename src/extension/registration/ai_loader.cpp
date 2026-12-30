#include "ai_loader.hpp"
#include <utility>
#include "duckdb.hpp"
#include "duckdb/hyleon/functions/ai/ai_image_arguments.hpp"
#include "duckdb/hyleon/functions/ai/ai_internal.hpp"
#include "duckdb/hyleon/functions/ai/ai_options.hpp"
#include "duckdb/hyleon/functions/ai/ai_provider_config_cache.hpp"
#include "duckdb/hyleon/operators/ai/ai_optimizer_extension.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/hyleon/extension/scalar_function_factory.hpp"
#include "duckdb/hyleon/functions/ai/ai_provider_secrets.hpp"
#include "duckdb/hyleon/storage/lance/sql/secrets.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

using namespace duckdb::hyleon::storage::lance::sql;
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::functions::ai {}
using namespace duckdb::hyleon::functions::ai;
namespace duckdb::hyleon::operators::ai {}
using namespace duckdb::hyleon::operators::ai;
using namespace duckdb::hyleon::storage::lance;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::extension::registration {

namespace {

bool ReadPromptArguments(DataChunk& args, idx_t row, vector<string>& arguments,
                         idx_t first_argument_column,
                         idx_t last_argument_column = DConstants::INVALID_INDEX) {
  if (last_argument_column == DConstants::INVALID_INDEX) {
    last_argument_column = args.ColumnCount();
  }
  arguments.clear();
  arguments.reserve(last_argument_column - first_argument_column);
  for (idx_t column = first_argument_column; column < last_argument_column; column++) {
    if (duckdb::hyleon::types::RowIsNull(args, column, row)) {
      return false;
    }
    arguments.push_back(duckdb::hyleon::types::ReadString(args, column, row));
  }
  return true;
}

bool HasOptionsArgument(DataChunk& args) {
  return args.ColumnCount() > 0 && IsAIOptionsType(args.data[args.ColumnCount() - 1].GetType());
}

idx_t ArgumentsEndColumn(DataChunk& args, bool has_options) {
  return has_options ? args.ColumnCount() - 1 : args.ColumnCount();
}

string ReadRowSystemPrompt(DataChunk& args, idx_t row, bool has_options) {
  if (!has_options) {
    return {};
  }
  auto options = args.GetValue(args.ColumnCount() - 1, row);
  if (options.IsNull()) {
    return {};
  }
  return ReadAISystemPrompt(options);
}

bool ReadWithImageArguments(idx_t max_images, DataChunk& args, idx_t row, idx_t first_text_column,
                            idx_t last_argument_column, vector<string>& arguments,
                            vector<ImagePayload>& images) {
  if (last_argument_column <= first_text_column) {
    throw InvalidInputException("AI image functions expect an image BLOB or BLOB[] argument");
  }
  auto image_value = args.GetValue(last_argument_column - 1, row);
  if (image_value.IsNull()) {
    return false;
  }
  if (!ReadPromptArguments(args, row, arguments, first_text_column, last_argument_column - 1)) {
    return false;
  }
  images = ParseAIImageArgument(max_images, image_value);
  return true;
}

Value NullAIResult(AIResultKind kind) {
  switch (kind) {
    case AIResultKind::JSON:
      return Value(LogicalType::JSON());
    case AIResultKind::BOOL:
      return Value(LogicalType::BOOLEAN);
    case AIResultKind::TEXT:
      break;
  }
  return Value(LogicalType::VARCHAR);
}

void RunAIPredBatch(DataChunk& args, ExpressionState& state, Vector& result) {
  auto& context = state.GetContext();
  const bool has_options = HasOptionsArgument(args);
  const idx_t arguments_end = ArgumentsEndColumn(args, has_options);
  vector<idx_t> rows;
  vector<string> prompts;
  vector<string> system_prompts;
  vector<string> arguments;
  rows.reserve(args.size());
  prompts.reserve(args.size());
  system_prompts.reserve(args.size());
  bool shared_system = true;
  for (idx_t row = 0; row < args.size(); row++) {
    const auto system_prompt = ReadRowSystemPrompt(args, row, has_options);
    if (duckdb::hyleon::types::RowIsNull(args, 0, row)) {
      result.SetValue(row, Value(LogicalType::BOOLEAN));
      continue;
    }
    if (!ReadPromptArguments(args, row, arguments, 1, arguments_end)) {
      result.SetValue(row, Value(LogicalType::BOOLEAN));
      continue;
    }
    if (!prompts.empty() && system_prompt != system_prompts.front()) {
      shared_system = false;
    }
    prompts.push_back(RenderAIPrompt(duckdb::hyleon::types::ReadString(args, 0, row), arguments));
    system_prompts.push_back(system_prompt);
    rows.push_back(row);
  }
  if (prompts.empty()) {
    return;
  }
  auto config = GetAIProviderConfig(context);
  if (!shared_system) {
    const vector<ImagePayload> images;
    for (idx_t i = 0; i < prompts.size(); i++) {
      result.SetValue(rows[i], Value::BOOLEAN(ExecuteAIPred(context, *config, prompts[i], images,
                                                            system_prompts[i])));
    }
    return;
  }
  auto answers = ExecuteAIPredBatch(context, *config, prompts, system_prompts.front());
  for (idx_t i = 0; i < answers.size(); i++) {
    result.SetValue(rows[i], Value::BOOLEAN(answers[i]));
  }
}

void RunAIScalar(DataChunk& args, ExpressionState& state, Vector& result, AIResultKind kind,
                 bool with_image) {
  auto& context = state.GetContext();
  if (kind == AIResultKind::BOOL && !with_image) {
    RunAIPredBatch(args, state, result);
    return;
  }
  const bool has_options = HasOptionsArgument(args);
  const idx_t arguments_end = ArgumentsEndColumn(args, has_options);
  idx_t const prompt_column = kind == AIResultKind::JSON ? 1 : 0;
  auto config = GetAIProviderConfig(context);
  vector<string> arguments;
  vector<ImagePayload> images;
  for (idx_t row = 0; row < args.size(); row++) {
    const auto system_prompt = ReadRowSystemPrompt(args, row, has_options);
    string schema;
    if (prompt_column > 0) {
      if (duckdb::hyleon::types::RowIsNull(args, 0, row)) {
        result.SetValue(row, NullAIResult(kind));
        continue;
      }
      schema = duckdb::hyleon::types::ReadString(args, 0, row);
    }

    if (duckdb::hyleon::types::RowIsNull(args, prompt_column, row)) {
      result.SetValue(row, NullAIResult(kind));
      continue;
    }

    auto arguments_read =
        with_image ? ReadWithImageArguments(config->max_images_per_call, args, row,
                                            prompt_column + 1, arguments_end, arguments, images)
                   : ReadPromptArguments(args, row, arguments, prompt_column + 1, arguments_end);
    if (!arguments_read) {
      result.SetValue(row, NullAIResult(kind));
      continue;
    }

    auto prompt =
        RenderAIPrompt(duckdb::hyleon::types::ReadString(args, prompt_column, row), arguments);
    if (kind == AIResultKind::BOOL) {
      result.SetValue(
          row, Value::BOOLEAN(ExecuteAIPred(context, *config, prompt, images, system_prompt)));
    } else {
      result.SetValue(
          row, Value(ExecuteAIEval(context, *config, kind, schema, prompt, images, system_prompt)));
    }
  }
}

ScalarFunction MakeAiFunctionWithArgs(const string& name, vector<LogicalType> arguments,
                                      LogicalType return_type, AIResultKind kind, bool with_image) {
  auto function = duckdb::hyleon::extension::MakeScalarFunction(
      name, std::move(arguments), std::move(return_type),
      [kind, with_image](DataChunk& args, ExpressionState& state, Vector& result) {
        RunAIScalar(args, state, result, kind, with_image);
      },
      FunctionStability::VOLATILE);
  function.GetSignature().AddArgs(Identifier("args"), LogicalType::ANY);
  return function;
}

void RunAIRefreshConfig(DataChunk& args, ExpressionState& state, Vector& result) {
  (void)args;
  InvalidateAIConfig(state.GetContext());
  result.SetVectorType(VectorType::CONSTANT_VECTOR);
  result.SetValue(0, Value::BOOLEAN(true));
}

ScalarFunction MakeAiRefreshConfigFunction() {
  auto function = duckdb::hyleon::extension::MakeScalarFunction(
      kAiFuncRefreshConfig, {}, LogicalType::BOOLEAN,
      [](DataChunk& args, ExpressionState& state, Vector& result) {
        RunAIRefreshConfig(args, state, result);
      },
      FunctionStability::VOLATILE);
  return function;
}

void RegisterAIFunctions(ExtensionLoader& loader) {
  loader.RegisterFunction(MakeAiFunctionWithArgs(kAiFuncEval, {LogicalType::VARCHAR},
                                                 LogicalType::VARCHAR, AIResultKind::TEXT, false));
  loader.RegisterFunction(MakeAiFunctionWithArgs(kAiFuncEvalJson,
                                                 {LogicalType::VARCHAR, LogicalType::VARCHAR},
                                                 LogicalType::JSON(), AIResultKind::JSON, false));
  loader.RegisterFunction(MakeAiFunctionWithArgs(kAiFuncPred, {LogicalType::VARCHAR},
                                                 LogicalType::BOOLEAN, AIResultKind::BOOL, false));
  loader.RegisterFunction(MakeAiFunctionWithArgs(kAiFuncEvalWithImg, {LogicalType::VARCHAR},
                                                 LogicalType::VARCHAR, AIResultKind::TEXT, true));
  loader.RegisterFunction(MakeAiFunctionWithArgs(kAiFuncEvalJsonWithImg,
                                                 {LogicalType::VARCHAR, LogicalType::VARCHAR},
                                                 LogicalType::JSON(), AIResultKind::JSON, true));
  loader.RegisterFunction(MakeAiFunctionWithArgs(kAiFuncPredWithImg, {LogicalType::VARCHAR},
                                                 LogicalType::BOOLEAN, AIResultKind::BOOL, true));
  loader.RegisterFunction(MakeAiRefreshConfigFunction());
}

}

void InvalidateAIConfig(ClientContext& context, SetScope scope, Value& parameter) {
  (void)scope;
  (void)parameter;
  ::duckdb::hyleon::functions::ai::InvalidateAIConfig(context);
}

void RegisterAI(ExtensionLoader& loader) {
  RegisterAIFunctions(loader);
  auto& instance = loader.GetDatabaseInstance();
  RegisterAIProviderSecrets(instance);
  RegisterAIOptions(instance, &InvalidateAIConfig);
  RegisterAIOptimizer(instance);
}

}
