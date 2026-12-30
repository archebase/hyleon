#include "detail/location_options.hpp"
#include "duckdb/hyleon/storage/lance/dataset/http_byte_count.hpp"
#include "duckdb/hyleon/storage/lance/lance_common.hpp"
#include "duckdb/hyleon/storage/lance/lance_storage.hpp"
#include "duckdb/hyleon/storage/lance/sql/dataset_name.hpp"
#include "duckdb/hyleon/storage/lance/sql/uri_scheme.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include "duckdb/common/string_util.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
#include "duckdb/logging/logger.hpp"
#include "httplib.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/string_util.hpp"
#include "hyleon/common/text/uri.hpp"
#include "hyleon/common/text/whitespace.hpp"
namespace duckdb::hyleon::storage::lance {

namespace {

string LanceCatalogOwnerFilePath(const string& uri) {
  const auto location = ::hyleon::common::text::TrimTrailingSlashes(uri);
  return duckdb::hyleon::storage::JoinStoragePath(location, kLanceCatalogOwnerFile);
}
struct LanceLocationScheme {
  string prefix;
  string location;
};

bool SplitLanceLocationScheme(const string& uri, LanceLocationScheme& out) {
  if (!::hyleon::common::text::UriHasScheme(uri)) {
    out.prefix.clear();
    out.location = uri;
    return false;
  }
  out.prefix = string(::hyleon::common::text::UriSchemeOf(uri)) +
               string(::hyleon::common::text::kUriSchemeSeparator);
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
}
LanceStorageOptions LanceLocationStorageOptions(ClientContext& context, const string& path,
                                                string& out_open_path) {
  LanceResolvedStorageOptions const options(context, path);
  out_open_path = options.OpenPath();
  return {options.Keys(), options.Values()};
}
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
                      ? string(". The dataset is marked ") + kLanceDeletingMarkerFile +
                            " and the next statement that takes the name "
                            "removes what is left of it"
                      : string();
  throw IOException("Cannot remove the Lance dataset \"%s\": %s%s", dataset, detail, leftover);
}

string ReadLanceCatalogOwnerFile(ClientContext& context, const string& directory) {
  auto content = ReadLanceLocationText(context, LanceCatalogOwnerFilePath(directory));
  if (content.empty()) {
    const auto legacy_path =
        duckdb::hyleon::storage::JoinStoragePath(directory, kLanceLegacyCatalogOwnerFile);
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
  content = ::hyleon::common::text::TrimSpaceCopy(content);
  return content;
}

string NormalizeLanceStorageLocation(const string& uri) {
  if (uri.empty()) {
    return uri;
  }
  const auto normalized = LanceNormalizeS3Scheme(uri);
  if (::hyleon::common::text::UriIsLocalFileScheme(normalized)) {
    return NormalizeLanceStorageLocation(
        string(::hyleon::common::text::UriWithoutFileScheme(normalized)));
  }
  LanceLocationScheme scheme;
  if (!SplitLanceLocationScheme(normalized, scheme)) {
    std::error_code error;
    auto resolved =
        std::filesystem::weakly_canonical(std::filesystem::path(scheme.location), error);
    if (!error) {
      return ::hyleon::common::text::TrimTrailingSlashes(resolved.string());
    }
    return ::hyleon::common::text::TrimTrailingSlashes(LexicallyNormalizedLanceLocation(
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
    auto path = duckdb::hyleon::storage::JoinStoragePath(directory, name);
    result.push_back({std::move(name), std::move(path), kind == "dir"});
  }
  return result;
}

bool LanceStorageLocationMarkedForDeletion(ClientContext& context, const string& dataset) {
  if (LanceStorageLocationFileExists(
          context, duckdb::hyleon::storage::JoinStoragePath(dataset, kLanceDeletingMarkerFile))) {
    return true;
  }
  return LanceStorageLocationFileExists(
      context, duckdb::hyleon::storage::JoinStoragePath(dataset, kLanceLegacyDeletingMarkerFile));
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
    if (!::hyleon::common::text::EqualFold(recorded, owned.owner)) {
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
  if (!::hyleon::common::text::EqualFold(written, owned.owner)) {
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
  if (!::hyleon::common::text::EqualFold(ReadLanceCatalogOwnerFile(context, uri), owner)) {
    return;
  }
  RemoveLanceLocationObject(context, path);
}

bool LanceStorageLocationsEqual(const string& left, const string& right) {
  if (left.empty() || right.empty()) {
    return false;
  }
  return ::hyleon::common::text::TrimTrailingSlashes(left) ==
         ::hyleon::common::text::TrimTrailingSlashes(right);
}

bool LanceStorageLocationContains(const string& outer, const string& inner) {
  if (outer.empty() || inner.empty()) {
    return false;
  }
  auto outer_path = ::hyleon::common::text::TrimTrailingSlashes(outer);
  auto inner_path = ::hyleon::common::text::TrimTrailingSlashes(inner);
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
  if (!::hyleon::common::text::UriIsRemoteLocation(location) &&
      !std::filesystem::is_directory(location)) {
    return;
  }

  ReleaseLanceCatalogOwnership(context, location, owned.owner);

  auto is_kept = [&](const string& path) {
    return keep.contains(NormalizeLanceStorageLocation(path));
  };
  auto belongs_to_another_database = [&](const string& directory) {
    auto recorded_owner = ReadLanceCatalogOwnerFile(context, directory);
    return !recorded_owner.empty() &&
           !::hyleon::common::text::EqualFold(recorded_owner, owned.owner);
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

  if (::hyleon::common::text::UriIsRemoteLocation(location)) {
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

constexpr idx_t kHttpSourceMaxRedirects = 3;
constexpr int kHttpSourceConnectTimeoutS = 30;
constexpr int kHttpSourceReadTimeoutS = 120;
constexpr int kHttpSourceWriteTimeoutS = 30;

bool IsHttpSourceLocation(const string& uri) {
  return ::hyleon::common::text::UriIsHttpScheme(uri);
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
  if (!::hyleon::common::text::UriHasScheme(uri)) {
    error = "the url carries no scheme";
    return false;
  }
  if (!::hyleon::common::text::UriIsHttpScheme(uri)) {
    error =
        "scheme \"" + string(::hyleon::common::text::UriSchemeOf(uri)) + "\" is not http or https";
    return false;
  }
  ::hyleon::common::text::UriParts parts;
  if (!::hyleon::common::text::UriSplitPath(uri, parts)) {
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
  out.scheme = ::hyleon::common::text::FoldAscii(parts.scheme);
  out.origin = ::hyleon::common::text::UriOrigin(parts);
  out.target = std::move(target);
  return true;
}

bool TryResolveHttpRedirect(const HttpSourceUrl& current, const string& location,
                            HttpSourceUrl& next, string& error) {
  auto target = location;
  target = ::hyleon::common::text::TrimSpaceCopy(target);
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
  if (::hyleon::common::text::UriHasScheme(target)) {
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
    client.set_connection_timeout(kHttpSourceConnectTimeoutS, 0);
    client.set_read_timeout(kHttpSourceReadTimeoutS, 0);
    client.set_write_timeout(kHttpSourceWriteTimeoutS, 0);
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
      if (redirects >= kHttpSourceMaxRedirects) {
        ThrowHttpSourceError(uri, "the url redirected more than " +
                                      std::to_string(kHttpSourceMaxRedirects) + " times");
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

}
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

}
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
  return duckdb::hyleon::storage::lance::dataset::TryParseHttpByteCount;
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

}
