#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "hyleon/common/text/errno_text.hpp"

using namespace ::hyleon::common;

namespace hyleon::testing {

struct MockHttpRequest {
  std::string path;
  std::string body;
};

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

inline void IgnoreSigpipe() {
#ifdef SIGPIPE
  if (std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    throw std::runtime_error("SIGPIPE cannot be ignored in the mock server");
  }
#endif
}

inline std::optional<MockHttpRequest> ReadRequest(int fd) {
  std::string request;
  std::array<char, 4096> buffer{};
  while (request.find("\r\n\r\n") == std::string::npos) {
    const auto count = recv(fd, buffer.data(), buffer.size(), 0);
    if (count <= 0) {
      return std::nullopt;
    }
    request.append(buffer.data(), static_cast<size_t>(count));
    if (request.size() > static_cast<size_t>(1024) * 1024) {
      return std::nullopt;
    }
  }
  const auto first_space = request.find(' ');
  const auto second_space =
      first_space == std::string::npos ? std::string::npos : request.find(' ', first_space + 1);
  if (first_space == std::string::npos || second_space == std::string::npos) {
    return std::nullopt;
  }
  MockHttpRequest parsed;
  parsed.path = request.substr(first_space + 1, second_space - first_space - 1);

  const auto header_end = request.find("\r\n\r\n");
  auto length_marker = request.find("Content-Length:");
  if (length_marker == std::string::npos || length_marker > header_end) {
    return std::nullopt;
  }
  length_marker += std::strlen("Content-Length:");
  while (length_marker < header_end && request[length_marker] == ' ') {
    length_marker++;
  }
  const auto content_length =
      static_cast<size_t>(std::stoul(request.substr(length_marker, header_end - length_marker)));
  parsed.body = request.substr(header_end + 4);
  while (parsed.body.size() < content_length) {
    const auto count = recv(fd, buffer.data(), buffer.size(), 0);
    if (count <= 0) {
      return std::nullopt;
    }
    parsed.body.append(buffer.data(), static_cast<size_t>(count));
  }
  parsed.body.resize(content_length);
  return parsed;
}

inline void WriteResponse(int fd, std::string_view response) {
  size_t written = 0;
  while (written < response.size()) {
    const auto count =
        send(fd, response.substr(written).data(), response.size() - written, kSendFlags);
    if (count <= 0) {
      return;
    }
    written += static_cast<size_t>(count);
  }
}

class HttpMockServer {
public:
  HttpMockServer(const HttpMockServer&) = delete;
  HttpMockServer& operator=(const HttpMockServer&) = delete;
  HttpMockServer(HttpMockServer&&) = delete;
  HttpMockServer& operator=(HttpMockServer&&) = delete;
  virtual ~HttpMockServer() = default;

  uint16_t Port() const {
    return port_;
  }

  void Stop();

protected:
  HttpMockServer() = default;

  void StartListening();
  bool Started() const {
    return thread_.joinable();
  }
  virtual void Serve(int fd) = 0;
  virtual void HandleConnection(int fd);
  void SpawnWorker(int fd);
  void RecordRequest(MockHttpRequest request);
  std::vector<MockHttpRequest> Records() const;

  mutable std::mutex mutex_;

private:
  void AcceptLoop();
  void JoinWorkers();

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stopping_{false};
  std::thread thread_;
  std::mutex workers_mutex_;
  std::vector<std::thread> workers_;
  std::vector<MockHttpRequest> records_;
};

inline void HttpMockServer::StartListening() {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    throw std::runtime_error(std::string("socket failed: ") + ::hyleon::common::ErrnoText());
  }
  int reuse = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(0);
  if (bind(fd, std::bit_cast<sockaddr*>(&address), sizeof(address)) < 0 || listen(fd, 16) < 0) {
    const auto error = std::string("bind or listen failed: ") + ::hyleon::common::ErrnoText();
    close(fd);
    throw std::runtime_error(error);
  }
  socklen_t address_length = sizeof(address);
  if (getsockname(fd, std::bit_cast<sockaddr*>(&address), &address_length) < 0) {
    const auto error = std::string("getsockname failed: ") + ::hyleon::common::ErrnoText();
    close(fd);
    throw std::runtime_error(error);
  }
  port_ = ntohs(address.sin_port);
  IgnoreSigpipe();
  listen_fd_ = fd;
  stopping_.store(false);
  thread_ = std::thread([this] { AcceptLoop(); });
}

inline void HttpMockServer::Stop() {
  stopping_.store(true);
  if (thread_.joinable()) {
    thread_.join();
  }
  JoinWorkers();
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
}

inline void HttpMockServer::AcceptLoop() {
  while (!stopping_.load()) {
    pollfd listener{listen_fd_, POLLIN, 0};
    const auto ready = poll(&listener, 1, 100);
    if (ready == 0) {
      continue;
    }
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    const int fd = accept(listen_fd_, nullptr, nullptr);
    if (fd < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    HandleConnection(fd);
  }
}

inline void HttpMockServer::HandleConnection(int fd) {
  Serve(fd);
  close(fd);
}

inline void HttpMockServer::SpawnWorker(int fd) {
  const std::scoped_lock guard(workers_mutex_);
  workers_.emplace_back([this, fd] {
    Serve(fd);
    close(fd);
  });
}

inline void HttpMockServer::JoinWorkers() {
  for (auto& worker : workers_) {
    if (worker.joinable()) {
      worker.join();
    }
  }
  workers_.clear();
}

inline void HttpMockServer::RecordRequest(MockHttpRequest request) {
  const std::scoped_lock guard(mutex_);
  records_.push_back(std::move(request));
}

inline std::vector<MockHttpRequest> HttpMockServer::Records() const {
  const std::scoped_lock guard(mutex_);
  return records_;
}

}
