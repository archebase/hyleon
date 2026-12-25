#include "ai_provider_secrets.hpp"
#include "ai_internal.hpp"
#include "lance_secrets.hpp"

#include <utility>

#include "duckdb/main/secret/secret_manager.hpp"

namespace duckdb {

namespace {

void RequireSecretOption(const CreateSecretInput& input, const string& key) {
  auto entry = input.options.find(key);
  if (entry == input.options.end() || entry->second.IsNull() || entry->second.ToString().empty()) {
    throw InvalidInputException("ai_provider secret requires %s", key);
  }
}

unique_ptr<BaseSecret> CreateAIProviderSecretFromConfig([[maybe_unused]] ClientContext& context,
                                                        CreateSecretInput& input) {
  RequireSecretOption(input, AI_PROVIDER_SECRET_API_TYPE);
  RequireSecretOption(input, AI_PROVIDER_SECRET_BASE_URL);

  auto scope = input.scope;
  if (scope.empty()) {
    scope.push_back(input.name.empty() ? string(DEFAULT_AI_PROVIDER)
                                       : input.name.GetIdentifierName());
  }

  auto secret = make_uniq<KeyValueSecret>(scope, input.type, input.provider, input.name);
  for (auto& kv : input.options) {
    if (kv.second.IsNull()) {
      continue;
    }
    StoreSecretValue(*secret, Identifier(kv.first), Value(kv.second.ToString()));
  }
  return secret;
}

}

void RegisterAIProviderSecrets(DatabaseInstance& instance) {
  auto& secret_manager = SecretManager::Get(instance);

  if (!SecretTypeRegistered(secret_manager, AI_PROVIDER_SECRET_TYPE)) {
    SecretType secret_type;
    secret_type.name = AI_PROVIDER_SECRET_TYPE;
    secret_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
    secret_type.default_provider = AI_PROVIDER_SECRET_CONFIG;
    secret_type.extension = AI_EXTENSION_NAME;
    secret_manager.RegisterSecretType(secret_type);
  }

  CreateSecretFunction fun;
  fun.secret_type = AI_PROVIDER_SECRET_TYPE;
  fun.provider = AI_PROVIDER_SECRET_CONFIG;
  fun.function = CreateAIProviderSecretFromConfig;
  fun.named_parameters[AI_PROVIDER_SECRET_API_TYPE] = LogicalType::VARCHAR;
  fun.named_parameters[AI_PROVIDER_SECRET_BASE_URL] = LogicalType::VARCHAR;
  fun.named_parameters[AI_PROVIDER_SECRET_API_KEY] = LogicalType::VARCHAR;
  fun.named_parameters[AI_PROVIDER_SECRET_DEFAULT_MODEL] = LogicalType::VARCHAR;
  fun.named_parameters[AI_PROVIDER_SECRET_CHAT_PATH] = LogicalType::VARCHAR;
  fun.named_parameters[AI_PROVIDER_SECRET_REQUEST_OPTIONS] = LogicalType::VARCHAR;
  secret_manager.RegisterSecretFunction(std::move(fun), OnCreateConflict::REPLACE_ON_CONFLICT);
}

}
