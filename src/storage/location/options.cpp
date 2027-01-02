#include "hyleon/storage/catalog/table_entry.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"
#include "hyleon/storage/lance_metadata.hpp"
#include "hyleon/storage/lance_storage.hpp"
#include "hyleon/storage/location/dataset_name.hpp"
#include "hyleon/storage/location/secrets.hpp"
#include "hyleon/storage/location/uri_scheme.hpp"
#include "hyleon/storage/sql/session_state.hpp"
#include "storage/location/detail/location_options.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/bool_text.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/storage/io/storage_path.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

using namespace ::duckdb;

namespace hyleon::storage {

using namespace hyleon::storage;

string LanceLocationSecretType(const string& resolved_location) {
  return LanceUriHasS3Scheme(resolved_location) ? "s3" : string();
}

string LanceNormalizeS3Scheme(const string& path) {
  const auto scheme = ::hyleon::common::UriSchemeOf(path);
  if (!::hyleon::common::EqualFold(scheme, "s3a") && !::hyleon::common::EqualFold(scheme, "s3n")) {
    return path;
  }
  return "s3://" + path.substr(scheme.size() + ::hyleon::common::kUriSchemeSeparator.size());
}

string LanceS3Bucket(const string& location) {
  static const string prefix = "s3://";
  if (!LanceUriHasS3Scheme(location)) {
    return {};
  }
  auto rest = location.substr(prefix.size());
  auto separator = rest.find('/');
  return separator == string::npos ? rest : rest.substr(0, separator);
}

namespace {

bool SplitLanceEndpoint(const string& endpoint, ::hyleon::common::UriParts& out) {
  return ::hyleon::common::UriSplit(endpoint, out) && !out.authority.empty();
}

}
string LanceEndpointWithBucket(const string& endpoint, const string& bucket) {
  ::hyleon::common::UriParts parts;
  if (bucket.empty() || !SplitLanceEndpoint(endpoint, parts)) {
    return endpoint;
  }
  if (::hyleon::common::StartsWithFold(parts.authority, bucket + ".")) {
    return endpoint;
  }
  string scheme = parts.scheme;
  if (scheme.empty()) {
    scheme = "https";
  }
  const string host = bucket + "." + parts.authority;
  return scheme + "://" + host + parts.remainder;
}

string LanceEndpointWithoutBucket(const string& endpoint, const string& bucket) {
  ::hyleon::common::UriParts parts;
  if (bucket.empty() || !SplitLanceEndpoint(endpoint, parts)) {
    return endpoint;
  }
  if (!::hyleon::common::StartsWithFold(parts.authority, bucket + ".")) {
    return endpoint;
  }
  parts.authority = parts.authority.substr(bucket.size() + 1);
  if (parts.scheme.empty()) {
    return parts.authority + parts.remainder;
  }
  return ::hyleon::common::UriOrigin(parts) + parts.remainder;
}

string LanceDirectoryNamespaceDatasetUri(const LanceNamespaceTableConfig& cfg) {
  if (!cfg.display_uri.empty()) {
    return LanceNormalizeS3Scheme(cfg.display_uri);
  }

  const auto child = IsLanceDatasetDirectoryName(cfg.table_id)
                         ? cfg.table_id
                         : LanceDatasetDirectoryName(cfg.table_id);
  return LanceNormalizeS3Scheme(hyleon::storage::JoinStoragePath(cfg.root, child));
}

bool IsLanceNamespaceServiceLocation(const string& uri) {
  return ::hyleon::common::UriIsHttpScheme(uri);
}

namespace {

string SecretValueToString(const Value& value) {
  if (value.IsNull()) {
    return "";
  }
  return value.ToString();
}

LanceStorageOptions LanceReadStorageOptionsFromSecrets(ClientContext& context, const string& path) {
  LanceStorageOptions options;
  const auto secret_entry = LookupKeyValueSecret(context, path, "lance");
  const auto* kv_secret = AsKeyValueSecret(secret_entry.get());
  if (kv_secret == nullptr) {
    return options;
  }

  for (const auto& kv : kv_secret->secret_map) {
    if (kv.second.IsNull()) {
      continue;
    }
    options.keys.push_back(kv.first.GetIdentifierName());
    options.values.push_back(kv.second.ToString());
  }
  return options;
}

void FillLanceNamespaceAuthFromSecrets(ClientContext& context, const string& endpoint,
                                       string& out_bearer_token, string& out_api_key) {
  out_bearer_token.clear();
  out_api_key.clear();

  const auto secret_entry = LookupKeyValueSecret(context, endpoint, "lance_namespace");
  const auto* kv_secret = AsKeyValueSecret(secret_entry.get());
  if (kv_secret == nullptr) {
    return;
  }

  out_bearer_token = SecretValueToString(kv_secret->TryGetValue("token"));
  if (out_bearer_token.empty()) {
    out_bearer_token = SecretValueToString(kv_secret->TryGetValue("bearer_token"));
  }
  out_api_key = SecretValueToString(kv_secret->TryGetValue("api_key"));
}

void ApplyAuthOverrideValue(const Value& value, string& out) {
  if (value.IsNull()) {
    return;
  }
  auto s = value.DefaultCastAs(LogicalType::VARCHAR).GetValue<string>();
  if (!s.empty()) {
    out = std::move(s);
  }
}

}
namespace {

std::string_view OptionName(const string& name) {
  return name;
}

std::string_view OptionName(const Identifier& name) {
  return name.GetIdentifierName();
}

void ApplyLanceNamespaceAuthOverride(std::string_view name, const Value& value,
                                     string& out_bearer_token, string& out_api_key) {
  if (::hyleon::common::EqualFold(name, "token") ||
      ::hyleon::common::EqualFold(name, "bearer_token")) {
    ApplyAuthOverrideValue(value, out_bearer_token);
  } else if (::hyleon::common::EqualFold(name, "api_key")) {
    ApplyAuthOverrideValue(value, out_api_key);
  }
}

template <class OPTIONS>
void ApplyLanceNamespaceAuthOverrides(const OPTIONS& options, string& out_bearer_token,
                                      string& out_api_key) {
  for (const auto& option : options) {
    ApplyLanceNamespaceAuthOverride(OptionName(option.first), option.second, out_bearer_token,
                                    out_api_key);
  }
}

template <class OPTIONS>
void ResolveLanceNamespaceAuthFromOptions(ClientContext& context, const string& endpoint,
                                          const OPTIONS& options, string& out_bearer_token,
                                          string& out_api_key) {
  FillLanceNamespaceAuthFromSecrets(context, endpoint, out_bearer_token, out_api_key);
  ApplyLanceNamespaceAuthOverrides(options, out_bearer_token, out_api_key);
}

}
void ResolveLanceNamespaceAuthOverrides(const unordered_map<string, Value>& options,
                                        string& out_bearer_token, string& out_api_key) {
  ApplyLanceNamespaceAuthOverrides(options, out_bearer_token, out_api_key);
}

void ResolveLanceNamespaceAuth(ClientContext& context, const string& endpoint,
                               const unordered_map<string, Value>& options,
                               string& out_bearer_token, string& out_api_key) {
  ResolveLanceNamespaceAuthFromOptions(context, endpoint, options, out_bearer_token, out_api_key);
}

void ResolveLanceNamespaceAuth(ClientContext& context, const string& endpoint,
                               const named_argument_map_t& options, string& out_bearer_token,
                               string& out_api_key) {
  ResolveLanceNamespaceAuthFromOptions(context, endpoint, options, out_bearer_token, out_api_key);
}

namespace {

bool TryParseLanceListingBool(const string& text, bool& out_value) {
  const std::optional<bool> parsed = ::hyleon::common::ParseBoolTextOption(text);
  if (!parsed.has_value()) {
    return false;
  }
  out_value = *parsed;
  return true;
}

}

void NormalizeLanceObjectStoreEndpoint(LanceStorageOptions& options, const string& location) {
  auto bucket = LanceS3Bucket(LanceNormalizeS3Scheme(location));
  if (bucket.empty()) {
    return;
  }
  bool virtual_hosted = false;
  idx_t endpoint_index = DConstants::INVALID_INDEX;
  for (idx_t i = 0; i < options.keys.size(); i++) {
    auto name = ::hyleon::common::FoldAscii(options.keys[i]);
    if (name == "endpoint" ||
        (name == "aws_endpoint" && endpoint_index == DConstants::INVALID_INDEX)) {
      endpoint_index = i;
    } else if (name == "virtual_hosted_style_request" ||
               name == "aws_virtual_hosted_style_request") {
      bool flag = false;
      if (TryParseLanceListingBool(options.values[i], flag)) {
        virtual_hosted = flag;
      }
    }
  }
  if (!virtual_hosted || endpoint_index == DConstants::INVALID_INDEX) {
    return;
  }
  options.values[endpoint_index] = LanceEndpointWithBucket(options.values[endpoint_index], bucket);
}

string LanceNormalizeObjectOpenScheme(const string& path) {
  auto normalized = LanceNormalizeS3Scheme(path);
  static const string kTosPrefix = "tos://";
  if (StringUtil::StartsWith(normalized, kTosPrefix)) {
    return "s3://" + normalized.substr(kTosPrefix.size());
  }
  return normalized;
}

class LanceTableStorageOptionsBuilder {
public:
  LanceTableStorageOptionsBuilder(ClientContext& context, const LanceTableEntry& table)
      : context(&context), table(&table) {}

