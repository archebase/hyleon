#include "lance_common.hpp"
#include "lance_dataset_name.hpp"
#include "lance_metadata_store.hpp"

#include <algorithm>

#include "../auth/access_control.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/arrow/arrow_wrapper.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "exception_classify.hpp"
#include "httplib.hpp"
#include "json_support.hpp"
#include "lance_arrow_compat.hpp"
#include "lance_ffi.hpp"
#include "lance_filter_ir.hpp"
#include "lance_http_byte_count.hpp"
#include "lance_secrets.hpp"
#include "lance_session_state.hpp"
#include "lance_table_entry.hpp"
#include "lance_uri_scheme.hpp"
#include "metadata/metadata_store.hpp"
#include "pgwire/ascii_case.hpp"
#include "pgwire/bool_text.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/identifier_char.hpp"
#include "pgwire/uri.hpp"
#include "storage_path.hpp"
#include "string_util.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace duckdb {

LanceError LanceConsumeLastError() {
  LanceError error;
  error.code = lance_last_error_code();
  error.message = LanceTakeFfiString(lance_last_error_message());
  error.raw_message = LanceTakeFfiString(lance_last_error_raw());
  return error;
}

bool LanceDatasetMemWalEnabled(void* dataset) {
  if (dataset == nullptr) {
    return false;
  }
  char* json = nullptr;
  if (lance_dataset_mem_wal_status(dataset, &json) != 0) {
    LanceFreeFfiString(json);
    throw IOException("Failed to read the MemWAL status of the Lance dataset" +
                      LanceFormatErrorSuffix());
  }
  if (json == nullptr) {
    throw IOException(
        "Failed to read the MemWAL status of the Lance dataset: "
        "the Lance layer returned no "
        "status");
  }
  const string status = LanceTakeFfiString(json);
  return status.find("\"enabled\":true") != string::npos;
}

string LanceErrorText(const string& error) {
  if (error.empty()) {
    return "unknown error";
  }
  return error;
}

string LanceErrorText(const LanceError& error) {
  if (error.IsEmpty()) {
    return "unknown error";
  }
  if (error.message.empty()) {
    return "the Lance layer reported an error without a message";
  }
  return error.message;
}

string LanceErrorRawText(const LanceError& error) {
  if (!error.raw_message.empty()) {
    return error.raw_message;
  }
  return LanceErrorText(error);
}

string LanceFormatErrorSuffix() {
  auto error = LanceConsumeLastError();
  if (error.IsEmpty()) {
    return "";
  }
  return " (Lance error: " + LanceErrorText(error) + ")";
}

string LanceSuccessText(const string& prefix, const string& reason) {
  if (reason.empty()) {
    return prefix + LanceFormatErrorSuffix();
  }
  return prefix + " (Lance error: " + reason + ")";
}

string LanceCrossDatasetConflictMessage() {
  return "Cross-dataset transaction conflict: retry the transaction (40001)";
}

void ThrowLanceCrossDatasetConflict() {
  throw SerializationException("%s", LanceCrossDatasetConflictMessage());
}

bool LanceIsMetadataConflict(const hyleon::metadata::MetadataError& error) {
  return error.sqlstate() == hyleon::pgwire::sqlstate::SERIALIZATION_FAILURE;
}

void LanceThrowIfOptimisticConflict(const string& message) {
  if (message.find("Stale SSTable compaction") != string::npos ||
      message.find("transaction conflict") != string::npos ||
      message.find("40001") != string::npos) {
    ThrowLanceCrossDatasetConflict();
  }
}

void LanceRequireDataset(void* dataset, const string& display_uri) {
  if (dataset == nullptr) {
    throw IOException("Failed to open Lance dataset: " + display_uri + LanceFormatErrorSuffix());
  }
}

LanceDatasetHandle::LanceDatasetHandle(void* dataset_p, string display_uri_p)
    : dataset_(dataset_p), display_uri_(std::move(display_uri_p)) {
  LanceRequireDataset(dataset_, display_uri_);
}

LanceDatasetHandle LanceDatasetHandle::Adopt(void* dataset_p, string display_uri_p) {
  LanceDatasetHandle handle;
  handle.dataset_ = dataset_p;
  handle.display_uri_ = std::move(display_uri_p);
  return handle;
}

LanceDatasetHandle::~LanceDatasetHandle() {
  if (dataset_ != nullptr) {
    lance_close_dataset(dataset_);
  }
}

LanceDatasetHandle::LanceDatasetHandle(LanceDatasetHandle&& other) noexcept
    : dataset_(other.dataset_), display_uri_(std::move(other.display_uri_)) {
  other.dataset_ = nullptr;
}

LanceDatasetHandle& LanceDatasetHandle::operator=(LanceDatasetHandle&& other) noexcept {
  if (this != &other) {
    if (dataset_ != nullptr) {
      lance_close_dataset(dataset_);
    }
    dataset_ = other.dataset_;
    display_uri_ = std::move(other.display_uri_);
    other.dataset_ = nullptr;
  }
  return *this;
}

string UnreadableLanceDatasetError(const string& table_name, const string& error) {
  return "Table \"" + table_name +
         "\" is taken by a Lance dataset that cannot be opened: " + error +
         ". Nothing is read from it; DROP TABLE removes the dataset below the "
         "name and CREATE OR "
         "REPLACE TABLE replaces it with the table the statement describes.";
}

void AddLanceKeywordParameter(FunctionSignature& signature, const char* name, LogicalType type) {
  signature.AddKeywordOnly(Identifier(name), std::move(type), Value());
}

bool IsComputedSearchColumn(const string& name) {
  return name == "_distance" || name == "_score" || name == "_hybrid_score";
}

bool LanceFieldPathSegmentNeedsQuoting(const string& segment) {
  if (segment.empty()) {
    return true;
  }
  return std::ranges::any_of(segment, [](char c) { return hyleon::pgwire::IsIdentifierByte(c); });
}

string FormatLanceFieldPath(const vector<string>& segments) {
  if (segments.empty()) {
    throw InternalException("field path has no segments");
  }

  string out;
  for (idx_t i = 0; i < segments.size(); i++) {
    if (i > 0) {
      out.push_back('.');
    }

    const auto& segment = segments[i];
    if (!LanceFieldPathSegmentNeedsQuoting(segment)) {
      out += segment;
      continue;
    }

    out.push_back('`');
    for (auto c : segment) {
      if (c == '`') {
        out += "``";
      } else {
        out.push_back(c);
      }
    }
    out.push_back('`');
  }
  return out;
}

void CheckLanceStatementIsAutoCommit(ClientContext& context) {
  if (!context.transaction.IsAutoCommit()) {
    throw NotImplementedException("catalog DDL does not support explicit transactions yet");
  }
}

string LanceDefaultCatalogName(ClientContext& context) {
  return DatabaseManager::GetDefaultDatabase(context).GetIdentifierName();
}

string LanceDefaultSchemaName(ClientContext& context, const string& catalog) {
  auto& catalog_entry = Catalog::GetCatalog(context, Identifier(catalog));
  auto default_schema = catalog_entry.GetDefaultSchema();
  if (default_schema) {
    return default_schema->GetIdentifierName();
  }
  return {LANCE_DEFAULT_SCHEMA};
}

QualifiedName LanceQualifyTableName(ClientContext& context, const QualifiedName& name) {
  QualifiedName qualified = name;
  if (qualified.Catalog().empty()) {
    qualified = QualifiedName(Identifier(LanceDefaultCatalogName(context)), qualified.Schema(),
                              qualified.Name());
  }
  if (qualified.Schema().empty()) {
    const CatalogEntryRetriever retriever(context);
    const Identifier& catalog = qualified.Catalog();
    const bool default_catalog = catalog.GetIdentifierName() == LanceDefaultCatalogName(context);
    Identifier schema;
    for (const auto& entry : retriever.GetSearchPath().Get()) {
      if (entry.GetSchema().empty()) {
        continue;
      }
      const bool implicit_default_database = entry.GetCatalog().empty() && default_catalog;
      if (entry.GetCatalog() != catalog && !implicit_default_database) {
        continue;
      }
      schema = entry.GetSchema();
      break;
    }
    if (schema.empty()) {
      schema = Identifier(LanceDefaultSchemaName(context, catalog.GetIdentifierName()));
    }
    qualified = QualifiedName(catalog, schema, qualified.Name());
  }
  return qualified;
}

string LanceQualifiedNameText(const QualifiedName& name) {
  return name.Catalog().GetIdentifierName() + "." + name.Schema().GetIdentifierName() + "." +
         name.Name().GetIdentifierName();
}

string LanceNormalizeS3Scheme(const string& path) {
  const auto scheme = hyleon::pgwire::UriSchemeOf(path);
  if (!hyleon::pgwire::EqualFold(scheme, "s3a") && !hyleon::pgwire::EqualFold(scheme, "s3n")) {
    return path;
  }
  return "s3://" + path.substr(scheme.size() + hyleon::pgwire::kUriSchemeSeparator.size());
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

bool SplitLanceEndpoint(const string& endpoint, hyleon::pgwire::UriParts& out) {
  return hyleon::pgwire::UriSplit(endpoint, out) && !out.authority.empty();
}

}  // namespace

