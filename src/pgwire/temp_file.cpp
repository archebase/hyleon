#include "hyleon/pgwire/temp_file.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "hyleon/common/text/hex.hpp"
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {

namespace {

constexpr int kCreateAttempts = 8;

constexpr size_t kTokenBytes = 4;

}

std::string DefaultTempFilePrefix(std::string_view stem) {
  thread_local std::mt19937_64 generator([] {
    std::random_device device;
    std::seed_seq seed{device(), device(), device(), device()};
    return std::mt19937_64(seed);
  }());
  const auto value = static_cast<uint32_t>(generator());
  std::string prefix(stem);
  prefix.append(std::to_string(::getpid()));
  prefix.push_back('-');
  for (size_t index = 0; index < kTokenBytes; index++) {
    AppendHexByte(prefix, static_cast<uint8_t>(value >> ((kTokenBytes - 1 - index) * 8)));
  }
  return prefix;
}

std::error_code StandardTempDirectory(std::string& directory) {
  directory.clear();
  std::error_code error;
  const std::filesystem::path path = std::filesystem::temp_directory_path(error);
  if (error) {
    return error;
  }
  directory = path.string();
  return {};
}

void ConfiguredTempDirectory(duckdb::ClientContext& context, std::string& directory) {
  directory.clear();
  const auto& configured = duckdb::BufferManager::GetBufferManager(context).GetTemporaryDirectory();
  std::error_code path_error;
  if (configured.empty() || !std::filesystem::path(configured).is_absolute() ||
      !std::filesystem::is_directory(configured, path_error)) {
    return;
  }
  directory = configured;
}

void ConfiguredTempDirectory(duckdb::Connection& connection, std::string& directory) {
  if (connection.context == nullptr) {
    directory.clear();
    return;
  }
  ConfiguredTempDirectory(*connection.context, directory);
}

std::error_code CreateTempFile(const std::string& directory, std::string_view prefix,
                               std::string_view suffix, int& descriptor, std::string& path) {
  for (int attempt = 0; attempt < kCreateAttempts; attempt++) {
    std::string name(prefix);
    if (attempt > 0) {
      name.push_back('-');
      name.append(std::to_string(attempt));
    }
    name.append(suffix);
    const std::string candidate = (std::filesystem::path(directory) / name).string();
    const int opened =
        ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (opened >= 0) {
      descriptor = opened;
      path = candidate;
      return {};
    }
    if (errno != EEXIST) {
      return {errno, std::system_category()};
    }
  }
  return std::make_error_code(std::errc::file_exists);
}

TempFile::TempFile(std::string path, int descriptor)
    : path_(std::move(path)), descriptor_(descriptor) {}

TempFile::~TempFile() {
  Close();
  Remove();
}

TempFile::TempFile(TempFile&& other) noexcept
    : path_(std::move(other.path_)), descriptor_(other.descriptor_) {
  other.path_.clear();
  other.descriptor_ = -1;
}

TempFile& TempFile::operator=(TempFile&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  Close();
  Remove();
  path_ = std::move(other.path_);
  descriptor_ = other.descriptor_;
  other.path_.clear();
  other.descriptor_ = -1;
  return *this;
}

void TempFile::Close() noexcept {
  if (descriptor_ < 0) {
    return;
  }
  const int descriptor = descriptor_;
  descriptor_ = -1;
  while (::close(descriptor) != 0 && errno == EINTR) {
  }
}

void TempFile::Remove() noexcept {
  if (path_.empty()) {
    return;
  }
  const std::string path = std::move(path_);
  path_.clear();
  std::error_code error;
  std::filesystem::remove(path, error);
}

void TempFile::Release(int& descriptor, std::string& path) noexcept {
  descriptor = descriptor_;
  descriptor_ = -1;
  path = std::move(path_);
  path_.clear();
}

}