  LanceResolvedStorageOptions Resolve() {
    if (table->RegistryStore() != nullptr && table->RegistryTableId() > 0) {
      (void)LanceEnsureTransactionSnapshot(*context, table->catalog, *table->RegistryStore());
    }
    if (!table->IsNamespaceBacked()) {
      auto options = LanceResolvedStorageOptions(*context, table->DatasetUri());
      LanceAppendTableSnapshotOptions(*context, *table, options.keys_, options.values_);
      return options;
    }
    const auto& cfg = table->NamespaceConfig();
    if (cfg.IsDirectory()) {
      const string uri = LanceDirectoryNamespaceDatasetUri(cfg);
      return WithDisplayUri(
          LanceResolvedStorageOptions::Built(uri, cfg.option_keys, cfg.option_values), uri);
    }
    const LanceNamespaceTarget target = ResolveLanceNamespaceTarget(*context, cfg.endpoint_options);
    LanceNamespaceTableDescription description;
    if (!TryLanceNamespaceDescribeTable(*context, target, cfg.table_id, description)) {
      ThrowLanceNamespaceDescribeTable(description.error);
    }
    const string display_uri = description.location.empty()
                                   ? (cfg.endpoint_options.endpoint + "/" + cfg.table_id)
                                   : description.location;
    if (!description.option_keys.empty()) {
      return WithDisplayUri(
          LanceResolvedStorageOptions::Built(LanceNormalizeS3Scheme(description.location),
                                             std::move(description.option_keys),
                                             std::move(description.option_values)),
          display_uri);
    }
    return WithDisplayUri(LanceResolvedStorageOptions(*context, description.location), display_uri);
  }

private:
  static LanceResolvedStorageOptions WithDisplayUri(LanceResolvedStorageOptions options,
                                                    const string& display_uri) {
    options.display_uri_ = display_uri;
    return options;
  }

