#pragma once

#include "duckdb.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result.hpp"
#include "hyleon/common/bytes/little_endian.hpp"
#include "hyleon/sql/functions/video_decode.hpp"

#include <unistd.h>

#include <fcntl.h>
#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "catch.hpp"

using namespace hyleon::sql;
using namespace ::hyleon::common;

namespace hyleon::testing {

inline std::vector<std::vector<std::string>> Rows(duckdb::QueryResult& result) {
  std::vector<std::vector<std::string>> rows;
  while (true) {
    auto chunk = result.Fetch();
    if (!chunk || chunk->size() == 0) {
      break;
    }
    for (duckdb::idx_t row = 0; row < chunk->size(); row++) {
      std::vector<std::string> values;
      for (duckdb::idx_t column = 0; column < chunk->ColumnCount(); column++) {
        values.push_back(chunk->GetValue(column, row).ToString());
      }
      rows.push_back(std::move(values));
    }
  }
  return rows;
}

inline std::vector<std::string> RowsAsText(duckdb::QueryResult& result) {
  std::vector<std::string> rows;
  while (true) {
    auto chunk = result.Fetch();
    if (!chunk || chunk->size() == 0) {
      break;
    }
    for (duckdb::idx_t row = 0; row < chunk->size(); row++) {
      std::string rendered;
      for (duckdb::idx_t column = 0; column < chunk->ColumnCount(); column++) {
        if (column > 0) {
          rendered += "|";
        }
        rendered += chunk->GetValue(column, row).ToString();
      }
      rows.push_back(std::move(rendered));
    }
  }
  return rows;
}

inline void RequireResult(const duckdb::QueryResult* result, const std::string& what,
                          const std::string& sql) {
  INFO("statement: " << sql);
  if (result == nullptr) {
    FAIL(what << " returned no result: " << sql);
  }
}

inline std::vector<std::string> QueryRowsAsText(duckdb::Connection& connection,
                                                const std::string& sql) {
  auto result = connection.Query(sql);
  RequireResult(result.get(), "query", sql);
  if (result->HasError()) {
    FAIL("query failed: " << sql << ": " << result->GetError());
  }
  return RowsAsText(*result);
}

inline std::string ExecuteExpectError(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  RequireResult(result.get(), "query", sql);
  REQUIRE((result->HasError()));
  return result->GetError();
}

inline void ExecuteExpectErrorContaining(duckdb::Connection& connection, const std::string& sql,
                                         const std::vector<std::string>& fragments) {
  const auto error = ExecuteExpectError(connection, sql);
  INFO("error: " << error);
  for (const auto& fragment : fragments) {
    INFO("fragment: " << fragment);
    REQUIRE((error.find(fragment) != std::string::npos));
  }
}

inline void ExecuteExpectErrorContaining(duckdb::Connection& connection, const std::string& sql,
                                         const std::string& fragment) {
  ExecuteExpectErrorContaining(connection, sql, std::vector<std::string>{fragment});
}

inline std::string SqlLiteral(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 2);
  out.push_back('\'');
  for (const char character : value) {
    if (character == '\'') {
      out += "''";
    } else {
      out.push_back(character);
    }
  }
  out.push_back('\'');
  return out;
}

inline std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  REQUIRE(input.good());
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

inline void PutU32(std::string& out, uint32_t value) {
  ::hyleon::common::WriteU32(out, value);
}

inline std::string SampleH264() {
  return ReadFile("tests/sql/functions/video/data/frames.h264");
}

inline std::string SampleJpeg() {
  return hyleon::sql::DecodeH264FramesToJpeg(SampleH264(), {0})[0];
}

struct FrameSize {
  int32_t width = 0;
  int32_t height = 0;
};

inline FrameSize JpegDimensions(const std::string& jpeg) {
  std::size_t pos = 2;
  while (pos + 9 <= jpeg.size()) {
    REQUIRE((static_cast<unsigned char>(jpeg[pos]) == 0xFF));
    const auto marker = static_cast<unsigned char>(jpeg[pos + 1]);
    const auto segment = ::hyleon::common::ReadBigEndianU16(jpeg, pos + 2);
    const bool is_start_of_frame =
        marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
    if (is_start_of_frame) {
      const auto height = static_cast<int32_t>(::hyleon::common::ReadBigEndianU16(jpeg, pos + 5));
      const auto width = static_cast<int32_t>(::hyleon::common::ReadBigEndianU16(jpeg, pos + 7));
      return FrameSize{width, height};
    }
    pos += 2 + segment;
  }
  FAIL("the JPEG carries no start-of-frame marker");
  return FrameSize{};
}

