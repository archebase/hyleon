#include "hyleon/pgwire/server.hpp"

#if defined(__linux__)
#include <asm-generic/socket.h>
#include <sys/poll.h>
#else
#include <poll.h>
#endif
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <duckdb/common/shared_ptr_ipp.hpp>
#include <duckdb/main/database.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "../detail/server_internal.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/errno_text.hpp"
#include "hyleon/pgwire/server_diagnostics.hpp"
#include "hyleon/pgwire/session.hpp"

using namespace ::hyleon::common;

namespace hyleon::pgwire {
PgWireServer::PgWireServer(duckdb::shared_ptr<duckdb::DuckDB> database, ServerConfig config)
    : state_(std::make_shared<SharedState>(std::move(database), std::move(config))) {}

PgWireServer::~PgWireServer() {
  Stop();
  for (int& fd : wake_fds_) {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }
}

int PgWireServer::ActiveConnections() const {
  return state_->active_connections_.load();
}

void PgWireServer::SharedState::RegisterSession(const CancelKey& key,
                                                const std::shared_ptr<Session>& session) {
  std::lock_guard<std::mutex> const lock(cancel_mutex_);
  cancels_[key.process_id] = CancelEntry{key, session};
}

void PgWireServer::SharedState::UnregisterSession(int32_t process_id) {
  std::lock_guard<std::mutex> const lock(cancel_mutex_);
  cancels_.erase(process_id);
}

void PgWireServer::SharedState::UnregisterConnection(uint64_t connection_id) {
  bool removed = false;
  {
    std::lock_guard<std::mutex> const lock(connections_mutex_);
    removed = client_fds_.erase(connection_id) != 0;
    if (removed) {
      active_connections_--;
    }
  }
  if (removed) {
    connections_idle_.notify_all();
  }
}

bool PgWireServer::SharedState::Cancel(const CancelKey& key) {
  std::shared_ptr<Session> session;
  {
    std::lock_guard<std::mutex> const lock(cancel_mutex_);
    const auto entry = cancels_.find(key.process_id);
    if (entry == cancels_.end() || entry->second.key.secret != key.secret) {
      return false;
    }
    session = entry->second.session.lock();
  }
  if (session == nullptr) {
    return false;
  }
  session->Interrupt();
  return true;
}

int32_t PgWireServer::SharedState::NextProcessId() {
  return next_process_id_.fetch_add(1);
}

namespace {

int ListenOn(const addrinfo& address, int backlog, std::string& error) {
  const int listen_fd = ::socket(address.ai_family, address.ai_socktype, address.ai_protocol);
  if (listen_fd < 0) {
    error = std::string("could not create the socket: ") + ErrnoText();
    return -1;
  }
  int reuse = 1;
  if (::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
    LogServerDiagnostic("could not set SO_REUSEADDR: ", ErrnoText());
  }
  if (::bind(listen_fd, address.ai_addr, address.ai_addrlen) != 0) {
    error = std::string("could not bind: ") + ErrnoText();
    ::close(listen_fd);
    return -1;
  }
  if (::listen(listen_fd, backlog) != 0) {
    error = std::string("could not listen: ") + ErrnoText();
    ::close(listen_fd);
    return -1;
  }
  const int status_flags = ::fcntl(listen_fd, F_GETFL, 0);
  if (status_flags < 0 || ::fcntl(listen_fd, F_SETFL,
                                  static_cast<int>(static_cast<unsigned int>(status_flags) |
                                                   static_cast<unsigned int>(O_NONBLOCK))) != 0) {
    error = std::string("could not make it non-blocking: ") + ErrnoText();
    ::close(listen_fd);
    return -1;
  }
  return listen_fd;
}

}

bool PgWireServer::Start(std::string& error) {
  if (!OpenWakePair(error) || !ListenOnConfiguredAddress(error)) {
    return false;
  }
  bound_port_ = BoundPortOf(listen_fd_);
  running_ = true;
  return true;
}

bool PgWireServer::OpenWakePair(std::string& error) {
  std::array<int, 2> wake = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, wake.data()) != 0) {
    error = std::string("could not create the wake socket pair: ") + ErrnoText();
    return false;
  }
  wake_fds_ = wake;
  return true;
}

