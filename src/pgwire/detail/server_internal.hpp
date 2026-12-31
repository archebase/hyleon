#pragma once

#if defined(__linux__)
#include <asm-generic/socket.h>
#include <sys/poll.h>
#else
#include <poll.h>
#endif
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hyleon/pgwire/server.hpp"
#include "hyleon/pgwire/session.hpp"

namespace hyleon::pgwire {

inline constexpr size_t kMaxStartupPacket = 10000;
inline constexpr size_t kMaxStartupNegotiationRounds = 2;
inline constexpr size_t kMaxStartupOptionName = 63;
inline constexpr size_t kCopyDataChunkSize = static_cast<size_t>(64) * 1024;
inline constexpr std::string_view kScramSha256Mechanism = "SCRAM-SHA-256";
inline constexpr std::chrono::milliseconds kAcceptResourceBackoff(10);

#if defined(MSG_NOSIGNAL)
inline constexpr int kSendFlags = MSG_NOSIGNAL;
#else
inline constexpr int kSendFlags = 0;
#endif

class SocketHandle {
public:
  explicit SocketHandle(int fd) : fd_(fd) {}
  ~SocketHandle() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  SocketHandle(const SocketHandle&) = delete;
  SocketHandle& operator=(const SocketHandle&) = delete;
  SocketHandle(SocketHandle&&) = delete;
  SocketHandle& operator=(SocketHandle&&) = delete;

  [[nodiscard]] int Get() const {
    return fd_;
  }

private:
  int fd_;
};

struct SocketTimeouts {
  int connect_ms = 0;
  int idle_ms = 0;
  int write_ms = 0;
};

inline int StartupReadTimeoutMs(const SocketTimeouts& timeouts) {
  return timeouts.idle_ms > 0 &&
                 (timeouts.connect_ms <= 0 || timeouts.idle_ms < timeouts.connect_ms)
             ? timeouts.idle_ms
             : timeouts.connect_ms;
}

inline SocketTimeouts& CurrentSocketTimeouts() {
  static thread_local SocketTimeouts timeouts;
  return timeouts;
}

inline bool WaitForSocket(int fd, int16_t events, int timeout_ms) {
  if (timeout_ms <= 0) {
    return true;
  }
  struct pollfd waiting {
    fd, events, 0
  };
  for (;;) {
    const int ready = ::poll(&waiting, 1, timeout_ms);
    if (ready > 0) {
      return true;
    }
    if (ready == 0) {
      return false;
    }
    if (errno != EINTR) {
      return false;
    }
  }
}

inline bool WriteAll(int fd, const char* data, size_t size, int timeout_ms) {
  const std::span<const char> buffer(data, size);
  size_t written = 0;
  while (written < size) {
    if (!WaitForSocket(fd, POLLOUT, timeout_ms)) {
      return false;
    }
    const ssize_t result = ::send(fd, buffer.subspan(written).data(), size - written, kSendFlags);
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (result == 0) {
      return false;
    }
    written += static_cast<size_t>(result);
  }
  return true;
}

inline bool ReadAll(int fd, char* data, size_t size, int timeout_ms) {
  const std::span<char> buffer(data, size);
  size_t received = 0;
  while (received < size) {
    if (!WaitForSocket(fd, POLLIN, timeout_ms)) {
      return false;
    }
    const ssize_t result = ::recv(fd, buffer.subspan(received).data(), size - received, 0);
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (result == 0) {
      return false;
    }
    received += static_cast<size_t>(result);
  }
  return true;
}

enum class PayloadOutcome : uint8_t { Read, ClientGone, TooLarge };

struct PayloadReader {
  int fd;
  int timeout_ms = 0;
  std::vector<char> block = std::vector<char>(kCopyDataChunkSize);

  PayloadOutcome Read(size_t size, std::string& payload) {
    payload.clear();
    size_t received = 0;
    while (received < size) {
      const size_t want = std::min(size - received, kCopyDataChunkSize);
      char* const data = block.data();
      if (!WaitForSocket(fd, POLLIN, timeout_ms)) {
        return PayloadOutcome::ClientGone;
      }
      const ssize_t result = ::recv(fd, data, want, 0);
      if (result < 0) {
        if (errno == EINTR) {
          continue;
        }
        return PayloadOutcome::ClientGone;
      }
      if (result == 0) {
        return PayloadOutcome::ClientGone;
      }
      const auto got = static_cast<size_t>(result);
      try {
        payload.append(data, got);
      } catch (const std::bad_alloc&) {
        return PayloadOutcome::TooLarge;
      }
      received += got;
    }
    return PayloadOutcome::Read;
  }
};

inline int32_t DecodeInt32(const char* bytes) {
  return static_cast<int32_t>(ReadBigEndianUInt32(std::string_view(bytes, sizeof(int32_t)), 0));
}

class SocketSink : public MessageSink {
public:
  explicit SocketSink(int fd, int write_timeout_ms = 0)
      : fd_(fd), write_timeout_ms_(write_timeout_ms) {}

  void Send(Buffer& messages) override {
    if (messages.Size() == 0) {
      return;
    }
    if (!WriteAll(fd_, messages.Data().data(), messages.Size(), write_timeout_ms_)) {
      throw ConnectionLost("the client stopped accepting bytes");
    }
    messages.Clear();
  }

private:
  int fd_;
  int write_timeout_ms_ = 0;
};

struct PgWireServer::SharedState {
  enum class StartupOutcome : uint8_t { Started, Cancel, Failed };
  enum class AuthFailure : uint8_t { Role, Credentials, Protocol };
  struct CancelKey {
    int32_t process_id = 0;
    int32_t secret = 0;
  };
  struct CancelEntry {
    CancelKey key;
    std::weak_ptr<Session> session;
  };
  struct ClientConnection {
    uint64_t connection_id = 0;
    int fd = -1;
    bool refuse = false;
  };

  SharedState(duckdb::shared_ptr<duckdb::DuckDB> database, ServerConfig config)
      : database_(std::move(database)), config_(std::move(config)) {
    next_process_id_.store(static_cast<int32_t>(::getpid()));
  }

  void RunClient(const ClientConnection& connection);
  void HandleClient(int client_fd);
  static void RefuseClient(int client_fd);
  static StartupOutcome ReadStartup(int client_fd, StartupMessage& startup, CancelKey& cancel,
                                    std::string& error);
  bool Authenticate(int client_fd, const StartupMessage& startup, std::string& error,
                    AuthFailure& failure, LoginRole& role) const;
  static bool AuthenticateScram(int client_fd, const LoginRole& role, std::string& error,
                                AuthFailure& failure);
  static bool ReadPasswordMessage(int client_fd, std::string& payload, std::string& error);
  static void WriteFatal(int client_fd, std::string_view sqlstate, std::string_view message);
  void RegisterSession(const CancelKey& key, const std::shared_ptr<Session>& session);
  void UnregisterSession(int32_t process_id);
  void UnregisterConnection(uint64_t connection_id);
  void InterruptSessions();
  bool Cancel(const CancelKey& key);
  int32_t NextProcessId();

  duckdb::shared_ptr<duckdb::DuckDB> database_;
  ServerConfig config_;
  std::atomic<int> active_connections_{0};
  std::mutex connections_mutex_;
  std::map<uint64_t, int> client_fds_;
  std::condition_variable connections_idle_;
  std::mutex cancel_mutex_;
  std::map<int32_t, CancelEntry> cancels_;
  std::atomic<int32_t> next_process_id_{0};
};

}
