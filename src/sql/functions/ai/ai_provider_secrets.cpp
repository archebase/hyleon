#include "hyleon/sql/functions/ai_provider_secrets.hpp"
#include "hyleon/sql/functions/ai.hpp"
#include "hyleon/storage/location/secrets.hpp"
#include "sql/functions/ai/ai_internal.hpp"

#include <utility>

#include <string>
#include "duckdb/main/secret/secret_manager.hpp"

using namespace ::duckdb;
using namespace hyleon::storage;

namespace hyleon::sql {

namespace {

void RequireSecretOption(const CreateSecretInput& input, const std::string& key) {
  auto entry = input.options.find(key);
  if (entry == input.options.end() || entry->second.IsNull() || entry->second.ToString().empty()) {
    throw InvalidInputException("ai_provider secret requires %s", key);
  }
}

unique_ptr<BaseSecret> CreateAIProviderSecretFromConfig(
    [[maybe_unused]] duckdb::ClientContext& context, CreateSecretInput& input) {
  RequireSecretOption(input, kAiProviderSecretApiType);
  RequireSecretOption(input, kAiProviderSecretBaseUrl);

  auto scope = input.scope;
  if (scope.empty()) {
    scope.push_back(input.name.empty() ? std::string(kDefaultAiProvider)
                                       : input.name.GetIdentifierName());
  }

  auto secret = make_uniq<KeyValueSecret>(scope, input.type, input.provider, input.name);
  for (auto& kv : input.options) {
    if (kv.second.IsNull()) {
      continue;
    }
    StoreSecretValue(*secret, Identifier(kv.first), duckdb::Value(kv.second.ToString()));
  }
  return secret;
}

}

void RegisterAIProviderSecrets(DatabaseInstance& instance) {
  auto& secret_manager = SecretManager::Get(instance);

  if (!SecretTypeRegistered(secret_manager, kAiProviderSecretType)) {
    SecretType secret_type;
    secret_type.name = kAiProviderSecretType;
    secret_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
    secret_type.default_provider = kAiProviderSecretConfig;
    secret_type.extension = kAiExtensionName;
    secret_manager.RegisterSecretType(secret_type);
  }

  CreateSecretFunction fun;
  fun.secret_type = kAiProviderSecretType;
  fun.provider = kAiProviderSecretConfig;
  fun.function = CreateAIProviderSecretFromConfig;
  fun.named_parameters[kAiProviderSecretApiType] = duckdb::LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretBaseUrl] = duckdb::LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretApiKey] = duckdb::LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretDefaultModel] = duckdb::LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretChatPath] = duckdb::LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretRequestOptions] = duckdb::LogicalType::VARCHAR;
  secret_manager.RegisterSecretFunction(std::move(fun), OnCreateConflict::REPLACE_ON_CONFLICT);
}

}