bool PgWireServer::ListenOnConfiguredAddress(std::string& error) {
  const bool is_ipv4_wildcard = state_->config_.host.empty() || state_->config_.host == "0.0.0.0";
  const bool is_ipv6_wildcard = state_->config_.host == "::";
  const bool is_wildcard = is_ipv4_wildcard || is_ipv6_wildcard;
  const std::string port = std::to_string(state_->config_.port);

  addrinfo hints{};
  if (is_ipv4_wildcard) {
    hints.ai_family = AF_INET;
  } else if (is_ipv6_wildcard) {
    hints.ai_family = AF_INET6;
  } else {
    hints.ai_family = AF_UNSPEC;
  }
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;

  addrinfo* resolved = nullptr;
  const int resolve_status = ::getaddrinfo(is_wildcard ? nullptr : state_->config_.host.c_str(),
                                           port.c_str(), &hints, &resolved);
  if (resolve_status != 0) {
    error = "invalid listen host: " + state_->config_.host + ": " + ::gai_strerror(resolve_status);
    return false;
  }

  std::string refuse_reason;
  for (addrinfo* candidate = resolved; candidate != nullptr; candidate = candidate->ai_next) {
    listen_fd_ = ListenOn(*candidate, 128, refuse_reason);
    if (listen_fd_ >= 0) {
      break;
    }
  }
  ::freeaddrinfo(resolved);

  if (listen_fd_ < 0) {
    error = "could not listen on " + state_->config_.host + ":" + port + ": " + refuse_reason;
    return false;
  }
  return true;
}

sockaddr* AsSockaddr(sockaddr_storage* storage) {
  return std::bit_cast<sockaddr*>(storage);
}

uint16_t PgWireServer::BoundPortOf(int listen_fd) {
  sockaddr_storage bound{};
  socklen_t bound_length = sizeof(bound);
  if (::getsockname(listen_fd, AsSockaddr(&bound), &bound_length) != 0) {
    return 0;
  }
  if (bound.ss_family == AF_INET) {
    return ntohs(std::bit_cast<const sockaddr_in*>(&bound)->sin_port);
  }
  if (bound.ss_family == AF_INET6) {
    return ntohs(std::bit_cast<const sockaddr_in6*>(&bound)->sin6_port);
  }
  return 0;
}

void PgWireServer::WakeAcceptLoop() {
  if (wake_fds_[1] < 0) {
    return;
  }
  const char byte = 1;
  const ssize_t written = ::write(wake_fds_[1], &byte, 1);
  (void)written;
}

PgWireServer::WaitOutcome PgWireServer::WaitForConnection() {
  const int listen_fd = listen_fd_;
  const int wake_fd = wake_fds_[0];
  constexpr size_t kListen = 0;
  constexpr size_t kWake = 1;
  std::array<pollfd, 2> waiting = {{{listen_fd, POLLIN, 0}, {wake_fd, POLLIN, 0}}};

  for (;;) {
    if (::poll(waiting.data(), waiting.size(), -1) < 0) {
      if (errno == EINTR) {
        continue;
      }
      LogServerDiagnostic("could not wait for a connection: ", ErrnoText());
      return WaitOutcome::Failed;
    }
    if ((static_cast<unsigned int>(waiting[kWake].revents) &
         (static_cast<unsigned int>(POLLIN) | static_cast<unsigned int>(POLLHUP) |
          static_cast<unsigned int>(POLLERR) | static_cast<unsigned int>(POLLNVAL))) != 0) {
      if ((static_cast<unsigned int>(waiting[kWake].revents) & static_cast<unsigned int>(POLLIN)) !=
          0) {
        std::array<char, 64> drained{};
        const ssize_t read_bytes = ::read(wake_fd, drained.data(), drained.size());
        (void)read_bytes;
      }
      return WaitOutcome::StopRequested;
    }
    if ((static_cast<unsigned int>(waiting[kListen].revents) &
         (static_cast<unsigned int>(POLLNVAL) | static_cast<unsigned int>(POLLERR))) != 0) {
      return WaitOutcome::StopRequested;
    }
    if ((static_cast<unsigned int>(waiting[kListen].revents) &
         (static_cast<unsigned int>(POLLIN) | static_cast<unsigned int>(POLLHUP))) != 0) {
      return WaitOutcome::ConnectionPending;
    }
  }
}

