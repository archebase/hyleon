#pragma once

#include "duckdb.hpp"

#include <cerrno>
#include <cstddef>
#include <string>
#include <string_view>
#include <system_error>

#include <unistd.h>

namespace hyleon::pgwire {

inline bool WriteAllToDescriptor(int descriptor, std::string_view bytes) {
  while (!bytes.empty()) {
    const ssize_t written = ::write(descriptor, bytes.data(), bytes.size());
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (written == 0) {
      return false;
    }
    bytes.remove_prefix(static_cast<size_t>(written));
  }
  return true;
}

std::error_code StandardTempDirectory(std::string& directory);

void ConfiguredTempDirectory(duckdb::ClientContext& context, std::string& directory);

void ConfiguredTempDirectory(duckdb::Connection& connection, std::string& directory);

std::string DefaultTempFilePrefix(std::string_view stem);

std::error_code CreateTempFile(const std::string& directory, std::string_view prefix,
                               std::string_view suffix, int& descriptor, std::string& path);

class TempFile {
public:
  TempFile() = default;
  TempFile(std::string path, int descriptor);
  ~TempFile();

  void Close() noexcept;
  void Remove() noexcept;
  void Release(int& descriptor, std::string& path) noexcept;

  [[nodiscard]] int Descriptor() const noexcept {
    return descriptor_;
  }

  [[nodiscard]] const std::string& Path() const noexcept {
    return path_;
  }

  [[nodiscard]] bool OwnsFile() const noexcept {
    return !path_.empty();
  }

  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;
  TempFile(TempFile&& other) noexcept;
  TempFile& operator=(TempFile&& other) noexcept;

private:
  std::string path_;
  int descriptor_ = -1;
};

}
