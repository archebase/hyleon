#include "duckdb.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/location/secrets.hpp"
#include "hyleon/testing/plan_fixture.hpp"
#include "hyleon/testing/test_helpers.hpp"

#include <array>
#include <cstddef>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace hyleon::storage;
using namespace ::hyleon::testing;

namespace {

using ::hyleon::testing::PlanFixture;
using ::hyleon::testing::RequireNoError;
using ::hyleon::testing::SqlLiteral;

constexpr std::array<const char*, 8> kCredentialKeysWithoutSubstringMatch = {
    "service_account_key",
    "application_credentials",
    "google_application_credentials",
    "google_service_account_key",
    "account_key",
    "sas_key",
    "azure_storage_account_key",
    "azure_storage_sas_key",
};

constexpr std::array<const char*, 13> kCredentialKeysWithSubstringMatch = {
    "secret_access_key",
    "session_token",
    "aws_secret_access_key",
    "aws_session_token",
    "google_storage_token",
    "sas_token",
    "bearer_token",
    "azure_client_secret",
    "azure_storage_sas_token",
    "azure_storage_token",
    "azure_federated_token_file",
    "oss_secret_access_key",
    "hf_token",
};

constexpr std::array<const char*, 6> kPlainKeys = {
    "region", "endpoint", "allow_http", "virtual_hosted_style_request", "azure_endpoint", "hf_root",
};

std::map<std::string, std::string> ReadSecret(duckdb::Connection& connection,
                                              const std::string& name) {
  auto result = connection.Query("SELECT secret_string FROM duckdb_secrets() WHERE name = " +
                                 SqlLiteral(name));
  RequireNoError(*result, "reading duckdb_secrets() failed");
  REQUIRE((result->RowCount() == 1));
  const auto text = result->Collection().GetValue(0, 0).GetValue<std::string>();

  std::map<std::string, std::string> fields;
  size_t start = 0;
  while (start <= text.size()) {
    auto end = text.find(';', start);
    if (end == std::string::npos) {
      end = text.size();
    }
    const auto entry = text.substr(start, end - start);
    const auto separator = entry.find('=');
    if (separator == std::string::npos) {
      fields[entry] = std::string();
    } else {
      fields[entry.substr(0, separator)] = entry.substr(separator + 1);
    }
    start = end + 1;
  }
  return fields;
}

std::string SecretValue(const std::string& key) {
  return "value-of-" + key;
}

void AppendSecretOption(std::string& statement, const std::string& key) {
  statement += ", " + key + " " + SqlLiteral(SecretValue(key));
}

}

TEST_CASE("a Lance secret redacts every credential option", "[secret_redaction]") {
  PlanFixture fixture("secret_redaction_lance");
  auto& db = fixture.Db();

  auto statement = std::string("CREATE SECRET lance_redaction (TYPE lance, PROVIDER config");
  for (const auto* key : kCredentialKeysWithoutSubstringMatch) {
    AppendSecretOption(statement, key);
  }
  for (const auto* key : kCredentialKeysWithSubstringMatch) {
    AppendSecretOption(statement, key);
  }
  for (const auto* key : kPlainKeys) {
    AppendSecretOption(statement, key);
  }
  statement += ")";
  Execute(db, statement);

  const auto fields = ReadSecret(db, "lance_redaction");
  for (const auto* key : kCredentialKeysWithoutSubstringMatch) {
    INFO("key: " << key);
    REQUIRE((fields.at(key) == "redacted"));
  }
  for (const auto* key : kCredentialKeysWithSubstringMatch) {
    INFO("key: " << key);
    REQUIRE((fields.at(key) == "redacted"));
  }
  for (const auto* key : kPlainKeys) {
    INFO("key: " << key);
    REQUIRE((fields.at(key) == SecretValue(key)));
  }
}

TEST_CASE("a secret redaction rule covers the listing and aws key names", "[secret_redaction]") {
  for (const auto* key :
       {"secret", "session_token", "aws_secret_access_key", "aws_session_token", "api_key"}) {
    INFO("key: " << key);
    REQUIRE(hyleon::storage::ShouldRedactSecretKey(key));
  }
  for (const auto* key :
       {"key_id", "region", "endpoint", "url_style", "use_ssl", "verify_ssl", "aws_access_key_id",
        "aws_region", "aws_endpoint", "aws_virtual_hosted_style_request"}) {
    INFO("key: " << key);
    REQUIRE_FALSE(hyleon::storage::ShouldRedactSecretKey(key));
  }
}

TEST_CASE("every lance secret provider exposes the storage options and nothing rule-only",
          "[secret_redaction]") {
  PlanFixture fixture("secret_storage_option_parameters");
  auto& manager = duckdb::SecretManager::Get(*fixture.Database().instance);

  const auto functions = manager.AllSecretFunctions();
  size_t lance_provider_count = 0;
  for (const auto& function : functions) {
    if (function.secret_type != "lance") {
      continue;
    }
    lance_provider_count++;
    for (const auto* key : {"access_key_id", "endpoint", "aws_sse_kms_key_id", "hf_token",
                            "azure_federated_token_file", "s3_express"}) {
      INFO("provider: " << function.provider.GetIdentifierName() << " key: " << key);
      REQUIRE((function.named_parameters.contains(duckdb::Identifier(key))));
    }
    for (const auto* key : {"url_style", "key_id", "api_key", "request_options"}) {
      INFO("provider: " << function.provider.GetIdentifierName() << " key: " << key);
      REQUIRE((!function.named_parameters.contains(duckdb::Identifier(key))));
    }
  }
  REQUIRE((lance_provider_count == 3));
}