inline void WriteFile(const std::string& path, const std::string& bytes) {
  std::ofstream output(path, std::ios::binary);
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

inline void RemoveTree(const std::string& path) {
  std::error_code ignored;
  std::filesystem::remove_all(path, ignored);
}

inline std::string UniqueScratchPath(std::string_view stem) {
  static std::atomic<uint64_t> counter{0};
  std::ostringstream name;
  name << stem << '-' << ::getpid() << '-' << counter.fetch_add(1);
  return name.str();
}

class ScratchPath {
public:
  explicit ScratchPath(const std::string& path) : path_(UniqueScratchPath(path)) {
    Remove();
  }

  ~ScratchPath() {
    Remove();
  }

  ScratchPath(const ScratchPath&) = delete;
  ScratchPath& operator=(const ScratchPath&) = delete;
  ScratchPath(ScratchPath&&) = delete;
  ScratchPath& operator=(ScratchPath&&) = delete;

  [[nodiscard]] const char* c_str() const {
    return path_.c_str();
  }

  operator const std::string&() const {
    return path_;
  }

  void Remove() const {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }

private:
  std::string path_;
};

inline std::string operator+(const std::string& left, const ScratchPath& right) {
  return left + static_cast<const std::string&>(right);
}

inline std::string operator+(const ScratchPath& left, const char* right) {
  return static_cast<const std::string&>(left) + right;
}

inline std::string operator+(const char* left, const ScratchPath& right) {
  return left + static_cast<const std::string&>(right);
}

inline void RequireContains(const std::string& path, const std::string& needle) {
  const auto file = ReadFile(path);
  INFO(path << " holds: " << file);
  REQUIRE((file.find(needle) != std::string::npos));
}

inline void Run(duckdb::Connection& connection, const std::string& sql) {
  auto result = connection.Query(sql);
  RequireResult(result.get(), "statement", sql);
  if (result->HasError()) {
    FAIL("statement failed: " << sql << ": " << result->GetError());
  }
}

inline std::vector<std::pair<std::string, int>> OpenFileDescriptorEntries(std::error_code& error) {
  std::vector<std::pair<std::string, int>> entries;
  error.clear();
#if defined(__linux__)
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", error)) {
    const std::string name = entry.path().filename().string();
    int fd = 0;
    const std::string_view view(name);
    const auto parsed = std::from_chars(view.begin(), view.end(), fd);
    if (parsed.ec != std::errc() || parsed.ptr != view.end()) {
      continue;
    }
    entries.emplace_back(name, fd);
  }
#else
  rlimit limit{};
  if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) {
    error.assign(errno, std::generic_category());
    return entries;
  }
  rlim_t upper = limit.rlim_cur;
  if (upper == RLIM_INFINITY || upper > static_cast<rlim_t>(65536)) {
    upper = static_cast<rlim_t>(65536);
  }
  for (int fd = 0; fd < static_cast<int>(upper); ++fd) {
    if (::fcntl(fd, F_GETFD) != -1) {
      entries.emplace_back(std::to_string(fd), fd);
    }
  }
#endif
  return entries;
}

inline int CountOpenFileDescriptors() {
  std::error_code error;
  const auto entries = OpenFileDescriptorEntries(error);
  INFO("reading open file descriptors failed: " << error.message());
  REQUIRE_FALSE(error);
  return static_cast<int>(entries.size());
}

class OpenDescriptors {
public:
  OpenDescriptors() : baseline_(Read()) {
    for (const auto& entry : Entries()) {
      baseline_set_.insert(entry.first);
    }
    REQUIRE_FALSE(error_);
  }

  OpenDescriptors(const OpenDescriptors&) = delete;
  OpenDescriptors& operator=(const OpenDescriptors&) = delete;
  OpenDescriptors(OpenDescriptors&&) = delete;
  OpenDescriptors& operator=(OpenDescriptors&&) = delete;

  ~OpenDescriptors() {
    for (const auto& entry : Entries()) {
      if (!baseline_set_.contains(entry.first)) {
        ::close(entry.second);
      }
    }
  }

  [[nodiscard]] int Added() const {
    return Read() - baseline_;
  }

  [[nodiscard]] bool GrewPast(int allowed) const {
    return Added() > allowed;
  }

private:
  std::vector<std::pair<std::string, int>> Entries() {
    return OpenFileDescriptorEntries(error_);
  }

  [[nodiscard]] static int Read() {
    std::error_code error;
    return static_cast<int>(OpenFileDescriptorEntries(error).size());
  }

  int baseline_ = 0;
  std::set<std::string> baseline_set_;
  std::error_code error_;
};

inline std::vector<std::string> TempEntriesIn(const std::string& directory) {
  std::vector<std::string> names;
  std::error_code error;
  for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
    names.push_back(entry.path().filename().string());
  }
  INFO("reading " << directory << " failed: " << error.message());
  REQUIRE_FALSE(error);
  std::sort(names.begin(), names.end());
  return names;
}

}
