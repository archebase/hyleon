#pragma once

#include <exception>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types.hpp"
#include "hyleon/common/bytes/little_endian.hpp"

namespace hyleon::storage {

using duckdb::FileFlags;
using duckdb::FileHandle;
using duckdb::FileSystem;
using duckdb::IOException;
using duckdb::unique_ptr;
using hyleon::common::ByteRange;
using std::string;

inline void WriteAll(FileHandle& file, std::string_view bytes, std::string_view context) {
  idx_t written = 0;
  const auto size = static_cast<idx_t>(bytes.size());
  while (written < size) {
    const auto remaining = ByteRange(const_cast<char*>(bytes.data()), written, size - written);
    const auto step = file.Write(remaining.data(), size - written);
    if (step <= 0) {
      throw IOException("%s: the write stopped after %llu of %llu bytes", string(context), written,
                        size);
    }
    written += static_cast<idx_t>(step);
  }
}

inline void ReadBlock(FileHandle& file, char* data, idx_t size, std::string_view context) {
  idx_t read_total = 0;
  while (read_total < size) {
    const auto step =
        file.Read(ByteRange(data, read_total, size - read_total).data(), size - read_total);
    if (step <= 0) {
      throw IOException("%s: the read stopped after %llu of %llu bytes", string(context),
                        read_total, size);
    }
    read_total += static_cast<idx_t>(step);
  }
}

inline void CopyFileBytes([[maybe_unused]] FileSystem& fs, FileHandle& source, FileHandle& target,
                          std::string_view context) {
  std::vector<char> buffer(static_cast<size_t>(65536));
  while (true) {
    const auto read = source.Read(buffer.data(), buffer.size());
    if (read <= 0) {
      break;
    }
    WriteAll(target, std::string_view(buffer.data(), static_cast<size_t>(read)), context);
  }
}

inline unique_ptr<FileHandle> OpenExclusiveFile(FileSystem& fs, const std::string& path) {
  return fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
                               FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
}

inline void StageIntoFile(FileSystem& fs, const std::string& target,
                          const std::vector<std::string>& overwrite_guard,
                          const std::function<void(FileHandle&)>& fill) {
  for (const auto& guarded : overwrite_guard) {
    if (fs.FileExists(guarded)) {
      throw IOException("cannot write %s: the path already exists", guarded.c_str());
    }
  }
  const auto staged_path = target + ".tmp";
  if (fs.FileExists(staged_path)) {
    throw IOException("cannot write %s: the path already exists", staged_path);
  }
  auto staged = OpenExclusiveFile(fs, staged_path);
  try {
    fill(*staged);
    staged->Close();
    fs.MoveFile(staged_path, target);
  } catch (std::exception&) {
    staged->Close();
    fs.TryRemoveFile(staged_path);
    throw;
  }
}

}