TEST_CASE("an AI provider secret redacts its API key", "[secret_redaction]") {
  PlanFixture fixture("secret_redaction_ai");
  auto& db = fixture.Db();

  Execute(db,
          "CREATE SECRET ai_redaction (TYPE ai_provider, api_type 'openai', base_url "
          "'http://localhost:1/v1', api_key 'sk-redaction-test', default_model 'mock')");

  const auto fields = ReadSecret(db, "ai_redaction");
  REQUIRE((fields.at("api_key") == "redacted"));
  REQUIRE((fields.at("base_url") == "http://localhost:1/v1"));
  REQUIRE((fields.at("default_model") == "mock"));
}

TEST_CASE("a registered secret type is told apart from one that never registered",
          "[secret_redaction]") {
  PlanFixture fixture("secret_type_registered");
  auto& manager = duckdb::SecretManager::Get(*fixture.Database().instance);

  REQUIRE(hyleon::storage::SecretTypeRegistered(manager, "lance"));
  REQUIRE(hyleon::storage::SecretTypeRegistered(manager, "ai_provider"));
  REQUIRE_FALSE(hyleon::storage::SecretTypeRegistered(manager, "no_such_secret_type"));
}

TEST_CASE("an object location identity drops every key the redaction rules call a secret",
          "[secret_redaction]") {
  hyleon::storage::LanceObjectLocation location;
  location.uri = "s3://lake/prefix";
  for (const auto* key : kCredentialKeysWithSubstringMatch) {
    location.keys.emplace_back(key);
    location.values.push_back(SecretValue(key));
  }
  for (const auto* key : kCredentialKeysWithoutSubstringMatch) {
    location.keys.emplace_back(key);
    location.values.push_back(SecretValue(key));
  }
  for (const auto* key : kPlainKeys) {
    location.keys.emplace_back(key);
    location.values.push_back(SecretValue(key));
  }

  const std::string identity = location.Identity();
  for (const auto* key : kCredentialKeysWithSubstringMatch) {
    INFO("key: " << key);
    REQUIRE((identity.find(SecretValue(key)) == std::string::npos));
  }
  for (const auto* key : kCredentialKeysWithoutSubstringMatch) {
    INFO("key: " << key);
    REQUIRE((identity.find(SecretValue(key)) == std::string::npos));
  }
  for (const auto* key : kPlainKeys) {
    INFO("key: " << key);
    REQUIRE((identity.find(std::string(key) + "=" + SecretValue(key)) != std::string::npos));
  }
}

TEST_CASE("an object location identity keeps delimiters inside parts distinct",
          "[secret_redaction]") {
  hyleon::storage::LanceObjectLocation first;
  first.uri = "/tmp/a";
  first.keys = {"b|x"};
  first.values = {"y"};
  hyleon::storage::LanceObjectLocation second;
  second.uri = "/tmp/a|b";
  second.keys = {"x"};
  second.values = {"y"};
  REQUIRE((first.Identity() != second.Identity()));

  hyleon::storage::LanceObjectLocation value_collision;
  value_collision.uri = "s3://bucket/prefix";
  value_collision.keys = {"x"};
  value_collision.values = {"y|z=w"};
  hyleon::storage::LanceObjectLocation option_collision;
  option_collision.uri = "s3://bucket/prefix";
  option_collision.keys = {"x", "z"};
  option_collision.values = {"y", "w"};
  REQUIRE((value_collision.Identity() != option_collision.Identity()));
}

TEST_CASE("a stored secret value is redacted exactly when the redaction rule says so",
          "[secret_redaction]") {
  duckdb::KeyValueSecret secret({"scope"}, duckdb::Identifier("lance"),
                                duckdb::Identifier("config"), duckdb::Identifier("stored"));
  std::vector<std::pair<const char*, bool>> keys;
  keys.reserve(kCredentialKeysWithoutSubstringMatch.size() +
               kCredentialKeysWithSubstringMatch.size() + kPlainKeys.size());
  for (const auto* key : kCredentialKeysWithoutSubstringMatch) {
    keys.emplace_back(key, true);
  }
  for (const auto* key : kCredentialKeysWithSubstringMatch) {
    keys.emplace_back(key, true);
  }
  for (const auto* key : kPlainKeys) {
    keys.emplace_back(key, false);
  }
  for (const auto& entry : keys) {
    ::hyleon::storage::StoreSecretValue(secret, duckdb::Identifier(entry.first),
                                        duckdb::Value(SecretValue(entry.first)));
  }
  for (const auto& entry : keys) {
    INFO("key: " << entry.first);
    REQUIRE((secret.redact_keys.contains(duckdb::Identifier(entry.first)) == entry.second));
    REQUIRE((secret.secret_map.at(duckdb::Identifier(entry.first)).GetValue<std::string>() ==
             SecretValue(entry.first)));
  }
}
