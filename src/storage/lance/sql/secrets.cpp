#include "duckdb/hyleon/storage/lance/sql/secrets.hpp"

#include <algorithm>
#include <array>
#include <utility>

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "hyleon/common/text/ascii_case.hpp"
namespace duckdb::hyleon::storage::lance::sql {}
using namespace duckdb::hyleon::storage::lance::sql;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::sql {

namespace {

struct SecretRedactionRule {
  const char* name;
  bool redact;
  bool lance_secret_option;
};

constexpr std::array<SecretRedactionRule, 80> kSecretRedactionRules = {{
    {"access_key_id", false, true},
    {"secret_access_key", true, true},
    {"session_token", true, true},
    {"region", false, true},
    {"endpoint", false, true},
    {"virtual_hosted_style_request", false, true},
    {"skip_signature", false, true},
    {"allow_http", false, true},
    {"allow_invalid_certificates", false, true},
    {"connect_timeout", false, true},
    {"request_timeout", false, true},
    {"client_max_retries", false, true},
    {"client_retry_timeout", false, true},
    {"download_retry_count", false, true},
    {"proxy_url", false, true},
    {"proxy_ca_certificate", false, true},
    {"proxy_excludes", false, true},
    {"user_agent", false, true},
    {"expires_at_millis", false, true},
    {"use_opendal", false, true},
    {"s3_express", false, true},
    {"aws_access_key_id", false, true},
    {"aws_secret_access_key", true, true},
    {"aws_session_token", true, true},
    {"aws_region", false, true},
    {"aws_endpoint", false, true},
    {"aws_virtual_hosted_style_request", false, true},
    {"aws_server_side_encryption", false, true},
    {"aws_sse_kms_key_id", false, true},
    {"aws_sse_bucket_key_enabled", false, true},
    {"aws_s3_express", false, true},
    {"google_storage_token", true, true},
    {"service_account", false, true},
    {"service_account_key", true, true},
    {"application_credentials", true, true},
    {"google_application_credentials", true, true},
    {"google_service_account", false, true},
    {"google_service_account_key", true, true},
    {"account_name", false, true},
    {"account_key", true, true},
    {"sas_key", true, true},
    {"sas_token", true, true},
    {"bearer_token", true, true},
    {"access_key", false, true},
    {"azure_storage_account_name", false, true},
    {"azure_storage_account_key", true, true},
    {"azure_client_id", false, true},
    {"azure_client_secret", true, true},
    {"azure_tenant_id", false, true},
    {"azure_storage_sas_key", true, true},
    {"azure_storage_sas_token", true, true},
    {"azure_storage_token", true, true},
    {"azure_endpoint", false, true},
    {"azure_identity_endpoint", false, true},
    {"azure_msi_endpoint", false, true},
    {"azure_msi_resource_id", false, true},
    {"azure_object_id", false, true},
    {"azure_federated_token_file", true, true},
    {"azure_use_azure_cli", false, true},
    {"azure_use_fabric_endpoint", false, true},
    {"azure_disable_tagging", false, true},
    {"azure_storage_use_emulator", false, true},
    {"oss_endpoint", false, true},
    {"oss_access_key_id", false, true},
    {"oss_secret_access_key", true, true},
    {"oss_region", false, true},
    {"hf_token", true, true},
    {"hf_revision", false, true},
    {"hf_root", false, true},
    {"key_id", false, false},
    {"secret", true, false},
    {"url_style", false, false},
    {"use_ssl", false, false},
    {"verify_ssl", false, false},
    {"api_type", false, false},
    {"base_url", false, false},
    {"api_key", true, false},
    {"default_model", false, false},
    {"chat_path", false, false},
    {"request_options", false, false},
}};

bool MatchesCredentialSubstring(const string& key) {
  return StringUtil::Contains(key, "secret") || StringUtil::Contains(key, "password") ||
         StringUtil::Contains(key, "token");
}

}

bool ShouldRedactSecretKey(const string& key) {
  const auto lowered = ::hyleon::common::text::FoldAscii(key);
  for (const auto& rule : kSecretRedactionRules) {
    if (lowered == rule.name) {
      return rule.redact;
    }
  }
  return MatchesCredentialSubstring(lowered);
}

void StoreSecretValue(KeyValueSecret& secret, const Identifier& key, Value value) {
  secret.secret_map[key] = std::move(value);
  if (ShouldRedactSecretKey(key.GetIdentifierName())) {
    secret.redact_keys.insert(key);
  }
}

bool SecretTypeRegistered(SecretManager& secret_manager, const string& name) {
  return std::ranges::any_of(secret_manager.AllSecretTypes(),
                             [&name](const SecretType& type) { return type.name == name; });
}

const KeyValueSecret* AsKeyValueSecret(const SecretEntry* entry) {
  if (entry == nullptr) {
    return nullptr;
  }
  return dynamic_cast<const KeyValueSecret*>(entry->secret.get());
}

unique_ptr<SecretEntry> LookupKeyValueSecret(ClientContext& context, const string& scope,
                                             const string& type) {
  auto& secret_manager = SecretManager::Get(context);
  auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
  auto match = secret_manager.LookupSecret(transaction, scope, type);
  if (!match.HasMatch() || !match.secret_entry || !match.secret_entry->secret ||
      AsKeyValueSecret(match.secret_entry.get()) == nullptr) {
    return nullptr;
  }
  return std::move(match.secret_entry);
}

namespace {

unique_ptr<BaseSecret> CreateLanceSecretFromConfig([[maybe_unused]] ClientContext& context,
                                                   CreateSecretInput& input) {
  auto secret = make_uniq<KeyValueSecret>(input.scope, input.type, input.provider, input.name);

  for (auto& kv : input.options) {
    if (::hyleon::common::text::EqualFold(kv.first, "storage_options")) {
      continue;
    }
    if (kv.second.IsNull()) {
      continue;
    }
    StoreSecretValue(*secret, Identifier(kv.first), Value(kv.second.ToString()));
  }

  auto it = input.options.find("storage_options");
  if (it != input.options.end() && !it->second.IsNull()) {
    const auto& children = MapValue::GetChildren(it->second);
    for (const auto& child : children) {
      const auto& child_struct = StructValue::GetChildren(child);
      if (child_struct[0].IsNull() || child_struct[1].IsNull()) {
        continue;
      }
      auto key = child_struct[0].ToString();
      auto value = child_struct[1].ToString();
      if (key.empty()) {
        continue;
      }
      StoreSecretValue(*secret, Identifier(key), Value(std::move(value)));
    }
  }

  return secret;
}

vector<string> LanceSecretStorageOptionKeys() {
  vector<string> keys;
  for (const auto& rule : kSecretRedactionRules) {
    if (rule.lance_secret_option) {
      keys.emplace_back(rule.name);
    }
  }
  return keys;
}

}

void RegisterLanceSecrets(DatabaseInstance& instance) {
  auto& secret_manager = SecretManager::Get(instance);

  if (!SecretTypeRegistered(secret_manager, "lance")) {
    SecretType secret_type;
    secret_type.name = "lance";
    secret_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
    secret_type.default_provider = "config";
    secret_type.extension = "lance";
    secret_manager.RegisterSecretType(secret_type);
  }

  const auto storage_option_keys = LanceSecretStorageOptionKeys();

  auto register_provider = [&](const string& provider) {
    CreateSecretFunction fun;
    fun.secret_type = "lance";
    fun.provider = Identifier(provider);
    fun.function = CreateLanceSecretFromConfig;

    for (const auto& key : storage_option_keys) {
      fun.named_parameters[Identifier(key)] = LogicalType::VARCHAR;
    }

    fun.named_parameters["storage_options"] =
        LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);

    secret_manager.RegisterSecretFunction(std::move(fun), OnCreateConflict::REPLACE_ON_CONFLICT);
  };

  register_provider("config");

  register_provider("credential_chain");
  register_provider("env");
}

}
