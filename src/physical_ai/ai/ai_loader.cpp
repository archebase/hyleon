#include "ai_loader.hpp"
#include <cstdint>
#include <utility>
#include "ai_image_arguments.hpp"
#include "ai_internal.hpp"
#include "ai_optimizer_extension.hpp"
#include "ai_options.hpp"
#include "ai_provider_config_cache.hpp"
#include "duckdb.hpp"
#include "physical_ai_types.hpp"

#include "ai_provider_secrets.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "lance_secrets.hpp"
#include "pgwire/ascii_case.hpp"
#include "scalar_function_factory.hpp"
#include "string_util.hpp"

namespace duckdb {

namespace {

bool TryNonEmptyValue(const Value& value, string& out) {
  if (value.IsNull()) {
    return false;
  }
  out = value.ToString();
  return !out.empty();
}

bool IsChatCompletionsAPIType(const string& api_type) {
  return hyleon::pgwire::EqualFold(api_type, "chat") ||
         hyleon::pgwire::EqualFold(api_type, "openai_chat") ||
         hyleon::pgwire::EqualFold(api_type, "chat_completions");
}

bool TrySecretValue(const KeyValueSecret* secret, const string& key, string& out) {
  if (secret == nullptr) {
    return false;
  }
  return TryNonEmptyValue(secret->TryGetValue(Identifier(key)), out);
}

}

ParsedAIRequestOptions ParseAIRequestOptions(const string& options) {
  ParsedAIRequestOptions parsed;
  if (options.empty()) {
    return parsed;
  }
  (void)ReadAIRequestOptionsDocument(options);
  parsed.document = options;
  return parsed;
}

AIProviderConfig ResolveAIProviderConfig(ClientContext& context) {
  AIProviderConfig config;
  const auto provider = GetAISecret(context);

  const auto secret_entry = LookupKeyValueSecret(context, provider, AI_PROVIDER_SECRET_TYPE);
  const auto* secret = AsKeyValueSecret(secret_entry.get());

  string api_type = "openai";
  if (secret != nullptr && !TrySecretValue(secret, AI_PROVIDER_SECRET_API_TYPE, api_type)) {
    throw InvalidInputException(
        "ai_provider secret '%s' requires api_type; use 'openai' for the Responses API or 'chat' "
        "for chat/completions",
        provider);
  }
  config.chat_completions = IsChatCompletionsAPIType(api_type);
  if (!config.chat_completions && !hyleon::pgwire::EqualFold(api_type, "openai")) {
    throw NotImplementedException("ai_provider api_type '%s' is not implemented", api_type);
  }

  config.model = GetAIModel(context);
  if (config.model.empty()) {
    TrySecretValue(secret, AI_PROVIDER_SECRET_DEFAULT_MODEL, config.model);
  }

  TrySecretValue(secret, AI_PROVIDER_SECRET_BASE_URL, config.base_url);
  TrySecretValue(secret, AI_PROVIDER_SECRET_API_KEY, config.api_key);
  TrySecretValue(secret, AI_PROVIDER_SECRET_CHAT_PATH, config.chat_path);
  if (!config.chat_path.empty() && config.chat_path.front() != '/') {
    throw InvalidInputException("ai_provider secret chat_path '%s' must start with '/'",
                                config.chat_path);
  }
  config.request_options = GetAIRequestOptions(context);
  if (config.request_options.empty()) {
    TrySecretValue(secret, AI_PROVIDER_SECRET_REQUEST_OPTIONS, config.request_options);
  }
  config.parsed_request_options = ParseAIRequestOptions(config.request_options);
  config.http_timeout_s = GetAIHTTPTimeoutSeconds(context);
  config.connect_timeout_s = GetAIConnectTimeoutSeconds(context);
  config.total_timeout_s = GetAITotalTimeoutSeconds(context);
  config.max_concurrency = GetAIMaxConcurrency(context);
  config.retries = GetAIRetries(context);
  config.retry_backoff_ms = GetAIRetryBackoffMs(context);
  config.max_images_per_call = GetAIMaxImagesPerCall(context);

  config.base_url = physical_ai::TrimTrailingSlashes(config.base_url);
  if (config.model.empty()) {
    throw InvalidInputException(
        "AI functions require a model; set ai_model or create an ai_provider secret with "
        "default_model");
  }
  if (config.base_url.empty()) {
    throw InvalidInputException("AI functions require an ai_provider secret base_url");
  }
  return config;
}

shared_ptr<const AIProviderConfig> GetAIProviderConfig(ClientContext& context) {
  auto& cache = GetAIProviderConfigCache(context);
  bool hit = false;
  auto cached = cache.Get(hit);
  if (hit) {
    return cached;
  }
  auto resolved = make_shared_ptr<const AIProviderConfig>(ResolveAIProviderConfig(context));
  cache.Store(resolved);
  return resolved;
}

void InvalidateAIConfig(ClientContext& context) {
  GetAIProviderConfigCache(context).Invalidate();
}

uint64_t AIConfigResolutionCount(ClientContext& context) {
  return GetAIProviderConfigCache(context).Resolutions();
}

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
    if (physical_ai::RowIsNull(args, column, row)) {
      return false;
    }
    arguments.push_back(physical_ai::ReadString(args, column, row));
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
    if (physical_ai::RowIsNull(args, 0, row)) {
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
    prompts.push_back(RenderAIPrompt(physical_ai::ReadString(args, 0, row), arguments));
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
      if (physical_ai::RowIsNull(args, 0, row)) {
        result.SetValue(row, NullAIResult(kind));
        continue;
      }
      schema = physical_ai::ReadString(args, 0, row);
    }

