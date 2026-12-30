#include "duckdb/hyleon/functions/library/library_path.hpp"

#include <filesystem>
#include <string>
#include <system_error>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/hyleon/extension/session_option.hpp"
#include "duckdb/hyleon/storage/storage_path.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/common/failure/errors.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::functions::library {}
using namespace duckdb::hyleon::functions::library;
namespace duckdb::hyleon::storage {}
using namespace duckdb::hyleon::storage;
using namespace ::hyleon::common::bytes;
using namespace ::hyleon::common::failure;

namespace duckdb::hyleon::functions::library {

namespace {

constexpr const char* kExtensionSuffix = ".duckdb_extension";

bool IsInside(const std::string& directory, const std::string& candidate) {
  if (directory.empty()) {
    return false;
  }
  std::error_code error;
  const auto root = std::filesystem::weakly_canonical(directory, error);
  if (error) {
    return false;
  }
  const auto target = std::filesystem::weakly_canonical(candidate, error);
  if (error) {
    return false;
  }
  auto root_it = root.begin();
  auto target_it = target.begin();
  for (; root_it != root.end(); ++root_it, ++target_it) {
    if (target_it == target.end() || *root_it != *target_it) {
      return false;
    }
  }
  return true;
}

std::string CanonicalLibraryPath(const std::string& candidate) {
  std::error_code error;
  const auto canonical = std::filesystem::weakly_canonical(candidate, error);
  return error ? candidate : canonical.string();
}

}

std::string DynamicLibraryPath(ClientContext& context) {
  return duckdb::hyleon::extension::ReadOptionText(context, HYLEON_FUNCTION_OPTIONS(),
                                                   kHyleonFunctionOptionDynamicLibraryPath);
}

std::string DigestOfFile(ClientContext& context, const std::string& path) {
  Connection connection(DatabaseInstance::GetDatabase(context));
  auto result =
      connection.Query("SELECT sha256(content) FROM read_blob(" + SQLString::ToString(path) + ")");
  if (::hyleon::common::failure::Failed(result.get())) {
    throw IOException("cannot read the shared library " + path + ": " +
                      ::hyleon::common::failure::DescribeFailure(result.get()).message);
  }
  auto chunk = result->Fetch();
  const auto content_digest =
      chunk && chunk->size() > 0 ? chunk->GetValue(0, 0).ToString() : std::string();
  if (content_digest.empty()) {
    throw IOException("cannot compute the content digest of the shared library " + path);
  }
  return content_digest;
}

std::string ResolveLibraryPath(ClientContext& context, const std::string& declared) {
  if (declared.empty()) {
    throw InvalidInputException("AS needs a shared library name");
  }
  const auto search_path = DynamicLibraryPath(context);
  const bool looks_like_path =
      declared.find('/') != std::string::npos || declared.find('.') != std::string::npos;
  if (!looks_like_path) {
    if (search_path.empty()) {
      throw InvalidInputException(
          "cannot find the function library %s: this server has no dynamic_library_path, so a bare "
          "library name has nowhere to be searched for",
          declared);
    }
    const std::string candidate =
        duckdb::hyleon::storage::JoinStoragePath(search_path, declared + kExtensionSuffix);
    if (!std::filesystem::exists(candidate)) {
      throw IOException("cannot find the function library %s in %s", declared, search_path);
    }
    return CanonicalLibraryPath(candidate);
  }
  const std::string candidate =
      std::filesystem::path(declared).is_absolute()
          ? declared
          : duckdb::hyleon::storage::JoinStoragePath(search_path, declared);
  if (!HasSuffix(candidate, kExtensionSuffix)) {
    throw InvalidInputException(
        "the engine loads a function library only out of a file ending with %s, so %s is not one",
        kExtensionSuffix, declared);
  }
  const auto canonical_candidate = CanonicalLibraryPath(candidate);
  if (!IsInside(search_path, canonical_candidate)) {
    throw PermissionException(
        "the function library %s is outside dynamic_library_path; this server only loads libraries "
        "that live in %s",
        canonical_candidate, search_path.empty() ? std::string("(unset)") : search_path);
  }
  if (!std::filesystem::exists(canonical_candidate)) {
    throw IOException("cannot find the function library " + declared);
  }
  return canonical_candidate;
}

}