void PgWireServer::PrepareClientSocket(int client_fd) {
  const int status_flags = ::fcntl(client_fd, F_GETFL, 0);
  if (status_flags >= 0 &&
      (static_cast<unsigned int>(status_flags) & static_cast<unsigned int>(O_NONBLOCK)) != 0 &&
      ::fcntl(client_fd, F_SETFL,
              static_cast<int>(static_cast<unsigned int>(status_flags) &
                               ~static_cast<unsigned int>(O_NONBLOCK))) != 0) {
    LogServerDiagnostic("could not make a client socket blocking: ", ErrnoText());
  }
  int no_delay = 1;
  if (::setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay)) != 0) {
    LogServerDiagnostic("could not set TCP_NODELAY on a client socket: ", ErrnoText());
  }
#if defined(SO_NOSIGPIPE)
  int no_sigpipe = 1;
  if (::setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) != 0) {
    LogServerDiagnostic("could not set SO_NOSIGPIPE on a client socket: ", ErrnoText());
  }
#endif
}

bool PgWireServer::RegisterConnection(int client_fd, uint64_t& connection_id) {
  std::lock_guard<std::mutex> const lock(state_->connections_mutex_);
  if (!running_.load()) {
    return false;
  }
  connection_id = next_connection_id_++;
  state_->client_fds_.emplace(connection_id, client_fd);
  state_->active_connections_++;
  return true;
}

void PgWireServer::Serve() {
  while (running_) {
    const WaitOutcome outcome = WaitForConnection();
    if (outcome != WaitOutcome::ConnectionPending) {
      break;
    }
    const int client_fd = ::accept(listen_fd_, nullptr, nullptr);
    if (client_fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN || errno == EWOULDBLOCK ||
          !running_.load()) {
        continue;
      }
      const int accept_errno = errno;
      LogServerDiagnostic("could not accept a connection: ", ErrnoText(accept_errno));
      if (accept_errno == EMFILE || accept_errno == ENFILE) {
        std::this_thread::sleep_for(kAcceptResourceBackoff);
        continue;
      }
      break;
    }
    PrepareClientSocket(client_fd);
    const bool full = state_->active_connections_.load() >= state_->config_.max_connections;
    uint64_t connection_id = 0;
    if (!RegisterConnection(client_fd, connection_id)) {
      ::close(client_fd);
      break;
    }
    const std::shared_ptr<SharedState> state = state_;
    try {
      std::thread([state, connection_id, client_fd, full]() {
        state->RunClient({.connection_id = connection_id, .fd = client_fd, .refuse = full});
      }).detach();
    } catch (...) {
      const FailureReport report = DescribeCaughtException("could not start a connection thread");
      LogServerDiagnostic(report.message);
      state->UnregisterConnection(connection_id);
      ::close(client_fd);
    }
  }
}

bool PgWireServer::Stop() {
  if (stopping_.exchange(true)) {
    return state_->active_connections_.load() == 0;
  }
  running_.store(false);
  WakeAcceptLoop();
  if (listen_fd_ >= 0) {
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  state_->InterruptSessions();
  std::unique_lock<std::mutex> lock(state_->connections_mutex_);
  for (const auto& connection : state_->client_fds_) {
    ::shutdown(connection.second, SHUT_RDWR);
  }
  const auto timeout = std::chrono::milliseconds(state_->config_.shutdown_timeout_ms);
  const bool drained = state_->connections_idle_.wait_for(
      lock, timeout, [this]() { return state_->active_connections_.load() == 0; });
  if (!drained) {
    LogServerDiagnostic(state_->active_connections_.load(), " connection(s) did not end within ",
                        state_->config_.shutdown_timeout_ms,
                        "ms of the stop and are left to the process exit");
  }
  return drained;
}

void PgWireServer::SharedState::InterruptSessions() {
  std::vector<std::shared_ptr<Session>> sessions;
  {
    std::lock_guard<std::mutex> const lock(cancel_mutex_);
    sessions.reserve(cancels_.size());
    for (const auto& entry : cancels_) {
      if (std::shared_ptr<Session> session = entry.second.session.lock()) {
        sessions.push_back(std::move(session));
      }
    }
  }
  for (const auto& session : sessions) {
    session->Interrupt();
  }
}

}