  ClientContext* context;
  const LanceTableEntry* table;
};

LanceResolvedStorageOptions::LanceResolvedStorageOptions(ClientContext& context, const string& path)
    : open_path_(LanceNormalizeObjectOpenScheme(path)), display_uri_(path) {
  auto options = LanceReadStorageOptionsFromSecrets(context, open_path_);
  NormalizeLanceObjectStoreEndpoint(options, open_path_);
  keys_ = std::move(options.keys);
  values_ = std::move(options.values);
}

LanceResolvedStorageOptions LanceResolvedStorageOptions::Built(string open_path,
                                                               vector<string> keys,
                                                               vector<string> values) {
  LanceResolvedStorageOptions options;
  options.open_path_ = std::move(open_path);
  options.keys_ = std::move(keys);
  options.values_ = std::move(values);
  return options;
}

LanceResolvedStorageOptions LanceResolvedStorageOptions::ForTable(ClientContext& context,
                                                                  const LanceTableEntry& table) {
  return LanceTableStorageOptionsBuilder(context, table).Resolve();
}

namespace {

string EscapeLanceIdentityPart(const string& part) {
  string escaped;
  escaped.reserve(part.size());
  for (const char character : part) {
    if (character == '%') {
      escaped += "%25";
    } else if (character == '|') {
      escaped += "%7C";
    } else if (character == '=') {
      escaped += "%3D";
    } else {
      escaped.push_back(character);
    }
  }
  return escaped;
}

}

string LanceObjectLocation::Identity() const {
  string identity = EscapeLanceIdentityPart(uri);
  for (idx_t index = 0; index < keys.size() && index < values.size(); index++) {
    if (ShouldRedactSecretKey(keys[index])) {
      continue;
    }
    identity +=
        "|" + EscapeLanceIdentityPart(keys[index]) + "=" + EscapeLanceIdentityPart(values[index]);
  }
  return identity;
}

struct LanceListingParameter {
  const char* lance_name;
  const char* duckdb_name;
};

static const std::array<LanceListingParameter, 10> kLanceListingParameters = {{
    {"access_key_id", "key_id"},
    {"aws_access_key_id", "key_id"},
    {"secret_access_key", "secret"},
    {"aws_secret_access_key", "secret"},
    {"session_token", "session_token"},
    {"aws_session_token", "session_token"},
    {"region", "region"},
    {"aws_region", "region"},
    {"endpoint", "endpoint"},
    {"aws_endpoint", "endpoint"},
}};

namespace {

void SetLanceListingParameter(identifier_map_t<Value>& parameters, const string& name, Value value,
                              bool only_if_absent) {
  if (only_if_absent) {
    parameters.emplace(Identifier(name), std::move(value));
  } else {
    parameters[Identifier(name)] = std::move(value);
  }
}

identifier_map_t<Value> TranslateLanceListingParameters(const LanceStorageOptions& options,
                                                        const string& bucket) {
  identifier_map_t<Value> parameters;
  for (idx_t i = 0; i < options.keys.size(); i++) {
    auto name = ::hyleon::common::FoldAscii(options.keys[i]);
    const auto& value = options.values[i];
    auto alias = StringUtil::StartsWith(name, "aws_");

    bool translated = false;
    for (const auto& parameter : kLanceListingParameters) {
      if (name != parameter.lance_name) {
        continue;
      }
      SetLanceListingParameter(parameters, parameter.duckdb_name, Value(value), alias);
      translated = true;
      break;
    }
    if (translated) {
      continue;
    }

    bool flag = false;
    if (!TryParseLanceListingBool(value, flag)) {
      continue;
    }
    if (name == "virtual_hosted_style_request" || name == "aws_virtual_hosted_style_request") {
      SetLanceListingParameter(parameters, "url_style", Value(flag ? "vhost" : "path"), alias);
    } else if (name == "allow_http" && flag) {
      SetLanceListingParameter(parameters, "use_ssl", Value::BOOLEAN(false), false);
    } else if (name == "allow_invalid_certificates" && flag) {
      SetLanceListingParameter(parameters, "verify_ssl", Value::BOOLEAN(false), false);
    }
  }

  if (!parameters.empty() && parameters.find(Identifier("url_style")) == parameters.end()) {
    parameters[Identifier("url_style")] = Value("path");
  }
  auto endpoint = parameters.find(Identifier("endpoint"));
  if (endpoint != parameters.end() && !endpoint->second.IsNull()) {
    endpoint->second = Value(LanceEndpointWithoutBucket(endpoint->second.ToString(), bucket));
  }
  return parameters;
}

string LanceBucketScope(const string& location) {
  if (!LanceUriHasS3Scheme(location)) {
    return {};
  }
  const auto bucket_end = location.find('/', 5);
  if (bucket_end == string::npos) {
    return location + "/";
  }
  return location.substr(0, bucket_end + 1);
}

unique_ptr<KeyValueSecret> BuildLanceFileSystemSecret(ClientContext& context,
                                                      const string& location,
                                                      const LanceStorageOptions& lance_options,
                                                      const string& name) {
  auto& secret_manager = SecretManager::Get(context);
  auto secret_type = LanceLocationSecretType(location);
  if (secret_type.empty() || !SecretTypeRegistered(secret_manager, secret_type)) {
    return nullptr;
  }
  auto parameters = TranslateLanceListingParameters(lance_options, LanceS3Bucket(location));
  if (parameters.empty()) {
    return nullptr;
  }
  vector<string> scope;
  const auto bucket_scope = LanceBucketScope(location);
  if (!bucket_scope.empty()) {
    scope.push_back(bucket_scope);
  }
  scope.push_back(location);
  auto secret = make_uniq<KeyValueSecret>(std::move(scope), Identifier(secret_type), "config",
                                          Identifier(name));
  for (auto& parameter : parameters) {
    StoreSecretValue(*secret, parameter.first, std::move(parameter.second));
  }
  return secret;
}

}
void RegisterLanceLocationCredentials(ClientContext& context, const string& location) {
  auto resolved_location = LanceNormalizeObjectOpenScheme(location);
  if (LanceLocationSecretType(resolved_location).empty()) {
    return;
  }
  string open_location;
  auto options = LanceLocationStorageOptions(context, resolved_location, open_location);
  auto secret = BuildLanceFileSystemSecret(context, open_location, options, "lance_location");
  if (secret == nullptr) {
    return;
  }
  (void)SecretManager::Get(context).RegisterSecret(
      CatalogTransaction::GetSystemCatalogTransaction(context), std::move(secret),
      OnCreateConflict::REPLACE_ON_CONFLICT, SecretPersistType::TRANSACTION);
}

namespace {}
void RegisterLanceDeploymentCredentials(ClientContext& context, const string& catalog_name,
                                        const string& location) {
  auto resolved_location = LanceNormalizeObjectOpenScheme(location);
  auto secret_type = LanceLocationSecretType(resolved_location);
  if (secret_type.empty()) {
    return;
  }
  auto& secret_manager = SecretManager::Get(context);
  if (!SecretTypeRegistered(secret_manager, secret_type)) {
    return;
  }
  auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
  string open_location;
  auto file_system_options = LanceLocationStorageOptions(context, resolved_location, open_location);
  if (auto secret = BuildLanceFileSystemSecret(context, open_location, file_system_options,
                                               "hyleon_file_system_" + catalog_name)) {
    (void)secret_manager.RegisterSecret(transaction, std::move(secret),
                                        OnCreateConflict::REPLACE_ON_CONFLICT,
                                        SecretPersistType::DEFAULT);
  }
}

void BuildStorageOptionPointerArrays(const vector<string>& option_keys,
                                     const vector<string>& option_values,
                                     vector<const char*>& out_key_ptrs,
                                     vector<const char*>& out_value_ptrs) {
  if (option_keys.size() != option_values.size()) {
    throw InternalException("Storage option keys/values size mismatch for Lance");
  }
  out_key_ptrs = LanceStringPointerArray(option_keys);
  out_value_ptrs = LanceStringPointerArray(option_values);
}

bool TryLanceNamespaceListTables([[maybe_unused]] ClientContext& context,
                                 const LanceNamespaceTarget& target, const string& namespace_id,
                                 vector<string>& out_tables, string& out_error) {
  out_tables.clear();
  out_error.clear();

  LanceNamespaceAuthPointers const auth_pointers(target.bearer_token, target.api_key,
                                                 target.delimiter, target.headers_tsv);

  const auto* ptr = lance_namespace_list_tables(
      target.endpoint.c_str(), namespace_id.c_str(), auth_pointers.BearerToken(),
      auth_pointers.ApiKey(), auth_pointers.Delimiter(), auth_pointers.HeadersTsv());
  if (ptr == nullptr) {
    out_error = LanceErrorText(LanceConsumeLastError());
    return false;
  }
  out_tables = LanceSplitFfiLines(ptr);
  return true;
}

namespace {

void ParseStorageOptionsTsv(const char* ptr, vector<string>& out_keys, vector<string>& out_values) {
  out_keys.clear();
  out_values.clear();
  for (auto& row : LanceParseFfiTsvRows(ptr)) {
    out_keys.push_back(std::move(row.first));
    out_values.push_back(std::move(row.second));
  }
}

using LanceNamespaceTableCall = int32_t (*)(const char*, const char*, const char*, const char*,
                                            const char*, const char*, char**, char**);

bool TryLanceNamespaceTableCall(const LanceNamespaceTarget& target, const string& table_id,
                                LanceNamespaceTableCall call, LanceNamespaceTableDescription& out) {
  out = {};

  LanceNamespaceAuthPointers const auth_pointers(target.bearer_token, target.api_key,
                                                 target.delimiter, target.headers_tsv);

  char* location_ptr = nullptr;
  char* options_ptr = nullptr;
  auto rc = call(target.endpoint.c_str(), table_id.c_str(), auth_pointers.BearerToken(),
                 auth_pointers.ApiKey(), auth_pointers.Delimiter(), auth_pointers.HeadersTsv(),
                 &location_ptr, &options_ptr);
  if (rc != 0) {
    out.error = LanceErrorRawText(LanceConsumeLastError());
    return false;
  }
  out.location = LanceTakeFfiString(location_ptr);
  ParseStorageOptionsTsv(options_ptr, out.option_keys, out.option_values);
  return true;
}

}
bool TryLanceNamespaceDescribeTable(ClientContext& context, const LanceNamespaceTarget& target,
                                    const string& table_id, LanceNamespaceTableDescription& out) {
  (void)context;
  return TryLanceNamespaceTableCall(target, table_id, lance_namespace_describe_table, out);
}

bool TryLanceNamespaceCreateEmptyTable(ClientContext& context, const LanceNamespaceTarget& target,
                                       const string& table_id,
                                       LanceNamespaceTableDescription& out) {
  (void)context;
  return TryLanceNamespaceTableCall(target, table_id, lance_namespace_create_empty_table, out);
}

bool TryLanceNamespaceDropTable(ClientContext& context, const LanceNamespaceTarget& target,
                                const string& table_id, string& out_error) {
  (void)context;
  out_error.clear();

  LanceNamespaceAuthPointers const auth_pointers(target.bearer_token, target.api_key,
                                                 target.delimiter, target.headers_tsv);

  auto rc = lance_namespace_drop_table(target.endpoint.c_str(), table_id.c_str(),
                                       auth_pointers.BearerToken(), auth_pointers.ApiKey(),
                                       auth_pointers.Delimiter(), auth_pointers.HeadersTsv());
  if (rc != 0) {
    out_error = LanceErrorText(LanceConsumeLastError());
    return false;
  }
  return true;
}

void ThrowLanceNamespaceCreateTable(const LanceNamespaceTableDescription& description) {
  if (description.error.empty()) {
    throw IOException("Failed to create Lance table via namespace: empty location");
  }
  throw IOException("Failed to create Lance table via namespace: " +
                    LanceErrorText(description.error));
}

void ThrowLanceNamespaceDropTable(const string& error) {
  throw IOException("Failed to drop Lance table via namespace: " + LanceErrorText(error));
}

void ThrowLanceNamespaceDescribeTable(const string& error) {
  throw IOException("Failed to describe Lance table via namespace: " + LanceErrorText(error));
}

bool TryLanceDirNamespaceListTables(ClientContext& context, const string& root,
                                    vector<string>& out_tables, string& out_error) {
  out_tables.clear();
  out_error.clear();

  const LanceResolvedStorageOptions resolved(context, root);
  LanceStorageOptionPointers option_pointers(resolved.Keys(), resolved.Values());

  const auto* ptr =
      lance_dir_namespace_list_tables(resolved.OpenPath().c_str(), option_pointers.Keys(),
                                      option_pointers.Values(), option_pointers.Count());
  if (ptr == nullptr) {
    out_error = LanceErrorText(LanceConsumeLastError());
    return false;
  }

  out_tables = LanceSplitFfiLines(ptr);
  return true;
}

LanceDatasetHandle LanceOpenDatasetInNamespace(ClientContext& context,
                                               const LanceNamespaceTarget& target,
                                               const string& table_id, string& out_table_uri) {
  out_table_uri.clear();
  auto* session = LanceGetSessionHandle(context);
  LanceNamespaceAuthPointers const auth_pointers(target.bearer_token, target.api_key,
                                                 target.delimiter, target.headers_tsv);

  char* uri_ptr = nullptr;
  auto* dataset = lance_open_dataset_in_namespace_with_session(
      target.endpoint.c_str(), table_id.c_str(), auth_pointers.BearerToken(),
      auth_pointers.ApiKey(), auth_pointers.Delimiter(), auth_pointers.HeadersTsv(), session,
      &uri_ptr);
  out_table_uri = LanceTakeFfiString(uri_ptr);
  return LanceDatasetHandle::Adopt(dataset, out_table_uri);
}

namespace {

LanceDatasetHandle OpenDirNamespaceDataset(void* session, const string& root,
                                           const string& table_id,
                                           const vector<string>& option_keys,
                                           const vector<string>& option_values,
                                           string& out_table_uri) {
  out_table_uri.clear();
  LanceStorageOptionPointers option_pointers(option_keys, option_values);

  char* uri_ptr = nullptr;
  auto* dataset = session == nullptr
                      ? lance_open_dataset_in_dir_namespace(
                            root.c_str(), table_id.c_str(), option_pointers.Keys(),
                            option_pointers.Values(), option_pointers.Count(), &uri_ptr)
                      : lance_open_dataset_in_dir_namespace_with_session(
                            root.c_str(), table_id.c_str(), option_pointers.Keys(),
                            option_pointers.Values(), option_pointers.Count(), session, &uri_ptr);
  out_table_uri = LanceTakeFfiString(uri_ptr);
  return LanceDatasetHandle::Adopt(dataset, out_table_uri);
}

}
LanceDatasetHandle LanceOpenDatasetInDirNamespace(ClientContext& context, const string& root,
                                                  const string& table_id,
                                                  const vector<string>& option_keys,
                                                  const vector<string>& option_values,
                                                  string& out_table_uri) {
  return OpenDirNamespaceDataset(LanceGetSessionHandle(context), root, table_id, option_keys,
                                 option_values, out_table_uri);
}

LanceDatasetHandle LanceOpenDatasetInDirNamespaceWithoutSession(const string& root,
                                                                const string& table_id,
                                                                const vector<string>& option_keys,
                                                                const vector<string>& option_values,
                                                                string& out_table_uri) {
  return OpenDirNamespaceDataset(nullptr, root, table_id, option_keys, option_values,
                                 out_table_uri);
}

LanceNamespaceTarget ResolveLanceNamespaceTarget(ClientContext& context,
                                                 const LanceNamespaceEndpointOptions& options) {
  LanceNamespaceTarget target;
  target.endpoint = options.endpoint;
  target.delimiter = options.delimiter;
  target.headers_tsv = options.headers_tsv;
  ResolveLanceNamespaceAuth(
      context, options.endpoint,
      BuildNamespaceAuthOverrideOptions(options.bearer_token_override, options.api_key_override),
      target.bearer_token, target.api_key);
  return target;
}

unordered_map<string, Value> BuildNamespaceAuthOverrideOptions(const string& bearer_token_override,
                                                               const string& api_key_override) {
  unordered_map<string, Value> options;
  if (!bearer_token_override.empty()) {
    options["bearer_token"] = Value(bearer_token_override);
  }
  if (!api_key_override.empty()) {
    options["api_key"] = Value(api_key_override);
  }
  return options;
}

}