string LanceEndpointWithBucket(const string& endpoint, const string& bucket) {
  hyleon::pgwire::UriParts parts;
  if (bucket.empty() || !SplitLanceEndpoint(endpoint, parts)) {
    return endpoint;
  }
  if (hyleon::pgwire::StartsWithFold(parts.authority, bucket + ".")) {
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
  hyleon::pgwire::UriParts parts;
  if (bucket.empty() || !SplitLanceEndpoint(endpoint, parts)) {
    return endpoint;
  }
  if (!hyleon::pgwire::StartsWithFold(parts.authority, bucket + ".")) {
    return endpoint;
  }
  parts.authority = parts.authority.substr(bucket.size() + 1);
  if (parts.scheme.empty()) {
    return parts.authority + parts.remainder;
  }
  return hyleon::pgwire::UriOrigin(parts) + parts.remainder;
}

string LanceDirectoryNamespaceDatasetUri(const LanceNamespaceTableConfig& cfg) {
  if (!cfg.display_uri.empty()) {
    return LanceNormalizeS3Scheme(cfg.display_uri);
  }

  const auto child = IsLanceDatasetDirectoryName(cfg.table_id)
                         ? cfg.table_id
                         : LanceDatasetDirectoryName(cfg.table_id);
  return LanceNormalizeS3Scheme(physical_ai::JoinStoragePath(cfg.root, child));
}

bool IsLanceNamespaceServiceLocation(const string& uri) {
  return hyleon::pgwire::UriIsHttpScheme(uri);
}

namespace {

string LanceCatalogOwnerFilePath(const string& uri) {
  const auto location = physical_ai::TrimTrailingSlashes(uri);
  return physical_ai::JoinStoragePath(location, LANCE_CATALOG_OWNER_FILE);
}

struct LanceLocationScheme {
  string prefix;
  string location;
};

bool SplitLanceLocationScheme(const string& uri, LanceLocationScheme& out) {
  if (!hyleon::pgwire::UriHasScheme(uri)) {
    out.prefix.clear();
    out.location = uri;
    return false;
  }
  out.prefix =
      string(hyleon::pgwire::UriSchemeOf(uri)) + string(hyleon::pgwire::kUriSchemeSeparator);
  out.location = uri.substr(out.prefix.size());
  return true;
}

string LexicallyNormalizedLanceLocation(const string& path, bool leading_separator) {
  vector<string> parts;
  for (auto& part : StringUtil::Split(path, '/')) {
    if (part.empty() || part == ".") {
      continue;
    }
    if (part == "..") {
      if (!parts.empty()) {
        parts.pop_back();
      }
      continue;
    }
    parts.push_back(part);
  }
  auto joined = StringUtil::Join(parts, "/");
  if (leading_separator) {
    return "/" + joined;
  }
  return joined;
}

}  // namespace

struct LanceStorageOptions {
  vector<string> keys;
  vector<string> values;
};

struct LanceCatalogLocation {
  string name;
  string location;
};

namespace {

void NormalizeLanceObjectStoreEndpoint(LanceStorageOptions& options, const string& location);
LanceStorageOptions LanceEnvironmentStorageOptions();
string LanceEnvironmentOptionName(const string& name);

LanceStorageOptions LanceLocationStorageOptions(ClientContext& context, const string& path,
                                                string& out_open_path) {
  LanceResolvedStorageOptions const options(context, path);
  out_open_path = options.OpenPath();
  if (!options.Keys().empty()) {
    return {options.Keys(), options.Values()};
  }
  auto environment_options = LanceEnvironmentStorageOptions();
  NormalizeLanceObjectStoreEndpoint(environment_options, out_open_path);
  for (auto& key : environment_options.keys) {
    key = LanceEnvironmentOptionName(key);
  }
  return environment_options;
}

}  // namespace

class LanceLocationOptions {
public:
  LanceLocationOptions(ClientContext& context, const string& path) {
    auto options = LanceLocationStorageOptions(context, path, open_path_);
    option_keys_ = std::move(options.keys);
    option_values_ = std::move(options.values);
    Prepare();
  }
  LanceLocationOptions(string open_path, vector<string> option_keys, vector<string> option_values)
      : open_path_(std::move(open_path)),
        option_keys_(std::move(option_keys)),
        option_values_(std::move(option_values)) {
    Prepare();
  }
  [[nodiscard]] const string& Uri() const {
    return open_path_;
  }
  const char** Keys() {
    return option_pointers_.Keys();
  }
  const char** Values() {
    return option_pointers_.Values();
  }
  [[nodiscard]] idx_t Options() const {
    return option_pointers_.Count();
  }

private:
  void Prepare() {
    option_pointers_ = LanceStorageOptionPointers(option_keys_, option_values_);
  }

  string open_path_;
  vector<string> option_keys_;
  vector<string> option_values_;
  LanceStorageOptionPointers option_pointers_;
};

[[noreturn]] void ThrowLanceLocationError(const string& what, const string& path) {
  throw IOException("Cannot %s the storage location \"%s\": %s", what, path,
                    LanceErrorRawText(LanceConsumeLastError()));
}

string ReadLanceLocationText(ClientContext& context, const string& path) {
  if (!LanceStorageLocationFileExists(context, path)) {
    return {};
  }
  LanceLocationOptions options(context, path);
  const auto* content = lance_object_store_read_text(options.Uri().c_str(), options.Keys(),
                                                     options.Values(), options.Options());
  if (content == nullptr) {
    ThrowLanceLocationError("read", path);
  }
  return LanceTakeFfiString(content);
}

bool WriteLanceLocationTextIfAbsent(ClientContext& context, const string& path,
                                    const string& content) {
  LanceLocationOptions options(context, path);
  const auto answer =
      lance_object_store_write_if_absent(options.Uri().c_str(), content.data(), content.size(),
                                         options.Keys(), options.Values(), options.Options());
  if (answer == LANCE_STATUS_EMPTY) {
    return false;
  }
  if (answer == LANCE_STATUS_DONE) {
    return true;
  }
  const auto error_code = lance_last_error_code();
  if (answer != LANCE_STATUS_FAILED || error_code != LANCE_ERROR_OBJECT_STORE_WRITE_UNSUPPORTED) {
    ThrowLanceLocationError("write", path);
  }
  const auto written =
      lance_object_store_write(options.Uri().c_str(), content.data(), content.size(),
                               options.Keys(), options.Values(), options.Options());
  if (written != LANCE_STATUS_DONE) {
    ThrowLanceLocationError("write", path);
  }
  if (LanceStorageLocationFileExists(context, path)) {
    return true;
  }
  throw IOException(
      "The storage location \"%s\" does not support conditional writes, so the "
      "object was "
      "written without checking whether it was absent, and the location does "
      "not carry it "
      "afterwards; whether database \"%s\" owns the location is unknown",
      path, content);
}

void RemoveLanceLocationObject(ClientContext& context, const string& path) {
  LanceLocationOptions options(context, path);
  if (lance_object_store_delete(options.Uri().c_str(), options.Keys(), options.Values(),
                                options.Options()) != 0) {
    ThrowLanceLocationError("remove the record from", path);
  }
}

void RemoveLanceDataset(ClientContext& context, const string& dataset) {
  LanceLocationOptions options(context, dataset);
  if (lance_object_store_remove_tree(options.Uri().c_str(), options.Keys(), options.Values(),
                                     options.Options()) == 0) {
    return;
  }
  auto detail = LanceErrorRawText(LanceConsumeLastError());
  auto leftover = LanceStorageLocationMarkedForDeletion(context, dataset)
                      ? string(". The dataset is marked ") + LANCE_DELETING_MARKER_FILE +
                            " and the next statement that takes the name "
                            "removes what is left of it"
                      : string();
  throw IOException("Cannot remove the Lance dataset \"%s\": %s%s", dataset, detail, leftover);
}

string ReadLanceCatalogOwnerFile(ClientContext& context, const string& directory) {
  auto content = ReadLanceLocationText(context, LanceCatalogOwnerFilePath(directory));
  if (content.empty()) {
    const auto legacy_path =
        physical_ai::JoinStoragePath(directory, LANCE_LEGACY_CATALOG_OWNER_FILE);
    auto legacy = ReadLanceLocationText(context, legacy_path);
    if (!legacy.empty()) {
      try {
        WriteLanceLocationTextIfAbsent(context, LanceCatalogOwnerFilePath(directory), legacy);
        RemoveLanceLocationObject(context, legacy_path);
      } catch (const std::exception& error) {
        DUCKDB_LOG_WARNING(context,
                           "hyleon: could not migrate the catalog ownership record in %s: %s",
                           directory, error.what());
      }
      content = std::move(legacy);
    }
  }
  content = physical_ai::TrimSpaceCopy(content);
  return content;
}

string NormalizeLanceStorageLocation(const string& uri) {
  if (uri.empty()) {
    return uri;
  }
  const auto normalized = LanceNormalizeS3Scheme(uri);
  if (hyleon::pgwire::UriIsLocalFileScheme(normalized)) {
    return NormalizeLanceStorageLocation(string(hyleon::pgwire::UriWithoutFileScheme(normalized)));
  }
  LanceLocationScheme scheme;
  if (!SplitLanceLocationScheme(normalized, scheme)) {
    std::error_code error;
    auto resolved =
        std::filesystem::weakly_canonical(std::filesystem::path(scheme.location), error);
    if (!error) {
      return physical_ai::TrimTrailingSlashes(resolved.string());
    }
    return physical_ai::TrimTrailingSlashes(LexicallyNormalizedLanceLocation(
        scheme.location, !scheme.location.empty() && scheme.location.front() == '/'));
  }
  return scheme.prefix +
         LexicallyNormalizedLanceLocation(
             scheme.location, !scheme.location.empty() && scheme.location.front() == '/');
}

void RemoveLanceDatasetWithOptions(const string& path, const vector<string>& option_keys,
                                   const vector<string>& option_values) {
  LanceLocationOptions options(path, option_keys, option_values);
  if (lance_object_store_remove_tree(options.Uri().c_str(), options.Keys(), options.Values(),
                                     options.Options()) != 0) {
    ThrowLanceLocationError("remove the Lance dataset from", path);
  }
}

int64_t LanceLocationTotalSize(ClientContext& context, const string& directory) {
  LanceLocationOptions options(context, directory);
  uint64_t bytes = 0;
  if (lance_object_store_prefix_size(options.Uri().c_str(), options.Keys(), options.Values(),
                                     options.Options(), &bytes) != 0) {
    ThrowLanceLocationError("measure", directory);
  }
  return NumericCast<int64_t>(bytes);
}

vector<LanceLocationEntry> ListLanceLocation(ClientContext& context, const string& directory) {
  LanceLocationOptions options(context, directory);
  const auto* listing = lance_object_store_list(options.Uri().c_str(), options.Keys(),
                                                options.Values(), options.Options());
  if (listing == nullptr) {
    ThrowLanceLocationError("list", directory);
  }
  vector<LanceLocationEntry> result;
  for (auto& [name, kind] : LanceParseFfiTsvRows(listing)) {
    auto path = physical_ai::JoinStoragePath(directory, name);
    result.push_back({std::move(name), std::move(path), kind == "dir"});
  }
  return result;
}

bool LanceStorageLocationMarkedForDeletion(ClientContext& context, const string& dataset) {
  if (LanceStorageLocationFileExists(
          context, physical_ai::JoinStoragePath(dataset, LANCE_DELETING_MARKER_FILE))) {
    return true;
  }
  return LanceStorageLocationFileExists(
      context, physical_ai::JoinStoragePath(dataset, LANCE_LEGACY_DELETING_MARKER_FILE));
}

bool LanceStorageLocationFileExists(ClientContext& context, const string& path) {
  LanceLocationOptions options(context, path);
  auto answer = lance_object_store_exists(options.Uri().c_str(), options.Keys(), options.Values(),
                                          options.Options());
  if (answer < 0) {
    ThrowLanceLocationError("read", path);
  }
  return answer == 1;
}

bool LanceStorageLocationHoldsEntries(ClientContext& context, const string& uri) {
  if (uri.empty() || IsLanceNamespaceServiceLocation(uri)) {
    return false;
  }
  return !ListLanceLocation(context, uri).empty();
}

void PrunePreviousLanceVersions(ClientContext& context, const string& dataset_path,
                                const vector<string>& option_keys,
                                const vector<string>& option_values) {
  const LanceDatasetHandle dataset =
      LanceOpenResolvedDataset(context, dataset_path, option_keys, option_values);
  if (!dataset) {
    throw IOException(LanceSuccessText(
        "Failed to prune the versions of the replaced Lance dataset: " + dataset_path,
        LanceErrorText(LanceConsumeLastError())));
  }
  auto rc = lance_dataset_cleanup_old_versions(dataset.Handle(), 0, 0);
  if (rc != 0) {
    throw IOException(
        "The Lance dataset was replaced, but the versions of the "
        "table it replaced could not be "
        "removed: " +
        dataset_path + LanceFormatErrorSuffix());
  }
}

void RemoveLanceDatasetAt(ClientContext& context, const string& uri) {
  if (uri.empty()) {
    return;
  }
  RemoveLanceDataset(context, uri);
}

bool TryReadLanceCatalogOwner(ClientContext& context, const string& uri, string& out_owner) {
  if (uri.empty()) {
    return false;
  }
  auto owner = ReadLanceCatalogOwnerFile(context, uri);
  if (owner.empty()) {
    return false;
  }
  out_owner = std::move(owner);
  return true;
}
bool ClaimLanceStorageLocation(ClientContext& context, const LanceCatalogOwnership& owned) {
  if (owned.location.empty() || owned.owner.empty()) {
    return false;
  }
  auto recorded = ReadLanceCatalogOwnerFile(context, owned.location);
  if (!recorded.empty()) {
    if (!hyleon::pgwire::EqualFold(recorded, owned.owner)) {
      throw CatalogException(R"(The storage location "%s" already belongs to database "%s")",
                             owned.location, recorded);
    }
    return false;
  }
  if (LanceStorageLocationHoldsEntries(context, owned.location)) {
    throw CatalogException(
        "The storage location \"%s\" holds data but carries "
        "no ownership file, so nothing is "
        "known about who it belongs to: database \"%s\" "
        "cannot be registered at it. Delete what "
        "is below the location, or write the name of its "
        "database into %s first",
        owned.location, owned.owner, LanceCatalogOwnerFilePath(owned.location));
  }
  auto record_path = LanceCatalogOwnerFilePath(owned.location);
  const auto wrote_record = WriteLanceLocationTextIfAbsent(context, record_path, owned.owner);
  auto written = ReadLanceCatalogOwnerFile(context, owned.location);
  if (written.empty()) {
    if (!wrote_record) {
      throw CatalogException(
          "Cannot record database \"%s\" as the owner of "
          "the storage location \"%s\": its "
          "ownership file was created and removed while "
          "this statement ran. Retry the statement",
          owned.owner, owned.location);
    }
    throw IOException(
        "Cannot record database \"%s\" as the owner of the storage location "
        "\"%s\": the "
        "record %s was written but the location does not carry it",
        owned.owner, owned.location, record_path);
  }
  if (!hyleon::pgwire::EqualFold(written, owned.owner)) {
    throw CatalogException(R"(The storage location "%s" already belongs to database "%s")",
                           owned.location, written);
  }
  return wrote_record;
}

void ReleaseLanceCatalogOwnership(ClientContext& context, const string& uri, const string& owner) {
  if (uri.empty() || owner.empty()) {
    return;
  }
  auto path = LanceCatalogOwnerFilePath(uri);
  if (!LanceStorageLocationFileExists(context, path)) {
    return;
  }
  if (!hyleon::pgwire::EqualFold(ReadLanceCatalogOwnerFile(context, uri), owner)) {
    return;
  }
  RemoveLanceLocationObject(context, path);
}

bool LanceStorageLocationsEqual(const string& left, const string& right) {
  if (left.empty() || right.empty()) {
    return false;
  }
  return physical_ai::TrimTrailingSlashes(left) == physical_ai::TrimTrailingSlashes(right);
}

bool LanceStorageLocationContains(const string& outer, const string& inner) {
  if (outer.empty() || inner.empty()) {
    return false;
  }
  auto outer_path = physical_ai::TrimTrailingSlashes(outer);
  auto inner_path = physical_ai::TrimTrailingSlashes(inner);
  if (outer_path == inner_path) {
    return false;
  }
  return StringUtil::StartsWith(inner_path, outer_path + "/");
}

void RemoveLanceCatalogDatasets(ClientContext& context, const LanceCatalogOwnership& owned,
                                const std::set<std::string>& keep) {
  if (IsLanceNamespaceServiceLocation(owned.location)) {
    return;
  }
  auto location = NormalizeLanceStorageLocation(owned.location);
  if (!hyleon::pgwire::UriIsRemoteLocation(location) && !std::filesystem::is_directory(location)) {
    return;
  }

  ReleaseLanceCatalogOwnership(context, location, owned.owner);

  auto is_kept = [&](const string& path) {
    return keep.contains(NormalizeLanceStorageLocation(path));
  };
  auto belongs_to_another_database = [&](const string& directory) {
    auto recorded_owner = ReadLanceCatalogOwnerFile(context, directory);
    return !recorded_owner.empty() && !hyleon::pgwire::EqualFold(recorded_owner, owned.owner);
  };

  vector<string> schema_directories;
  for (auto& entry : ListLanceLocation(context, location)) {
    if (entry.is_directory && belongs_to_another_database(entry.path)) {
      continue;
    }
    if (IsLanceDatasetDirectoryName(entry.path)) {
      if (!is_kept(entry.path)) {
        RemoveLanceDataset(context, entry.path);
      }
    } else if (entry.is_directory) {
      schema_directories.push_back(entry.path);
    }
  }
  for (auto& schema_directory : schema_directories) {
    for (auto& entry : ListLanceLocation(context, schema_directory)) {
      if (entry.is_directory && belongs_to_another_database(entry.path)) {
        continue;
      }
      if (IsLanceDatasetDirectoryName(entry.path) && !is_kept(entry.path)) {
        RemoveLanceDataset(context, entry.path);
      }
    }
  }

  if (hyleon::pgwire::UriIsRemoteLocation(location)) {
    return;
  }

  for (auto& schema_directory : schema_directories) {
    std::error_code error;
    if (std::filesystem::is_empty(schema_directory, error) && !error) {
      std::filesystem::remove(schema_directory, error);
    }
  }
  std::error_code error;
  if (std::filesystem::is_empty(location, error) && !error) {
    std::filesystem::remove(location, error);
  }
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

}  // namespace

namespace {

std::string_view OptionName(const string& name) {
  return name;
}

std::string_view OptionName(const Identifier& name) {
  return name.GetIdentifierName();
}

void ApplyLanceNamespaceAuthOverride(std::string_view name, const Value& value,
                                     string& out_bearer_token, string& out_api_key) {
  if (hyleon::pgwire::EqualFold(name, "token") || hyleon::pgwire::EqualFold(name, "bearer_token")) {
    ApplyAuthOverrideValue(value, out_bearer_token);
  } else if (hyleon::pgwire::EqualFold(name, "api_key")) {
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

}  // namespace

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
  const std::optional<bool> parsed = hyleon::pgwire::ParseBoolTextOption(text);
  if (!parsed.has_value()) {
    return false;
  }
  out_value = *parsed;
  return true;
}

void NormalizeLanceObjectStoreEndpoint(LanceStorageOptions& options, const string& location) {
  auto bucket = LanceS3Bucket(LanceNormalizeS3Scheme(location));
  if (bucket.empty()) {
    return;
  }
  bool virtual_hosted = false;
  idx_t endpoint_index = DConstants::INVALID_INDEX;
  for (idx_t i = 0; i < options.keys.size(); i++) {
    auto name = hyleon::pgwire::FoldAscii(options.keys[i]);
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

}  // namespace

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

string LanceObjectLocation::Identity() const {
  string identity = uri;
  for (idx_t index = 0; index < keys.size() && index < values.size(); index++) {
    if (ShouldRedactSecretKey(keys[index])) {
      continue;
    }
    identity += "|" + keys[index] + "=" + values[index];
  }
  return identity;
}

namespace {

struct HttpSourceUrl {
  string scheme;
  string origin;
  string target;
};

struct HttpSourceAnswer {
  int status = 0;
  string body;
  string content_length;
  string content_range;
};

struct HttpSourceRequest {
  bool head = false;
  bool ranged = false;
  uint64_t offset = 0;
  uint64_t length = 0;
};

constexpr idx_t HTTP_SOURCE_MAX_REDIRECTS = 3;
constexpr int HTTP_SOURCE_CONNECT_TIMEOUT_S = 30;
constexpr int HTTP_SOURCE_READ_TIMEOUT_S = 120;
constexpr int HTTP_SOURCE_WRITE_TIMEOUT_S = 30;

bool IsHttpSourceLocation(const string& uri) {
  return hyleon::pgwire::UriIsHttpScheme(uri);
}

string HttpSourceDisplayUri(const string& uri) {
  const auto query = uri.find('?');
  return query == string::npos ? uri : uri.substr(0, query) + "?<redacted>";
}

[[noreturn]] void ThrowHttpSourceError(const string& uri, const string& why) {
  throw InvalidInputException("cannot read the episode at \"%s\": %s", HttpSourceDisplayUri(uri),
                              why);
}

bool TryParseHttpSourceUrl(const string& uri, HttpSourceUrl& out, string& error) {
  if (!hyleon::pgwire::UriHasScheme(uri)) {
    error = "the url carries no scheme";
    return false;
  }
  if (!hyleon::pgwire::UriIsHttpScheme(uri)) {
    error = "scheme \"" + string(hyleon::pgwire::UriSchemeOf(uri)) + "\" is not http or https";
    return false;
  }
  hyleon::pgwire::UriParts parts;
  if (!hyleon::pgwire::UriSplitPath(uri, parts)) {
    error = "the url carries no scheme";
    return false;
  }
  if (parts.authority.empty()) {
    error = "the url carries no host";
    return false;
  }
  if (parts.authority.find('@') != string::npos) {
    error =
        "a url with credentials in it is refused: this reader never sends "
        "credentials";
    return false;
  }
  string target;
  if (parts.remainder.empty()) {
    target = "/";
  } else if (parts.remainder[0] == '?') {
    target = "/" + parts.remainder;
  } else {
    target = parts.remainder;
  }
  const auto fragment = target.find('#');
  if (fragment != string::npos) {
    target.resize(fragment);
  }
  out.scheme = hyleon::pgwire::FoldAscii(parts.scheme);
  out.origin = hyleon::pgwire::UriOrigin(parts);
  out.target = std::move(target);
  return true;
}

bool TryResolveHttpRedirect(const HttpSourceUrl& current, const string& location,
                            HttpSourceUrl& next, string& error) {
  auto target = location;
  target = physical_ai::TrimSpaceCopy(target);
  if (target.empty()) {
    error = "the redirect names no location";
    return false;
  }
  if (LanceUriHasHttpScheme(target)) {
    return TryParseHttpSourceUrl(target, next, error);
  }
  if (StringUtil::StartsWith(target, "//")) {
    return TryParseHttpSourceUrl(current.scheme + ":" + target, next, error);
  }
  if (hyleon::pgwire::UriHasScheme(target)) {
    error = "the redirect leaves http(s)";
    return false;
  }
  if (StringUtil::StartsWith(target, "#")) {
    error = "the redirect names only a fragment";
    return false;
  }
  next.scheme = current.scheme;
  next.origin = current.origin;
  const auto query = current.target.find('?');
  const auto path = current.target.substr(0, query == string::npos ? current.target.size() : query);
  if (StringUtil::StartsWith(target, "/")) {
    next.target = std::move(target);
  } else if (StringUtil::StartsWith(target, "?")) {
    next.target = path + target;
  } else {
    const auto slash = path.rfind('/');
    next.target = (slash == string::npos ? string("/") : path.substr(0, slash + 1)) + target;
  }
  const auto fragment = next.target.find('#');
  if (fragment != string::npos) {
    next.target.resize(fragment);
  }
  return true;
}

HttpSourceAnswer SendHttpSourceRequest(const string& uri, const HttpSourceRequest& request) {
  HttpSourceUrl current;
  string error;
  if (!TryParseHttpSourceUrl(uri, current, error)) {
    ThrowHttpSourceError(uri, error);
  }
  for (idx_t redirects = 0;; redirects++) {
    duckdb_httplib_openssl::Client client(current.origin);
    client.set_path_encode(false);
    client.set_follow_location(false);
    client.set_connection_timeout(HTTP_SOURCE_CONNECT_TIMEOUT_S, 0);
    client.set_read_timeout(HTTP_SOURCE_READ_TIMEOUT_S, 0);
    client.set_write_timeout(HTTP_SOURCE_WRITE_TIMEOUT_S, 0);
    if (!client.is_valid()) {
      ThrowHttpSourceError(uri, "the url names no host this client can reach");
    }
    duckdb_httplib_openssl::Headers headers;
    if (request.ranged) {
      const auto last = request.offset + request.length - 1;
      headers.emplace("Range",
                      "bytes=" + std::to_string(request.offset) + "-" + std::to_string(last));
    }
    auto result =
        request.head ? client.Head(current.target, headers) : client.Get(current.target, headers);
    if (!result) {
      ThrowHttpSourceError(
          uri, "the request failed: " + duckdb_httplib_openssl::to_string(result.error()));
    }
    const auto status = result->status;
    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
      auto location = result->get_header_value("Location");
      if (location.empty()) {
        location = result->location;
      }
      if (redirects >= HTTP_SOURCE_MAX_REDIRECTS) {
        ThrowHttpSourceError(uri, "the url redirected more than " +
                                      std::to_string(HTTP_SOURCE_MAX_REDIRECTS) + " times");
      }
      HttpSourceUrl next;
      if (!TryResolveHttpRedirect(current, location, next, error)) {
        ThrowHttpSourceError(uri, error);
      }
      current = std::move(next);
      continue;
    }
    HttpSourceAnswer answer;
    answer.status = status;
    answer.body = std::move(result->body);
    answer.content_length = result->get_header_value("Content-Length");
    answer.content_range = result->get_header_value("Content-Range");
    return answer;
  }
}

using HttpByteCountParser = bool (*)(const string&, uint64_t&);

bool TryParseHttpContentRangeTotal(const string& content_range, uint64_t& out,
                                   HttpByteCountParser parse_byte_count) {
  const auto slash = content_range.rfind('/');
  if (slash == string::npos || slash + 1 >= content_range.size()) {
    return false;
  }
  return parse_byte_count(content_range.substr(slash + 1), out);
}

uint64_t HttpSourceSize(const string& uri, HttpByteCountParser parse_byte_count) {
  const auto head = SendHttpSourceRequest(uri, HttpSourceRequest{true, false, 0, 0});
  if (head.status == 200) {
    uint64_t size = 0;
    if (!parse_byte_count(head.content_length, size)) {
      ThrowHttpSourceError(uri, "the response carries no usable Content-Length");
    }
    return size;
  }
  const auto range = SendHttpSourceRequest(uri, HttpSourceRequest{false, true, 0, 1});
  if (range.status == 206) {
    uint64_t size = 0;
    if (!TryParseHttpContentRangeTotal(range.content_range, size, parse_byte_count)) {
      ThrowHttpSourceError(uri, "the range response carries no total size");
    }
    return size;
  }
  if (range.status == 200) {
    return static_cast<uint64_t>(range.body.size());
  }
  ThrowHttpSourceError(uri, "HEAD answered HTTP " + std::to_string(head.status) +
                                ", a one byte range answered HTTP " + std::to_string(range.status));
}

string ReadHttpSource(const string& uri) {
  auto answer = SendHttpSourceRequest(uri, HttpSourceRequest{false, false, 0, 0});
  if (answer.status < 200 || answer.status >= 300) {
    ThrowHttpSourceError(uri, "HTTP " + std::to_string(answer.status));
  }
  return std::move(answer.body);
}

string ReadHttpSourceRange(const string& uri, uint64_t offset, uint64_t length) {
  if (length == 0) {
    return {};
  }
  if (length > UINT64_MAX - offset) {
    ThrowHttpSourceError(uri, "the requested range overflows");
  }
  auto answer = SendHttpSourceRequest(uri, HttpSourceRequest{false, true, offset, length});
  if (answer.status == 206) {
    if (static_cast<uint64_t>(answer.body.size()) != length) {
      ThrowHttpSourceError(uri, "the range response carries " + std::to_string(answer.body.size()) +
                                    " of " + std::to_string(length) + " bytes");
    }
    return std::move(answer.body);
  }
  if (answer.status == 200) {
    if (static_cast<uint64_t>(answer.body.size()) < offset + length) {
      ThrowHttpSourceError(uri, "the response is shorter than the requested range");
    }
    return answer.body.substr(static_cast<size_t>(offset), static_cast<size_t>(length));
  }
  if (answer.status == 416) {
    ThrowHttpSourceError(uri, "the requested range is outside the object");
  }
  ThrowHttpSourceError(uri, "HTTP " + std::to_string(answer.status));
}

}  // namespace

LanceObjectLocation ResolveLanceObjectLocation(ClientContext& context, const string& path) {
  if (IsHttpSourceLocation(path)) {
    LanceObjectLocation location;
    location.uri = path;
    return location;
  }
  LanceObjectLocation location;
  auto options =
      LanceLocationStorageOptions(context, LanceNormalizeObjectOpenScheme(path), location.uri);
  location.keys = std::move(options.keys);
  location.values = std::move(options.values);
  return location;
}

namespace {

string TakeObjectBytes(uint8_t* data, size_t length, const string& uri, const char* what) {
  if (data == nullptr) {
    ThrowLanceLocationError(what, uri);
  }
  string bytes(const_char_ptr_cast(data), length);
  lance_free_bytes(data, length);
  return bytes;
}

}  // namespace

string ReadLanceObject(const LanceObjectLocation& location) {
  if (IsHttpSourceLocation(location.uri)) {
    return ReadHttpSource(location.uri);
  }
  LanceLocationOptions options(location.uri, location.keys, location.values);
  size_t length = 0;
  auto* data = lance_object_store_read_bytes(options.Uri().c_str(), options.Keys(),
                                             options.Values(), options.Options(), &length);
  return TakeObjectBytes(data, length, location.uri, "read");
}

string ReadLanceObjectRange(const LanceObjectLocation& location, uint64_t offset, uint64_t length) {
  if (IsHttpSourceLocation(location.uri)) {
    return ReadHttpSourceRange(location.uri, offset, length);
  }
  LanceLocationOptions options(location.uri, location.keys, location.values);
  size_t read = 0;
  auto* data = lance_object_store_read_range(options.Uri().c_str(), offset, length, options.Keys(),
                                             options.Values(), options.Options(), &read);
  return TakeObjectBytes(data, read, location.uri, "read");
}

HttpByteCountParser HttpByteCountParserFor() {
  return TryParseHttpByteCount;
}

uint64_t LanceObjectSize(const LanceObjectLocation& location) {
  if (IsHttpSourceLocation(location.uri)) {
    return HttpSourceSize(location.uri, HttpByteCountParserFor());
  }
  LanceLocationOptions options(location.uri, location.keys, location.values);
  uint64_t size = 0;
  if (lance_object_store_size(options.Uri().c_str(), options.Keys(), options.Values(),
                              options.Options(), &size) != 0) {
    ThrowLanceLocationError("measure", location.uri);
  }
  return size;
}

namespace {

string LanceLocationSecretType(const string& resolved_location) {
  return LanceUriHasS3Scheme(resolved_location) ? "s3" : string();
}

}  // namespace

struct LanceListingParameter {
  const char* lance_name;
  const char* duckdb_name;
};

static const std::array<LanceListingParameter, 10> LANCE_LISTING_PARAMETERS = {{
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
    auto name = hyleon::pgwire::FoldAscii(options.keys[i]);
    const auto& value = options.values[i];
    auto alias = StringUtil::StartsWith(name, "aws_");

    bool translated = false;
    for (const auto& parameter : LANCE_LISTING_PARAMETERS) {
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

void AppendLanceEnvironmentParameter(LanceStorageOptions& options, const string& lance_name,
                                     const vector<string>& env_names) {
  for (const auto& env_name : env_names) {
    auto value = FileSystem::GetEnvVariable(env_name);
    if (value.empty()) {
      continue;
    }
    options.keys.push_back(lance_name);
    options.values.push_back(std::move(value));
    return;
  }
}

LanceStorageOptions LanceEnvironmentStorageOptions() {
  LanceStorageOptions options;
  AppendLanceEnvironmentParameter(options, "access_key_id", {"AWS_ACCESS_KEY_ID"});
  AppendLanceEnvironmentParameter(options, "secret_access_key", {"AWS_SECRET_ACCESS_KEY"});
  AppendLanceEnvironmentParameter(options, "session_token", {"AWS_SESSION_TOKEN"});
  AppendLanceEnvironmentParameter(options, "region", {"AWS_REGION", "AWS_DEFAULT_REGION"});
  AppendLanceEnvironmentParameter(options, "endpoint", {"AWS_ENDPOINT_URL", "AWS_ENDPOINT"});
  AppendLanceEnvironmentParameter(options, "virtual_hosted_style_request",
                                  {"AWS_VIRTUAL_HOSTED_STYLE_REQUEST"});
  AppendLanceEnvironmentParameter(options, "allow_http", {"AWS_ALLOW_HTTP"});
  return options;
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

}  // namespace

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

namespace {

string LanceEnvironmentOptionName(const string& name) {
  static const std::array<std::pair<const char*, const char*>, 6> names = {{
      {"access_key_id", "aws_access_key_id"},
      {"secret_access_key", "aws_secret_access_key"},
      {"session_token", "aws_session_token"},
      {"region", "aws_region"},
      {"endpoint", "aws_endpoint"},
      {"virtual_hosted_style_request", "aws_virtual_hosted_style_request"},
  }};
  for (const auto& entry : names) {
    if (name == entry.first) {
      return entry.second;
    }
  }
  return name;
}

void RegisterLanceDeploymentSecret(ClientContext& context, const LanceCatalogLocation& catalog,
                                   const LanceStorageOptions& options) {
  vector<string> scope;
  const auto bucket_scope = LanceBucketScope(catalog.location);
  if (!bucket_scope.empty()) {
    scope.push_back(bucket_scope);
  }
  scope.push_back(catalog.location);
  auto secret = make_uniq<KeyValueSecret>(scope, Identifier("lance"), "config",
                                          Identifier("hyleon_object_store_" + catalog.name));
  for (idx_t index = 0; index < options.keys.size(); index++) {
    auto key = Identifier(LanceEnvironmentOptionName(options.keys[index]));
    StoreSecretValue(*secret, key, Value(options.values[index]));
  }
  (void)SecretManager::Get(context).RegisterSecret(
      CatalogTransaction::GetSystemCatalogTransaction(context), std::move(secret),
      OnCreateConflict::REPLACE_ON_CONFLICT, SecretPersistType::DEFAULT);
}

}  // namespace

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
  const bool location_has_its_own_secret =
      secret_manager.LookupSecret(transaction, resolved_location, "lance").HasMatch();
  auto options = LanceEnvironmentStorageOptions();
  if (!location_has_its_own_secret && !options.keys.empty()) {
    NormalizeLanceObjectStoreEndpoint(options, resolved_location);
    RegisterLanceDeploymentSecret(context, {catalog_name, resolved_location}, options);
  }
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

string LanceTakeFfiString(const char* ptr) {
  if (ptr == nullptr) {
    return {};
  }
  string taken = ptr;
  lance_free_string(ptr);
  return taken;
}

void LanceFreeFfiString(const char* ptr) {
  lance_free_string(ptr);
}

vector<string> LanceSplitFfiLines(const char* ptr) {
  const string joined = LanceTakeFfiString(ptr);
  vector<string> out;
  for (auto& line : StringUtil::Split(joined, '\n')) {
    if (!line.empty()) {
      out.push_back(std::move(line));
    }
  }
  return out;
}

vector<pair<string, string>> LanceParseFfiTsvRows(const char* ptr) {
  vector<pair<string, string>> out;
  for (auto& line : LanceSplitFfiLines(ptr)) {
    auto parts = StringUtil::Split(line, '\t');
    if (parts.size() != 2) {
      continue;
    }
    out.emplace_back(std::move(parts[0]), std::move(parts[1]));
  }
  return out;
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

}  // namespace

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

}  // namespace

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

LanceDatasetHandle LanceOpenResolvedDataset(ClientContext& context, const string& open_path,
                                            const vector<string>& option_keys,
                                            const vector<string>& option_values) {
  auto* session = LanceGetSessionHandle(context);
  if (option_keys.empty()) {
    return LanceDatasetHandle::Adopt(lance_open_dataset_with_session(open_path.c_str(), session),
                                     open_path);
  }

  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  return LanceDatasetHandle::Adopt(lance_open_dataset_with_storage_options_and_session(
                                       open_path.c_str(), option_pointers.Keys(),
                                       option_pointers.Values(), option_pointers.Count(), session),
                                   open_path);
}

LanceDatasetHandle LanceOpenPathDataset(ClientContext& context, const string& path) {
  const LanceResolvedStorageOptions resolved(context, path);
  return LanceOpenResolvedDataset(context, resolved.OpenPath(), resolved.Keys(), resolved.Values());
}

LanceDatasetHandle LanceOpenResolvedDatasetAtVersion(ClientContext& context,
                                                     const string& open_path, uint64_t version,
                                                     const vector<string>& option_keys,
                                                     const vector<string>& option_values) {
  auto* session = LanceGetSessionHandle(context);
  LanceStorageOptionPointers option_pointers(option_keys, option_values);
  return LanceDatasetHandle::Adopt(lance_open_dataset_at_version_with_storage_options_and_session(
                                       open_path.c_str(), version, option_pointers.Keys(),
                                       option_pointers.Values(), option_pointers.Count(), session),
                                   open_path);
}

int64_t LanceResolveTableSnapshotVersion(ClientContext& context, const LanceTableEntry& table) {
  auto* store = table.RegistryStore();
  if (table.RegistryTableId() <= 0 || store == nullptr) {
    return 0;
  }
  const int64_t snapshot_tsn = LanceEnsureTransactionSnapshot(context, table.catalog, *store);
  int64_t version =
      LanceResolveTransactionTableVersion(context, table.catalog, *store, table.RegistryTableId());
  if (version > 0) {
    return version;
  }
  if (store->VisibleDatasetVersion(table.RegistryTableId(), snapshot_tsn, version)) {
    return version;
  }
  return 0;
}

int64_t LanceDatasetLatestVersion(ClientContext& context, const string& path) {
  const LanceResolvedStorageOptions resolved(context, path);
  LanceStorageOptionPointers option_pointers(resolved.Keys(), resolved.Values());
  return lance_dataset_latest_version_with_storage_options(
      resolved.OpenPath().c_str(), option_pointers.Keys(), option_pointers.Values(),
      option_pointers.Count());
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

LanceTableEntry* TryResolveLanceTableEntry(ClientContext& context, const string& input) {
  if (input.empty() || input.find('/') != string::npos || input.find('\\') != string::npos ||
      hyleon::pgwire::UriHasScheme(input)) {
    return nullptr;
  }

  QualifiedName qname;
  try {
    qname = QualifiedName::Parse(input);
  } catch (ParserException&) {
    return nullptr;
  } catch (...) {
    HyleonRethrowNonStandard();
  }

  EntryLookupInfo const lookup_info(CatalogType::TABLE_ENTRY, qname);
  auto entry = Catalog::GetEntry(context, lookup_info, OnEntryNotFound::RETURN_NULL);
  if (!entry) {
    return nullptr;
  }
  auto* table_entry = dynamic_cast<TableCatalogEntry*>(entry.get());
  if (table_entry == nullptr) {
    return nullptr;
  }
  return TryAsLanceTableEntry(*table_entry);
}

LanceTableEntry* TryAsLanceTableEntry(CatalogEntry& entry) {
  return dynamic_cast<LanceTableEntry*>(&entry);
}

LanceTableEntry& RequireLanceTableEntry(TableCatalogEntry& table, const char* caller) {
  auto* lance_entry = TryAsLanceTableEntry(table);
  if (lance_entry == nullptr) {
    throw InternalException("%s called for a non-Lance table", caller);
  }
  return *lance_entry;
}

void CheckLanceTableWritable(ClientContext& context, const string& input, const char* operation) {
  auto* entry = TryResolveLanceTableEntry(context, input);
  if (entry == nullptr) {
    return;
  }
  entry->CheckCatalogWritable(operation);
  RequireLanceTableOwner(
      context, entry->RegistryTableId(), entry->catalog.GetName().GetIdentifierName(),
      entry->ParentSchema().name.GetIdentifierName(), entry->name.GetIdentifierName(), operation);
}

int64_t ResolveLanceMetadataCatalogId(ClientContext& context, const string& catalog_name) {
  if (!MetadataStoreConfigured(context)) {
    return 0;
  }
  hyleon::metadata::CatalogInfo catalog;
  if (!GetMetadataStore(context).GetCatalog(catalog_name, catalog)) {
    return 0;
  }
  return catalog.id;
}

int64_t ResolveLanceMetadataSchemaId(ClientContext& context, const string& catalog_name,
                                     const string& schema_name) {
  if (!MetadataStoreConfigured(context)) {
    return 0;
  }
  auto& store = GetMetadataStore(context);
  hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalog(catalog_name, catalog)) {
    return 0;
  }
  hyleon::metadata::SchemaInfo schema;
  if (!store.GetSchema(catalog.id, schema_name, schema)) {
    return 0;
  }
  return schema.id;
}

int64_t ResolveLanceMetadataTableId(ClientContext& context, const string& catalog_name,
                                    const string& schema_name, const string& table_name) {
  if (!MetadataStoreConfigured(context)) {
    return 0;
  }
  auto& store = GetMetadataStore(context);
  hyleon::metadata::CatalogInfo catalog;
  if (!store.GetCatalog(catalog_name, catalog)) {
    return 0;
  }
  hyleon::metadata::SchemaInfo schema;
  if (!store.GetSchema(catalog.id, schema_name, schema)) {
    return 0;
  }
  hyleon::metadata::TableInfo table;
  if (!store.GetTable(schema.id, table_name, table)) {
    return 0;
  }
  return table.id;
}

void RequireLanceSchemaCreate(ClientContext& context, int64_t schema_id, const string& catalog_name,
                              const string& schema_name, const char* action) {
  if (schema_id <= 0) {
    schema_id = ResolveLanceMetadataSchemaId(context, catalog_name, schema_name);
  }
  if (schema_id > 0) {
    hyleon::auth::RequirePrivilege(context, "schema", schema_id, "CREATE", action);
    return;
  }
  hyleon::auth::RequireSuperuser(context, action);
}

void RequireLanceCatalogCreate(ClientContext& context, int64_t catalog_id,
                               const string& catalog_name, const char* action) {
  if (catalog_id <= 0) {
    catalog_id = ResolveLanceMetadataCatalogId(context, catalog_name);
  }
  if (catalog_id > 0) {
    hyleon::auth::RequirePrivilege(context, "catalog", catalog_id, "CREATE", action);
    return;
  }
  hyleon::auth::RequireSuperuser(context, action);
}

void RequireLanceTableOwner(ClientContext& context, int64_t table_id, const string& catalog_name,
                            const string& schema_name, const string& table_name,
                            const char* action) {
  if (table_id <= 0) {
    table_id = ResolveLanceMetadataTableId(context, catalog_name, schema_name, table_name);
  }
  if (table_id > 0) {
    hyleon::auth::RequireObjectOwner(context, "table", table_id, action);
    return;
  }
  hyleon::auth::RequireSuperuser(context, action);
}

void RefuseCoercedColumnWrite(const LanceTableEntry& table, const char* operation) {
  if (!table.HasCoercedColumns()) {
    return;
  }
  throw NotImplementedException(
      "%s Lance table '%s' is not supported: column(s) [%s] have Arrow "
      "types DuckDB cannot represent natively, so the catalog exposes a "
      "coerced type. Writing in the coerced type would silently change "
      "the on-disk storage.",
      operation, table.name.GetIdentifierName(),
      StringUtil::Join(table.CoercedColumnNames(), ", "));
}

LanceDatasetHandle LanceOpenTableDataset(ClientContext& context, const LanceTableEntry& table,
                                         string& out_display_uri, bool at_snapshot) {
  out_display_uri = table.DatasetUri();
  if (table.IsUnreadableDataset()) {
    throw IOException(UnreadableLanceDatasetError(table.name.GetIdentifierName(),
                                                  table.UnreadableDatasetError()));
  }
  if (!table.IsNamespaceBacked()) {
    const LanceResolvedStorageOptions resolved(context, table.DatasetUri());
    vector<string> option_keys = resolved.Keys();
    vector<string> option_values = resolved.Values();
    if (at_snapshot) {
      LanceAppendTableSnapshotOptions(context, table, option_keys, option_values);
    }
    return LanceOpenResolvedDataset(context, resolved.OpenPath(), option_keys, option_values);
  }

  const auto& cfg = table.NamespaceConfig();
  if (cfg.IsDirectory()) {
    string table_uri;
    auto dataset = LanceOpenDatasetInDirNamespace(context, cfg.root, cfg.table_id, cfg.option_keys,
                                                  cfg.option_values, table_uri);
    if (!table_uri.empty()) {
      out_display_uri = table_uri;
    } else if (!cfg.display_uri.empty()) {
      out_display_uri = cfg.display_uri;
    } else {
      out_display_uri = LanceDirectoryNamespaceDatasetUri(cfg);
    }
    return dataset;
  }

  const LanceNamespaceTarget target = ResolveLanceNamespaceTarget(context, cfg.endpoint_options);

  string table_uri;
  auto dataset = LanceOpenDatasetInNamespace(context, target, cfg.table_id, table_uri);
  out_display_uri = table_uri.empty()
                        ? physical_ai::JoinUrlPath(cfg.endpoint_options.endpoint, cfg.table_id)
                        : table_uri;
  return dataset;
}

unordered_map<string, string> LanceParseMetadataTsv(const char* ptr, const string& what) {
  if (ptr == nullptr) {
    throw IOException("Failed to list " + what + " from Lance dataset" + LanceFormatErrorSuffix());
  }
  unordered_map<string, string> out;
  for (auto& row : LanceParseFfiTsvRows(ptr)) {
    out[std::move(row.first)] = std::move(row.second);
  }
  return out;
}

LanceNamedFieldStats* LanceListNamedFieldStats(void* dataset, size_t& count) {
  count = 0;
  auto* stats = lance_dataset_list_named_field_stats(dataset, &count);
  if (stats == nullptr) {
    throw IOException("Failed to list the named field stats of the Lance dataset" +
                      LanceFormatErrorSuffix());
  }
  return stats;
}

LanceFragmentStats* LanceListFragmentStats(void* dataset, size_t& count) {
  count = 0;
  auto* stats = lance_dataset_list_fragment_stats(dataset, &count);
  if (stats == nullptr) {
    throw IOException("Failed to list the fragment stats of the Lance dataset" +
                      LanceFormatErrorSuffix());
  }
  return stats;
}

namespace {

string SerializeConstraints(const vector<unique_ptr<Constraint>>& constraints) {
  string out;
  for (const auto& constraint : constraints) {
    if (constraint->type == ConstraintType::NOT_NULL) {
      continue;
    }
    if (!out.empty()) {
      out += ", ";
    }
    out += constraint->ToString();
  }
  return out;
}

void ReflectConstraints(ClientContext& context, const string& text,
                        vector<unique_ptr<Constraint>>& out_constraints) {
  if (text.empty()) {
    return;
  }
  Parser parser(context);
  parser.ParseQuery("CREATE TABLE hyleon_constraints (hyleon_dummy integer, " + text + ")");
  if (parser.statements.size() != 1 ||
      parser.statements[0]->type != StatementType::CREATE_STATEMENT) {
    throw IOException("Lance dataset stores constraints that cannot be read back: " + text);
  }
  auto& create = parser.statements[0]->Cast<CreateStatement>();
  auto& info = create.info->Cast<CreateTableInfo>();
  for (auto& constraint : info.constraints) {
    out_constraints.push_back(constraint->Copy());
  }
}

}  // namespace

vector<bool> LanceColumnNullability(const ColumnList& columns,
                                    const vector<unique_ptr<Constraint>>& constraints) {
  vector<bool> nullable(columns.LogicalColumnCount(), true);
  for (const auto& constraint : constraints) {
    if (constraint->type != ConstraintType::NOT_NULL) {
      continue;
    }
    auto& not_null = constraint->Cast<NotNullConstraint>();
    if (!not_null.index.IsValid()) {
      continue;
    }
    const auto index = not_null.index.index;
    if (index < nullable.size()) {
      nullable[index] = false;
    }
  }
  return nullable;
}

void LanceApplyColumnNullability(ArrowSchema& schema, const vector<bool>& nullable) {
  if (schema.children == nullptr) {
    return;
  }
  const std::span<ArrowSchema* const> children(schema.children,
                                               static_cast<size_t>(nullable.size()));
  for (idx_t i = 0; i < nullable.size(); i++) {
    if (children[i] == nullptr || nullable[i]) {
      continue;
    }
    children[i]->flags = static_cast<int64_t>(static_cast<uint64_t>(children[i]->flags) &
                                              ~static_cast<uint64_t>(ARROW_FLAG_NULLABLE));
  }
}

vector<string> LancePrimaryKeyColumns(const vector<unique_ptr<Constraint>>& constraints) {
  vector<string> out;
  for (const auto& constraint : constraints) {
    if (constraint->type != ConstraintType::UNIQUE) {
      continue;
    }
    const auto& unique = constraint->Cast<UniqueConstraint>();
    if (!unique.IsPrimaryKey()) {
      continue;
    }
    for (const auto& column : unique.GetColumnNames()) {
      out.push_back(column.GetIdentifierName());
    }
  }
  return out;
}

string LanceMemWalCompactionOptionsJson(bool retain_source_sstables) {
  if (retain_source_sstables) {
    return physical_ai::JsonObjectElements({{"mem_wal_compaction", "true"},
                                            {"fragment_compaction", "false"},
                                            {"index_maintenance", "false"},
                                            {"retain_mem_wal_sstables", "true"}});
  }
  return physical_ai::JsonObjectElements({{"mem_wal_compaction", "true"},
                                          {"fragment_compaction", "false"},
                                          {"index_maintenance", "false"}});
}

void LanceInitializeMemWalForNewTable(void* dataset, const vector<string>& primary_key_columns) {
  if (dataset == nullptr) {
    throw InternalException("Cannot initialize MemWAL on a missing Lance dataset");
  }
  if (LanceDatasetMemWalEnabled(dataset)) {
    return;
  }
  string options;
  if (primary_key_columns.empty()) {
    options = physical_ai::JsonObjectElements(
        {{"sharding",
          physical_ai::JsonObjectElements({{"kind", physical_ai::JsonQuote("unsharded")}})}});
  } else {
    const auto sharding = physical_ai::JsonObjectElements(
        {{"kind", physical_ai::JsonQuote("bucket")},
         {"column", physical_ai::JsonQuote(primary_key_columns[0])},
         {"num_buckets", std::to_string(LANCE_MEM_WAL_PRIMARY_KEY_BUCKETS)}});
    options = physical_ai::JsonObjectElements(
        {{"sharding", sharding},
         {"primary_key_columns", physical_ai::JsonQuotedArray(primary_key_columns)}});
  }
  if (lance_dataset_mem_wal_initialize(dataset, options.c_str()) != 0) {
    throw IOException("Failed to initialize MemWAL on the new Lance table" +
                      LanceFormatErrorSuffix());
  }
}

void LanceCompactMemWalBeforeIndex(void* dataset, bool retain_source_sstables) {
  if (dataset == nullptr || !LanceDatasetMemWalEnabled(dataset)) {
    return;
  }
  char* metrics = nullptr;
  const auto options = LanceMemWalCompactionOptionsJson(retain_source_sstables);
  const auto rc = lance_dataset_optimize_with_options(dataset, options.c_str(), &metrics);
  LanceFreeFfiString(metrics);
  if (rc != 0) {
    throw IOException("Failed to compact MemWAL generations before index operation" +
                      LanceFormatErrorSuffix());
  }
}

void LancePersistConstraints(void* dataset, const vector<unique_ptr<Constraint>>& constraints) {
  if (dataset == nullptr) {
    return;
  }
  const auto primary_key_columns = LancePrimaryKeyColumns(constraints);
  if (primary_key_columns.size() == 1) {
    const auto& column = primary_key_columns[0];
    const auto field_path = FormatLanceFieldPath({column});
    auto existing =
        LanceParseMetadataTsv(lance_dataset_list_field_metadata(dataset, field_path.c_str()),
                              "field metadata of primary key column \"" + column + "\"");
    const auto entry = existing.find(LANCE_FIELD_PRIMARY_KEY_POSITION_METADATA_KEY);
    if (entry == existing.end() || entry->second != "1") {
      if (lance_dataset_update_field_metadata(dataset, field_path.c_str(),
                                              LANCE_FIELD_PRIMARY_KEY_POSITION_METADATA_KEY,
                                              "1") != 0) {
        throw IOException("Failed to store the primary key position for column " + column +
                          " in the Lance dataset" + LanceFormatErrorSuffix());
      }
    }
  }
  const string text = SerializeConstraints(constraints);
  if (text.empty()) {
    return;
  }
  if (lance_dataset_update_schema_metadata(dataset, LANCE_SCHEMA_CONSTRAINTS_METADATA_KEY,
                                           text.c_str()) != 0) {
    throw IOException("Failed to store the table constraints in the Lance dataset: " + text +
                      LanceFormatErrorSuffix());
  }
}

std::optional<string> LanceReadTableComment(void* dataset) {
  const auto table_kvs =
      LanceParseMetadataTsv(lance_dataset_list_table_metadata(dataset), "table metadata");
  const auto comment = table_kvs.find(LANCE_COMMENT_METADATA_KEY);
  if (comment == table_kvs.end()) {
    return std::nullopt;
  }
  return comment->second;
}

unordered_map<string, string> LanceReadColumnMetadata(void* dataset, const string& column) {
  return LanceParseMetadataTsv(lance_dataset_list_field_metadata(dataset, column.c_str()),
                               "field metadata of column \"" + column + "\"");
}

std::optional<string> LanceReadColumnComment(void* dataset, const string& column) {
  const auto kvs = LanceReadColumnMetadata(dataset, column);
  const auto comment = kvs.find(LANCE_COMMENT_METADATA_KEY);
  if (comment == kvs.end()) {
    return std::nullopt;
  }
  return comment->second;
}

void LanceApplyTableCommentMetadata(void* dataset, CatalogEntry& entry) {
  if (const auto comment = LanceReadTableComment(dataset)) {
    entry.comment = Value(*comment);
  }
}

namespace {

string LanceCommentText(const Value& comment) {
  if (comment.IsNull()) {
    return {};
  }
  return comment.DefaultCastAs(LogicalType::VARCHAR).GetValue<string>();
}

}  // namespace

void LanceUpdateTableComment(void* dataset, const string& display_uri, const Value& comment) {
  const string text = LanceCommentText(comment);
  const int32_t rc = lance_dataset_update_table_metadata(dataset, LANCE_COMMENT_METADATA_KEY,
                                                         comment.IsNull() ? nullptr : text.c_str());
  if (rc != 0) {
    throw IOException("Failed to update table comment in Lance dataset: " + display_uri +
                      LanceFormatErrorSuffix());
  }
}

void LanceUpdateColumnComment(void* dataset, const string& display_uri, const string& column,
                              const Value& comment) {
  const string text = LanceCommentText(comment);
  const int32_t rc =
      lance_dataset_update_field_metadata(dataset, column.c_str(), LANCE_COMMENT_METADATA_KEY,
                                          comment.IsNull() ? nullptr : text.c_str());
  if (rc != 0) {
    throw IOException("Failed to update column comment in Lance dataset: " + display_uri +
                      LanceFormatErrorSuffix());
  }
}

namespace {

void PopulateColumnsFromArrowTable(ClientContext& context, ArrowTableSchema& arrow_table,
                                   ArrowSchema& schema, void* dataset, ColumnList& out_columns,
                                   vector<unique_ptr<Constraint>>* out_constraints) {
  const auto names = arrow_table.GetNames();
  const auto types = arrow_table.GetTypes();
  if (names.size() != types.size()) {
    throw InternalException("Arrow table schema returned mismatched names/types sizes");
  }

  out_columns = ColumnList();
  if (out_constraints != nullptr) {
    out_constraints->clear();
  }
  const std::span<ArrowSchema* const> children(schema.children, static_cast<size_t>(names.size()));
  for (idx_t i = 0; i < names.size(); i++) {
    if (names[i] == LANCE_ROW_ID_COLUMN_NAME) {
      continue;
    }
    ColumnDefinition col(Identifier(names[i]), types[i]);
    if (dataset != nullptr) {
      auto kvs = LanceParseMetadataTsv(lance_dataset_list_field_metadata(dataset, names[i].c_str()),
                                       "field metadata of column \"" + names[i] + "\"");
      auto comment_it = kvs.find(LANCE_COMMENT_METADATA_KEY);
      if (comment_it != kvs.end()) {
        col.SetComment(Value(comment_it->second));
      }
      auto default_it = kvs.find(LANCE_FIELD_DEFAULT_EXPR_METADATA_KEY);
      if (default_it != kvs.end()) {
        Parser parser(context);
        auto default_exprs = parser.ParseExpressionList(default_it->second);
        if (default_exprs.size() != 1) {
          throw IOException("Lance field '%s' stores an invalid DuckDB default expression",
                            names[i]);
        }
        col.SetDefaultValue(std::move(default_exprs[0]));
      }
    }
    out_columns.AddColumn(std::move(col));

    if (out_constraints != nullptr) {
      auto* child = children[i];
      if ((child != nullptr) &&
          (static_cast<uint64_t>(child->flags) & static_cast<uint64_t>(ARROW_FLAG_NULLABLE)) == 0) {
        out_constraints->push_back(make_uniq<NotNullConstraint>(LogicalIndex(i)));
      }
    }
  }

  if (dataset != nullptr && out_constraints != nullptr) {
    auto kvs =
        LanceParseMetadataTsv(lance_dataset_list_schema_metadata(dataset), "schema metadata");
    auto constraints = kvs.find(LANCE_SCHEMA_CONSTRAINTS_METADATA_KEY);
    if (constraints != kvs.end()) {
      ReflectConstraints(context, constraints->second, *out_constraints);
    }
  }
}

void PopulateColumnsFromArrowSchema(ClientContext& context, ArrowSchema& schema, void* dataset,
                                    ColumnList& out_columns,
                                    vector<unique_ptr<Constraint>>* out_constraints,
                                    vector<string>* out_coerced_columns) {
  auto coerced = LanceCoerceArrowSchemaForDuckDB(schema);
  if (out_coerced_columns != nullptr) {
    *out_coerced_columns = std::move(coerced);
  }

  ArrowTableSchema arrow_table;
  ArrowTableFunction::PopulateArrowTableSchema(context, arrow_table, schema);
  PopulateColumnsFromArrowTable(context, arrow_table, schema, dataset, out_columns,
                                out_constraints);
}

}  // namespace

void LancePopulateColumnsFromDataset(ClientContext& context, void* dataset, ColumnList& out_columns,
                                     vector<unique_ptr<Constraint>>* out_constraints,
                                     vector<string>* out_coerced_columns) {
  OwnedArrowSchema schema_root;
  ArrowTableSchema arrow_table;
  vector<string> column_names;
  vector<LogicalType> column_types;
  vector<Identifier> names;
  vector<string> coerced_columns;
  LanceLoadArrowSchema(context, lance_get_schema_for_scan(dataset), "Lance", {},
                       {&schema_root.arrow_schema, &arrow_table, &column_names, &column_types, true,
                        &coerced_columns},
                       column_types, names);
  if (out_coerced_columns != nullptr) {
    *out_coerced_columns = std::move(coerced_columns);
  }
  PopulateColumnsFromArrowTable(context, arrow_table, schema_root.arrow_schema, dataset,
                                out_columns, out_constraints);
}

void LancePopulateColumnsFromArrowSchema(ClientContext& context, ArrowSchema& schema,
                                         ColumnList& out_columns,
                                         vector<string>* out_coerced_columns) {
  PopulateColumnsFromArrowSchema(context, schema, nullptr, out_columns, nullptr,
                                 out_coerced_columns);
}

void LanceAssignNames(vector<Identifier>& out, const vector<string>& names) {
  out.clear();
  out.reserve(names.size());
  for (const auto& name : names) {
    out.emplace_back(name);
  }
}

bool LanceIsTableFilterHint(const TableFilter& filter) {
  if (filter.filter_type == TableFilterType::LEGACY_OPTIONAL_FILTER ||
      filter.filter_type == TableFilterType::LEGACY_DYNAMIC_FILTER) {
    return true;
  }
  if (filter.filter_type != TableFilterType::EXPRESSION_FILTER) {
    return false;
  }
  const auto& expr_filter = filter.Cast<ExpressionFilter>();
  if (!expr_filter.expr) {
    return false;
  }
  return ExpressionFilter::IsOptionalFilter(filter);
}

void ApplyDuckDBFilters(ClientContext& context, TableFilterSet& filters, DataChunk& chunk,
                        SelectionVector& sel) {
  if (chunk.size() == 0) {
    return;
  }
  unique_ptr<Expression> combined;
  for (auto& it : filters) {
    if (LanceIsTableFilterHint(it.Filter())) {
      continue;
    }
    auto scan_col_idx = it.GetIndex();
    if (scan_col_idx >= chunk.ColumnCount()) {
      continue;
    }
    BoundReferenceExpression const col_expr(chunk.data[scan_col_idx].GetType(),
                                            NumericCast<storage_t>(scan_col_idx.GetIndex()));
    auto expr = it.Filter().ToExpression(col_expr);
    if (!combined) {
      combined = std::move(expr);
    } else {
      auto conj = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
      conj->GetChildrenMutable().push_back(std::move(combined));
      conj->GetChildrenMutable().push_back(std::move(expr));
      combined = std::move(conj);
    }
  }
  if (!combined) {
    return;
  }
  ExpressionExecutor executor(context, *combined);
  auto selected = executor.SelectExpression(chunk, sel);
  if (selected != chunk.size()) {
    chunk.Slice(sel, selected);
  }
}

bool TryExtractLanceRowIds(Vector& rowid_vec, idx_t count, vector<uint64_t>& out_row_ids,
                           string& out_error) {
  out_row_ids.clear();
  out_error.clear();

  UnifiedVectorFormat format;
  rowid_vec.ToUnifiedFormat(format);
  const std::span<const int64_t> row_ids(UnifiedVectorFormat::GetData<int64_t>(format),
                                         STANDARD_VECTOR_SIZE);

  out_row_ids.reserve(count);
  for (idx_t i = 0; i < count; i++) {
    auto idx = format.sel->get_index(i);
    if (!format.validity.RowIsValid(idx)) {
      out_error = "target rowid is NULL for a mutating action";
      return false;
    }
    auto rowid = row_ids[idx];
    if (rowid < 0) {
      out_error = "target rowid must be non-negative";
      return false;
    }
    out_row_ids.push_back(NumericCast<uint64_t>(rowid));
  }

  return true;
}

void LanceStreamInitGlobalProjection(const TableFunctionInitInput& input,
                                     const vector<LogicalType>& types,
                                     LanceStreamGlobalState& global) {
  global.projection_ids = input.projection_ids;
  if (input.projection_ids.empty()) {
    return;
  }
  global.scanned_types.reserve(input.column_ids.size());
  for (auto col_id : input.column_ids) {
    if (col_id >= types.size()) {
      throw IOException("Invalid column id in projection");
    }
    global.scanned_types.push_back(types[col_id]);
  }
}

void LanceStreamApplyFilterIR(const LanceFilterIRBuildResult& table_filters,
                              const vector<string>& extra_parts, bool prefilter,
                              string& out_filter_ir, bool& out_filter_pushed_down) {
  auto filter_parts = table_filters.parts;
  if (!extra_parts.empty()) {
    filter_parts.reserve(filter_parts.size() + extra_parts.size());
    for (const auto& part : extra_parts) {
      filter_parts.push_back(part);
    }
  }
  vector<string> unique_parts;
  unique_parts.reserve(filter_parts.size());
  for (auto& part : filter_parts) {
    if (part.empty() ||
        std::find(unique_parts.begin(), unique_parts.end(), part) != unique_parts.end()) {
      continue;
    }
    unique_parts.push_back(std::move(part));
  }
  filter_parts = std::move(unique_parts);

  string filter_ir_msg;
  if (!filter_parts.empty()) {
    if (!TryEncodeLanceFilterIRMessage(filter_parts, filter_ir_msg)) {
      filter_ir_msg.clear();
    }
    out_filter_ir = std::move(filter_ir_msg);
  }
  if (prefilter && !table_filters.parts.empty() && out_filter_ir.empty()) {
    throw IOException("Failed to encode Lance filter IR");
  }
  out_filter_pushed_down = table_filters.all_filters_pushed && !out_filter_ir.empty();
}

unique_ptr<LanceStreamLocalState> LanceStreamInitLocalState(ExecutionContext& context,
                                                            TableFunctionInitInput& input,
                                                            LanceStreamGlobalState& global) {
  auto chunk = make_uniq<ArrowArrayWrapper>();
  auto result = make_uniq<LanceStreamLocalState>(std::move(chunk), context.client);
  result->column_ids = input.column_ids;
  result->filters = input.filters.get();
  result->filter_pushed_down = global.filter_pushed_down;
  if (global.CanRemoveFilterColumns()) {
    result->all_columns.Initialize(context.client, global.scanned_types);
  }
  return result;
}
}  // namespace duckdb