    if (physical_ai::RowIsNull(args, prompt_column, row)) {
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

    auto prompt = RenderAIPrompt(physical_ai::ReadString(args, prompt_column, row), arguments);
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
  auto function = physical_ai::MakeScalarFunction(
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
  auto function = physical_ai::MakeScalarFunction(
      AI_FUNC_REFRESH_CONFIG, {}, LogicalType::BOOLEAN,
      [](DataChunk& args, ExpressionState& state, Vector& result) {
        RunAIRefreshConfig(args, state, result);
      },
      FunctionStability::VOLATILE);
  return function;
}

void RegisterAIFunctions(ExtensionLoader& loader) {
  loader.RegisterFunction(MakeAiFunctionWithArgs(AI_FUNC_EVAL, {LogicalType::VARCHAR},
                                                 LogicalType::VARCHAR, AIResultKind::TEXT, false));
  loader.RegisterFunction(MakeAiFunctionWithArgs(AI_FUNC_EVAL_JSON,
                                                 {LogicalType::VARCHAR, LogicalType::VARCHAR},
                                                 LogicalType::JSON(), AIResultKind::JSON, false));
  loader.RegisterFunction(MakeAiFunctionWithArgs(AI_FUNC_PRED, {LogicalType::VARCHAR},
                                                 LogicalType::BOOLEAN, AIResultKind::BOOL, false));
  loader.RegisterFunction(MakeAiFunctionWithArgs(AI_FUNC_EVAL_WITH_IMG, {LogicalType::VARCHAR},
                                                 LogicalType::VARCHAR, AIResultKind::TEXT, true));
  loader.RegisterFunction(MakeAiFunctionWithArgs(AI_FUNC_EVAL_JSON_WITH_IMG,
                                                 {LogicalType::VARCHAR, LogicalType::VARCHAR},
                                                 LogicalType::JSON(), AIResultKind::JSON, true));
  loader.RegisterFunction(MakeAiFunctionWithArgs(AI_FUNC_PRED_WITH_IMG, {LogicalType::VARCHAR},
                                                 LogicalType::BOOLEAN, AIResultKind::BOOL, true));
  loader.RegisterFunction(MakeAiRefreshConfigFunction());
}

}

void InvalidateAIConfig(ClientContext& context, SetScope scope, Value& parameter) {
  (void)scope;
  (void)parameter;
  InvalidateAIConfig(context);
}

void LoadAI(ExtensionLoader& loader) {
  RegisterAIFunctions(loader);
  auto& instance = loader.GetDatabaseInstance();
  RegisterAIProviderSecrets(instance);
  RegisterAIOptions(instance, &InvalidateAIConfig);
  RegisterAIOptimizer(instance);
}

}
