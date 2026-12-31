#pragma once

#include "duckdb.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

namespace hyleon::storage {
using namespace ::duckdb;

void RegisterLanceSecrets(DatabaseInstance& instance);

bool ShouldRedactSecretKey(const string& key);

void StoreSecretValue(KeyValueSecret& secret, const Identifier& key, Value value);

bool SecretTypeRegistered(SecretManager& secret_manager, const string& name);

const KeyValueSecret* AsKeyValueSecret(const SecretEntry* entry);

unique_ptr<SecretEntry> LookupKeyValueSecret(ClientContext& context, const string& scope,
                                             const string& type);

}
