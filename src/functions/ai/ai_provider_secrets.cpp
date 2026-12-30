#include "duckdb/hyleon/functions/ai/ai_provider_secrets.hpp"
#include "duckdb/hyleon/functions/ai/ai_internal.hpp"
#include "duckdb/hyleon/storage/lance/sql/secrets.hpp"

#include <utility>

#include "duckdb/main/secret/secret_manager.hpp"
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;

namespace duckdb::hyleon::functions::ai {

namespace {

void RequireSecretOption(const CreateSecretInput& input, const string& key) {
  auto entry = input.options.find(key);
  if (entry == input.options.end() || entry->second.IsNull() || entry->second.ToString().empty()) {
    throw InvalidInputException("ai_provider secret requires %s", key);
  }
}

unique_ptr<BaseSecret> CreateAIProviderSecretFromConfig([[maybe_unused]] ClientContext& context,
                                                        CreateSecretInput& input) {
  RequireSecretOption(input, kAiProviderSecretApiType);
  RequireSecretOption(input, kAiProviderSecretBaseUrl);

  auto scope = input.scope;
  if (scope.empty()) {
    scope.push_back(input.name.empty() ? string(kDefaultAiProvider)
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
  fun.named_parameters[kAiProviderSecretApiType] = LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretBaseUrl] = LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretApiKey] = LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretDefaultModel] = LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretChatPath] = LogicalType::VARCHAR;
  fun.named_parameters[kAiProviderSecretRequestOptions] = LogicalType::VARCHAR;
  secret_manager.RegisterSecretFunction(std::move(fun), OnCreateConflict::REPLACE_ON_CONFLICT);
}

}
