#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <string>
#include <thread>

#include "catch.hpp"
#include "pgwire/temp_file.hpp"

namespace {

using hyleon::pgwire::WriteAllToDescriptor;

void RemoveFile(const std::string& path) {
  REQUIRE((std::remove(path.c_str()) == 0 || errno == ENOENT));
}

std::string ReadWholeFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  REQUIRE((fd >= 0));
  std::string bytes;
  std::array<char, 4096> buffer{};
  for (;;) {
    const ssize_t read_bytes = ::read(fd, buffer.data(), buffer.size());
    REQUIRE((read_bytes >= 0));
    if (read_bytes == 0) {
      break;
    }
    bytes.append(buffer.data(), static_cast<size_t>(read_bytes));
  }
  ::close(fd);
  return bytes;
}

}

TEST_CASE("descriptor writes reach the file in order", "[pgwire_descriptor_write]") {
  const std::string path = "/tmp/hyleon_descriptor_write_order";
  RemoveFile(path);
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  REQUIRE((fd >= 0));
  REQUIRE((WriteAllToDescriptor(fd, "hello ")));
  REQUIRE((WriteAllToDescriptor(fd, "world")));
  ::close(fd);
  REQUIRE((ReadWholeFile(path) == "hello world"));
  RemoveFile(path);
}

TEST_CASE("an empty write succeeds", "[pgwire_descriptor_write]") {
  const int fd = ::open("/dev/null", O_WRONLY);
  REQUIRE((fd >= 0));
  REQUIRE((WriteAllToDescriptor(fd, "")));
  ::close(fd);
}

TEST_CASE("a write to a read-only descriptor reports failure", "[pgwire_descriptor_write]") {
  const std::string path = "/tmp/hyleon_descriptor_write_read_only";
  RemoveFile(path);
  const int created = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  REQUIRE((created >= 0));
  ::close(created);
  const int fd = ::open(path.c_str(), O_RDONLY);
  REQUIRE((fd >= 0));
  REQUIRE_FALSE((WriteAllToDescriptor(fd, "no room")));
  ::close(fd);
  RemoveFile(path);
}

TEST_CASE("writing past a pipe buffer still delivers every byte", "[pgwire_descriptor_write]") {
  std::array<int, 2> ends = {-1, -1};
  REQUIRE((::pipe(ends.data()) == 0));
  const std::string payload(static_cast<size_t>(1024) * 1024, 'x');
  bool wrote_all = false;
  std::thread writer([&] {
    wrote_all = WriteAllToDescriptor(ends[1], payload);
    ::close(ends[1]);
  });
  std::string received;
  std::array<char, 4096> buffer{};
  for (;;) {
    const ssize_t read_bytes = ::read(ends[0], buffer.data(), buffer.size());
    if (read_bytes <= 0) {
      break;
    }
    received.append(buffer.data(), static_cast<size_t>(read_bytes));
  }
  writer.join();
  ::close(ends[0]);
  REQUIRE(wrote_all);
  REQUIRE((received == payload));
}
