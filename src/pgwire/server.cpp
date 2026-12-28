#include "pgwire/server.hpp"

#include <asm-generic/socket.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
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
#include <new>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "pgwire/ascii_case.hpp"
#include "pgwire/binary.hpp"
#include "pgwire/buffer.hpp"
#include "pgwire/errno_text.hpp"
#include "pgwire/errors.hpp"
#include "pgwire/numeric_text.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/scram.hpp"
#include "pgwire/security_observability.hpp"
#include "pgwire/server_diagnostics.hpp"
#include "pgwire/session.hpp"
#include "pgwire/whitespace.hpp"
#include "session_internal.hpp"
#include "sql_tokens.hpp"

namespace hyleon::pgwire {

namespace {

constexpr size_t MAX_STARTUP_PACKET = 10000;
constexpr size_t MAX_STARTUP_NEGOTIATION_ROUNDS = 2;
constexpr size_t MAX_STARTUP_OPTION_NAME = 63;
constexpr size_t COPY_DATA_CHUNK_SIZE = static_cast<size_t>(64) * 1024;
constexpr std::string_view kScramSha256Mechanism = "SCRAM-SHA-256";
constexpr std::chrono::milliseconds kAcceptResourceBackoff(10);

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

int StartupReadTimeoutMs(const SocketTimeouts& timeouts) {
  return timeouts.idle_ms > 0 &&
                 (timeouts.connect_ms <= 0 || timeouts.idle_ms < timeouts.connect_ms)
             ? timeouts.idle_ms
             : timeouts.connect_ms;
}

SocketTimeouts& CurrentSocketTimeouts() {
  static thread_local SocketTimeouts timeouts;
  return timeouts;
}

bool WaitForSocket(int fd, int16_t events, int timeout_ms) {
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

bool WriteAll(int fd, const char* data, size_t size, int timeout_ms) {
  const std::span<const char> buffer(data, size);
  size_t written = 0;
  while (written < size) {
    if (!WaitForSocket(fd, POLLOUT, timeout_ms)) {
      return false;
    }
    const ssize_t result = ::send(fd, buffer.subspan(written).data(), size - written, MSG_NOSIGNAL);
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

bool ReadAll(int fd, char* data, size_t size, int timeout_ms) {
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

enum class PayloadOutcome : uint8_t { kRead, kClientGone, kTooLarge };

struct PayloadReader {
  int fd;
  int timeout_ms = 0;
  std::vector<char> block = std::vector<char>(COPY_DATA_CHUNK_SIZE);

  PayloadOutcome Read(size_t size, std::string& payload) {
    payload.clear();
    size_t received = 0;
    while (received < size) {
      const size_t want = std::min(size - received, COPY_DATA_CHUNK_SIZE);
      char* const data = block.data();
      if (!WaitForSocket(fd, POLLIN, timeout_ms)) {
        return PayloadOutcome::kClientGone;
      }
      const ssize_t result = ::recv(fd, data, want, 0);
      if (result < 0) {
        if (errno == EINTR) {
          continue;
        }
        return PayloadOutcome::kClientGone;
      }
      if (result == 0) {
        return PayloadOutcome::kClientGone;
      }
      const auto got = static_cast<size_t>(result);
      try {
        payload.append(data, got);
      } catch (const std::bad_alloc&) {
        return PayloadOutcome::kTooLarge;
      }
      received += got;
    }
    return PayloadOutcome::kRead;
  }
};

int32_t DecodeInt32(const char* bytes) {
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

bool IsStartupOptionName(std::string_view name) {
  if (name.empty() || name.size() > MAX_STARTUP_OPTION_NAME) {
    return false;
  }
  for (size_t index = 0; index < name.size(); index++) {
    const char c = name[index];
    if (c == '_' || IsAsciiLetter(c)) {
      continue;
    }
    if (index == 0 || !IsDecimalDigit(c)) {
      return false;
    }
  }
  return true;
}

std::vector<std::pair<std::string, std::string>> ParseStartupOptions(std::string_view options,
                                                                     std::string& error) {
  std::vector<std::string> tokens;
  std::string current;
  for (size_t index = 0; index < options.size();) {
    const char c = options[index];
    if (c == '\\') {
      if (index + 1 < options.size()) {
        current.push_back(options[index + 1]);
      }
      index += 2;
      continue;
    }
    if (c == '\'' || c == '"') {
      const ScannedQuote quote = ScanQuoted(options, index, false, true);
      if (!quote.terminated) {
        error = "unterminated quoted string in connection startup packet";
        return {};
      }
      const size_t content_end = quote.end - 1;
      for (size_t inner = index + 1; inner < content_end; inner++) {
        if (options[inner] == '\\' && inner + 1 < content_end) {
          inner++;
        }
        current.push_back(options[inner]);
      }
      index = quote.end;
      continue;
    }
    if (IsAsciiSpace(c)) {
      if (!current.empty()) {
        tokens.push_back(std::move(current));
        current.clear();
      }
      index++;
      continue;
    }
    current.push_back(c);
    index++;
  }
  if (!current.empty()) {
    tokens.push_back(std::move(current));
  }

  std::vector<std::pair<std::string, std::string>> settings;
  for (size_t index = 0; index < tokens.size(); index++) {
    std::string_view assignment;
    const std::string_view token = tokens[index];
    if (token == "-c") {
      if (index + 1 >= tokens.size()) {
        error = "the -c startup option requires a following assignment";
        return {};
      }
      assignment = tokens[++index];
    } else if (token.size() > 2 &&
               (token.compare(0, 2, "-c") == 0 || token.compare(0, 2, "--") == 0)) {
      assignment = token.substr(2);
    } else {
      continue;
    }
    const auto separator = assignment.find('=');
    if (separator == std::string_view::npos) {
      error = "the startup option assignment is missing '='";
      return {};
    }
    const std::string name(assignment.substr(0, separator));
    if (!IsStartupOptionName(name)) {
      error = "the startup option name is not a valid parameter name";
      return {};
    }
    settings.emplace_back(name, std::string(assignment.substr(separator + 1)));
  }
  return settings;
}

std::string RemoteAddress(int client_fd) {
  sockaddr_storage address{};
  socklen_t length = sizeof(address);
  auto* const storage = reinterpret_cast<sockaddr*>(&address);
  if (::getpeername(client_fd, storage, &length) != 0) {
    return {};
  }
  char host[NI_MAXHOST] = {};
  char service[NI_MAXSERV] = {};
  if (::getnameinfo(storage, length, host, sizeof(host), service, sizeof(service),
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
    return {};
  }
  std::string remote(host);
  if (service[0] != '\0') {
    if (address.ss_family == AF_INET6) {
      remote = "[" + remote + "]:";
    } else {
      remote += ":";
    }
    remote += service;
  }
  return remote;
}

}

struct Server::SharedState {
  enum class StartupOutcome : uint8_t { kStarted, kCancel, kFailed };
  enum class AuthFailure : uint8_t { kRole, kCredentials, kProtocol };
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
  bool AuthenticateScram(int client_fd, const LoginRole& role, std::string& error,
                         AuthFailure& failure) const;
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

Server::Server(duckdb::shared_ptr<duckdb::DuckDB> database, ServerConfig config)
    : state_(std::make_shared<SharedState>(std::move(database), std::move(config))) {}

Server::~Server() {
  Stop();
  for (int& fd : wake_fds_) {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }
}

int Server::ActiveConnections() const {
  return state_->active_connections_.load();
}

void Server::SharedState::RegisterSession(const CancelKey& key,
                                          const std::shared_ptr<Session>& session) {
  std::lock_guard<std::mutex> const lock(cancel_mutex_);
  cancels_[key.process_id] = CancelEntry{key, session};
}

void Server::SharedState::UnregisterSession(int32_t process_id) {
  std::lock_guard<std::mutex> const lock(cancel_mutex_);
  cancels_.erase(process_id);
}

void Server::SharedState::UnregisterConnection(uint64_t connection_id) {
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

bool Server::SharedState::Cancel(const CancelKey& key) {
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

int32_t Server::SharedState::NextProcessId() {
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

bool Server::Start(std::string& error) {
  if (!OpenWakePair(error) || !ListenOnConfiguredAddress(error)) {
    return false;
  }
  bound_port_ = BoundPortOf(listen_fd_);
  running_ = true;
  return true;
}

bool Server::OpenWakePair(std::string& error) {
  std::array<int, 2> wake = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, wake.data()) != 0) {
    error = std::string("could not create the wake socket pair: ") + ErrnoText();
    return false;
  }
  wake_fds_ = wake;
  return true;
}

bool Server::ListenOnConfiguredAddress(std::string& error) {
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

uint16_t Server::BoundPortOf(int listen_fd) {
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

void Server::WakeAcceptLoop() {
  if (wake_fds_[1] < 0) {
    return;
  }
  const char byte = 1;
  const ssize_t written = ::write(wake_fds_[1], &byte, 1);
  (void)written;
}

Server::WaitOutcome Server::WaitForConnection() {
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
      return WaitOutcome::kFailed;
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
      return WaitOutcome::kStopRequested;
    }
    if ((static_cast<unsigned int>(waiting[kListen].revents) &
         (static_cast<unsigned int>(POLLNVAL) | static_cast<unsigned int>(POLLERR))) != 0) {
      return WaitOutcome::kStopRequested;
    }
    if ((static_cast<unsigned int>(waiting[kListen].revents) &
         (static_cast<unsigned int>(POLLIN) | static_cast<unsigned int>(POLLHUP))) != 0) {
      return WaitOutcome::kConnectionPending;
    }
  }
}

void Server::PrepareClientSocket(int client_fd) {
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
}

bool Server::RegisterConnection(int client_fd, uint64_t& connection_id) {
  std::lock_guard<std::mutex> const lock(state_->connections_mutex_);
  if (!running_.load()) {
    return false;
  }
  connection_id = next_connection_id_++;
  state_->client_fds_.emplace(connection_id, client_fd);
  state_->active_connections_++;
  return true;
}

void Server::Serve() {
  while (running_) {
    const WaitOutcome outcome = WaitForConnection();
    if (outcome != WaitOutcome::kConnectionPending) {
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

void Server::SharedState::RunClient(const ClientConnection& connection) {
  auto& timeouts = CurrentSocketTimeouts();
  timeouts.connect_ms = config_.connect_timeout_ms;
  timeouts.idle_ms = config_.idle_timeout_ms;
  timeouts.write_ms = config_.write_timeout_ms;
  SocketHandle const socket(connection.fd);
  try {
    if (connection.refuse) {
      RefuseClient(connection.fd);
    } else {
      HandleClient(connection.fd);
    }
  } catch (const std::bad_alloc& error) {
    LogServerDiagnostic("the connection ran out of memory: ", error.what());
    if (!connection.refuse) {
      WriteFatal(connection.fd, sqlstate::OUT_OF_MEMORY, error.what());
    }
  } catch (...) {
    const FailureReport report = DescribeCaughtException("the connection ended on an error");
    LogServerDiagnostic("the connection ended on an error no handler caught: ", report.message);
    if (!connection.refuse) {
      WriteFatal(connection.fd, report.sqlstate, report.message);
    }
  }
  UnregisterConnection(connection.connection_id);
}
void Server::SharedState::RefuseClient(int client_fd) {
  StartupMessage startup;
  CancelKey cancel;
  std::string error;
  if (ReadStartup(client_fd, startup, cancel, error) == StartupOutcome::kStarted) {
    WriteFatal(client_fd, sqlstate::TOO_MANY_CONNECTIONS, "sorry, too many clients already");
  }
}

bool Server::Stop() {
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

void Server::SharedState::InterruptSessions() {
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

Server::SharedState::StartupOutcome Server::SharedState::ReadStartup(int client_fd,
                                                                     StartupMessage& startup,
                                                                     CancelKey& cancel,
                                                                     std::string& error) {
  size_t negotiation_rounds = 0;
  bool ssl_requested = false;
  bool gss_requested = false;
  for (;;) {
    std::array<char, 4> header{};
    if (!ReadAll(client_fd, header.data(), header.size(),
                 StartupReadTimeoutMs(CurrentSocketTimeouts()))) {
      error = "client closed the connection during startup";
      return StartupOutcome::kFailed;
    }
    const int32_t length = DecodeInt32(header.data());
    if (length < 8 || static_cast<size_t>(length) > MAX_STARTUP_PACKET) {
      error = "invalid startup packet length";
      return StartupOutcome::kFailed;
    }
    std::string payload(static_cast<size_t>(length) - 4, '\0');
    if (!ReadAll(client_fd, payload.data(), payload.size(),
                 StartupReadTimeoutMs(CurrentSocketTimeouts()))) {
      error = "client closed the connection during startup";
      return StartupOutcome::kFailed;
    }

    const int32_t code = DecodeInt32(payload.data());
    if (code == SSL_REQUEST_CODE) {
      if (ssl_requested) {
        error = "repeated SSL negotiation request during startup";
        return StartupOutcome::kFailed;
      }
      if (negotiation_rounds >= MAX_STARTUP_NEGOTIATION_ROUNDS) {
        error = "too many startup negotiation rounds";
        return StartupOutcome::kFailed;
      }
      ssl_requested = true;
      ++negotiation_rounds;
      if (!WriteAll(client_fd, "N", 1, CurrentSocketTimeouts().write_ms)) {
        error = "client closed the connection during startup";
        return StartupOutcome::kFailed;
      }
      continue;
    }
    if (code == CANCEL_REQUEST_CODE) {
      if (payload.size() < 12) {
        error = "invalid cancel request";
        return StartupOutcome::kFailed;
      }
      cancel.process_id = DecodeInt32(std::string_view(payload).substr(4).data());
      cancel.secret = DecodeInt32(std::string_view(payload).substr(8).data());
      return StartupOutcome::kCancel;
    }
    if (code == GSSENC_REQUEST_CODE) {
      if (gss_requested) {
        error = "repeated GSS negotiation request during startup";
        return StartupOutcome::kFailed;
      }
      if (negotiation_rounds >= MAX_STARTUP_NEGOTIATION_ROUNDS) {
        error = "too many startup negotiation rounds";
        return StartupOutcome::kFailed;
      }
      gss_requested = true;
      ++negotiation_rounds;
      if (!WriteAll(client_fd, "N", 1, CurrentSocketTimeouts().write_ms)) {
        error = "client closed the connection during startup";
        return StartupOutcome::kFailed;
      }
      continue;
    }

    try {
      startup = ParseStartup(payload);
    } catch (const ProtocolError& protocol_error) {
      error = protocol_error.what();
      return StartupOutcome::kFailed;
    }
    if ((static_cast<unsigned int>(startup.protocol_version) >> 16U) != 3) {
      error = "unsupported protocol version";
      return StartupOutcome::kFailed;
    }
    return StartupOutcome::kStarted;
  }
}

bool Server::SharedState::ReadPasswordMessage(int client_fd, std::string& payload,
                                              std::string& error) {
  std::array<char, 5> header{};
  if (!ReadAll(client_fd, header.data(), header.size(),
               StartupReadTimeoutMs(CurrentSocketTimeouts()))) {
    error = "client closed the connection during authentication";
    return false;
  }
  if (header[0] != 'p') {
    error = "expected a password message";
    return false;
  }
  const int32_t length = DecodeInt32(header.data() + 1);
  if (length < 4 || static_cast<size_t>(length) > MAX_STARTUP_PACKET) {
    error = "invalid password message";
    return false;
  }
  payload.assign(static_cast<size_t>(length) - 4, '\0');
  if (!ReadAll(client_fd, payload.data(), payload.size(),
               StartupReadTimeoutMs(CurrentSocketTimeouts()))) {
    error = "client closed the connection during authentication";
    return false;
  }
  return true;
}

bool Server::SharedState::Authenticate(int client_fd, const StartupMessage& startup,
                                       std::string& error, AuthFailure& failure,
                                       LoginRole& role) const {
  const std::string user = startup.Parameter("user");
  if (user.empty() || !config_.role_lookup) {
    failure = AuthFailure::kRole;
    error = "role \"" + user + "\" does not exist or cannot log in";
    return false;
  }
  const std::optional<LoginRole> resolved = config_.role_lookup(user);
  if (!resolved.has_value()) {
    failure = AuthFailure::kRole;
    error = "role \"" + user + "\" does not exist or cannot log in";
    return false;
  }
  role = *resolved;
  if (config_.auth == AuthMethod::Trust) {
    return true;
  }
  if (config_.auth != AuthMethod::SCRAM) {
    failure = AuthFailure::kProtocol;
    error = "unsupported authentication method";
    return false;
  }
  return AuthenticateScram(client_fd, role, error, failure);
}

bool Server::SharedState::AuthenticateScram(int client_fd, const LoginRole& role,
                                            std::string& error, AuthFailure& failure) const {
  ScramVerifier verifier;
  if (role.password_verifier.empty() || !ParseScramVerifier(role.password_verifier, verifier)) {
    failure = AuthFailure::kCredentials;
    error = "password authentication failed for user \"" + role.name + "\"";
    return false;
  }
  Buffer out;
  AppendAuthenticationSASL(out, {kScramSha256Mechanism});
  if (!WriteAll(client_fd, out.Data().data(), out.Size(), CurrentSocketTimeouts().write_ms)) {
    error = "client closed the connection during authentication";
    return false;
  }

  std::string payload;
  if (!ReadPasswordMessage(client_fd, payload, error)) {
    return false;
  }
  const size_t separator = payload.find('\0');
  if (separator == std::string::npos || separator + 5 > payload.size()) {
    failure = AuthFailure::kProtocol;
    error = "invalid SASL initial response";
    return false;
  }
  if (std::string_view(payload.data(), separator) != kScramSha256Mechanism) {
    failure = AuthFailure::kProtocol;
    error = "client selected an invalid SASL authentication mechanism";
    return false;
  }
  const int32_t response_length =
      DecodeInt32(std::string_view(payload).substr(separator + 1).data());
  if (response_length < 0 ||
      separator + 5 + static_cast<size_t>(response_length) > payload.size()) {
    failure = AuthFailure::kProtocol;
    error = "invalid SASL initial response";
    return false;
  }
  const std::string_view client_first =
      std::string_view(payload).substr(separator + 5, static_cast<size_t>(response_length));

  ScramServer scram(role.name, verifier);
  std::string scram_error;
  const std::string server_first = scram.HandleClientFirst(client_first, scram_error);
  if (server_first.empty()) {
    failure = AuthFailure::kProtocol;
    error = scram_error;
    return false;
  }
  out.Clear();
  AppendAuthenticationSASLContinue(out, server_first);
  if (!WriteAll(client_fd, out.Data().data(), out.Size(), CurrentSocketTimeouts().write_ms)) {
    error = "client closed the connection during authentication";
    return false;
  }

  if (!ReadPasswordMessage(client_fd, payload, error)) {
    return false;
  }
  std::string server_final;
  bool credentials = false;
  if (!scram.HandleClientFinal(payload, server_final, error, credentials)) {
    failure = credentials ? AuthFailure::kCredentials : AuthFailure::kProtocol;
    return false;
  }
  out.Clear();
  AppendAuthenticationSASLFinal(out, server_final);
  if (!WriteAll(client_fd, out.Data().data(), out.Size(), CurrentSocketTimeouts().write_ms)) {
    error = "client closed the connection during authentication";
    return false;
  }
  return true;
}

void Server::SharedState::WriteFatal(int client_fd, std::string_view sqlstate,
                                     std::string_view message) {
  Buffer out;
  AppendErrorResponse(out, {SEVERITY_FATAL, sqlstate, message});
  WriteAll(client_fd, out.Data().data(), out.Size(), CurrentSocketTimeouts().write_ms);
}

namespace {

void ServeMessages(int client_fd, Session& session, SocketSink& sink, size_t max_message_size);

struct ConnectionRoleRegistration {
  explicit ConnectionRoleRegistration(std::string role_name) : role(std::move(role_name)) {
    RecordConnectionOpen(role);
  }
  ~ConnectionRoleRegistration() {
    RecordConnectionClose(role);
  }
  ConnectionRoleRegistration(const ConnectionRoleRegistration&) = delete;
  ConnectionRoleRegistration& operator=(const ConnectionRoleRegistration&) = delete;
  ConnectionRoleRegistration(ConnectionRoleRegistration&&) = delete;
  ConnectionRoleRegistration& operator=(ConnectionRoleRegistration&&) = delete;

  std::string role;
};

}

void Server::SharedState::HandleClient(int client_fd) {
  auto& timeouts = CurrentSocketTimeouts();
  SocketSink sink(client_fd, timeouts.write_ms);

  std::string error;
  StartupMessage startup;
  CancelKey cancel;
  const StartupOutcome outcome = ReadStartup(client_fd, startup, cancel, error);
  if (outcome == StartupOutcome::kFailed) {
    WriteFatal(client_fd, sqlstate::PROTOCOL_VIOLATION, error);
    return;
  }
  if (outcome == StartupOutcome::kCancel) {
    Cancel(cancel);
    return;
  }

  AuthFailure auth_failure = AuthFailure::kProtocol;
  LoginRole role;
  const std::string method = config_.auth == AuthMethod::Trust ? "trust" : "scram-sha-256";
  const std::string remote = RemoteAddress(client_fd);
  if (!Authenticate(client_fd, startup, error, auth_failure, role)) {
    std::string_view auth_state = sqlstate::PROTOCOL_VIOLATION;
    if (auth_failure == AuthFailure::kRole) {
      auth_state = sqlstate::INVALID_AUTHORIZATION;
    } else if (auth_failure == AuthFailure::kCredentials) {
      auth_state = sqlstate::INVALID_PASSWORD;
    }
    LogAuthEvent(false, startup.Parameter("user"), method, remote, auth_state);
    RecordAuthFailure();
    WriteFatal(client_fd, auth_state, error);
    return;
  }
  LogAuthEvent(true, role.name, method, remote, "00000");
  RecordAuthSuccess();
  const ConnectionRoleRegistration connection_role(role.name);

  SessionOptions options;
  options.catalog = config_.catalog;
  options.requested_catalog = startup.Parameter("database");
  options.user = role.name;
  options.role_id = role.id;
  options.superuser = role.superuser;
  options.server_version = config_.server_version;
  options.timezone = config_.timezone;
  options.grammar_extensions = config_.grammar_extensions;
  options.max_streaming_buffer_size = config_.max_streaming_buffer_size;
  std::string startup_option_error;
  options.startup_options = ParseStartupOptions(startup.Parameter("options"), startup_option_error);
  if (!startup_option_error.empty()) {
    WriteFatal(client_fd, sqlstate::PROTOCOL_VIOLATION, startup_option_error);
    return;
  }

  auto session = std::make_shared<Session>(database_, options);
  Buffer out;
  AppendAuthenticationOk(out);
  sink.Send(out);
  out.Clear();

  if (!session->Start(startup.Parameter("application_name"), sink)) {
    return;
  }

  session->AppendStartupParameters(out);
  const CancelKey key{NextProcessId(), static_cast<int32_t>(std::random_device{}())};
  RegisterSession(key, session);
  struct Registration {
    SharedState* state{};
    CancelKey key;
    Registration(SharedState* state_p, CancelKey key_p) : state(state_p), key(key_p) {}
    ~Registration() {
      state->UnregisterSession(key.process_id);
    }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
    Registration(Registration&&) = delete;
    Registration& operator=(Registration&&) = delete;
  } const registration{this, key};
  AppendBackendKeyData(out, key.process_id, key.secret);
  AppendReadyForQuery(out, session->StatusByte());
  sink.Send(out);

  ServeMessages(client_fd, *session, sink, config_.max_message_size);
}

namespace {

void SendAfterInboundFailure(SocketSink& sink, Buffer& out) {
  try {
    sink.Send(out);
  } catch (const ConnectionLost& lost) {
    LogServerDiagnostic("the fatal reply could not be sent: ", lost.what());
  }
}

void ReportInboundFailure(int client_fd, SocketSink& sink, Buffer& out, std::string_view message) {
  out.Clear();
  AppendErrorResponse(out, {SEVERITY_FATAL, sqlstate::PROTOCOL_VIOLATION, message});
  SendAfterInboundFailure(sink, out);
  ::shutdown(client_fd, SHUT_RD);
}

bool ServeCopyData(int client_fd, Session& session, SocketSink& sink, size_t length,
                   std::vector<char>& copy_chunk, Buffer& out) {
  size_t remaining = length;
  const size_t wanted = std::min(remaining, COPY_DATA_CHUNK_SIZE);
  if (copy_chunk.size() < wanted) {
    copy_chunk.resize(wanted);
  }
  bool discard = session.CopyInFailed();
  while (remaining > 0) {
    const size_t take = std::min(remaining, copy_chunk.size());
    if (!ReadAll(client_fd, copy_chunk.data(), take, CurrentSocketTimeouts().idle_ms)) {
      ReportInboundFailure(client_fd, sink, out,
                           "the client closed COPY data before its declared length");
      return false;
    }
    if (!discard && !session.AppendCopyData(std::string_view(copy_chunk.data(), take))) {
      discard = true;
      session.ReportCopyInFailure(sink);
    }
    remaining -= take;
  }
  return true;
}

bool HandleCopyInMessage(char type, std::string& payload, Session& session, SocketSink& sink,
                         Buffer& out) {
  switch (type) {
    case 'c':
      session.FinishCopyIn(sink);
      break;
    case 'f':
      if (!payload.empty() && payload.back() == '\0') {
        payload.pop_back();
      }
      session.FailCopyIn(payload, sink);
      break;
    case 'S':
      break;
    default:
      AppendErrorResponse(out, {SEVERITY_ERROR, sqlstate::PROTOCOL_VIOLATION,
                                "unexpected message during COPY from stdin"});
      sink.Send(out);
      return false;
  }
  return true;
}

bool HandleFrontendMessage(char type, const std::string& payload, Session& session,
                           SocketSink& sink, Buffer& out) {
  try {
    switch (type) {
      case 'Q': {
        const QueryMessage query = ParseQuery(payload);
        session.SimpleQuery(query.sql, sink);
        break;
      }
      case 'P':
        session.Parse(ParseParse(payload), sink);
        break;
      case 'B':
        session.Bind(ParseBind(payload), sink);
        break;
      case 'D':
        session.Describe(ParseDescribe(payload), sink);
        break;
      case 'E':
        session.Execute(ParseExecute(payload), sink);
        break;
      case 'C':
        session.CloseObject(ParseClose(payload), sink);
        break;
      case 'H':
        session.Flush(sink);
        break;
      default:
        AppendErrorResponse(
            out, {SEVERITY_ERROR, sqlstate::PROTOCOL_VIOLATION, "unsupported message type"});
        sink.Send(out);
        return false;
    }
  } catch (const ProtocolError& protocol_error) {
    AppendErrorResponse(out, {SEVERITY_ERROR, sqlstate::PROTOCOL_VIOLATION, protocol_error.what()});
    if (type == 'Q') {
      AppendReadyForQuery(out, session.StatusByte());
    } else {
      session.NoteProtocolError();
    }
    sink.Send(out);
  } catch (const SqlRewriteErrorSignal& signal) {
    const SqlRewriteRejection rejection = signal.rejection();
    AppendErrorResponse(out, {SEVERITY_FATAL, rejection.sqlstate(), rejection.what()});
    sink.Send(out);
    return false;
  } catch (const std::bad_alloc& error) {
    AppendErrorResponse(out, {SEVERITY_FATAL, sqlstate::OUT_OF_MEMORY, error.what()});
    sink.Send(out);
    return false;
  } catch (...) {
    const FailureReport report = DescribeCaughtException("statement failed");
    AppendErrorResponse(out, {SEVERITY_FATAL, report.sqlstate, report.message});
    sink.Send(out);
    return false;
  }
  return true;
}

void ServeMessages(int client_fd, Session& session, SocketSink& sink, size_t max_message_size) {
  Buffer out;
  std::vector<char> copy_chunk;
  std::string payload;
  PayloadReader reader{.fd = client_fd, .timeout_ms = CurrentSocketTimeouts().idle_ms};
  for (;;) {
    std::array<char, 5> header{};
    if (!ReadAll(client_fd, header.data(), header.size(), CurrentSocketTimeouts().idle_ms)) {
      return;
    }
    const char type = header[0];
    const int32_t length = DecodeInt32(header.data() + 1);
    if (length < 4 || static_cast<size_t>(length) - 4 > max_message_size) {
      LogServerDiagnostic("invalid message length ", length);
      out.Clear();
      AppendErrorResponse(out, {SEVERITY_FATAL, sqlstate::PROTOCOL_VIOLATION,
                                "invalid message length " + std::to_string(length)});
      SendAfterInboundFailure(sink, out);
      ::shutdown(client_fd, SHUT_RD);
      return;
    }
    const size_t size = static_cast<size_t>(length) - 4;
    if (type == 'd' && session.CopyInPending()) {
      if (!ServeCopyData(client_fd, session, sink, size, copy_chunk, out)) {
        return;
      }
      continue;
    }
    if (type == 'X') {
      payload.clear();
      if (size > 0 && reader.Read(size, payload) != PayloadOutcome::kRead) {
        ReportInboundFailure(client_fd, sink, out,
                             "the client closed a message before its declared length");
      }
      return;
    }

    switch (reader.Read(size, payload)) {
      case PayloadOutcome::kRead:
        break;
      case PayloadOutcome::kClientGone:
        ReportInboundFailure(client_fd, sink, out,
                             "the client closed a message before its declared length");
        return;
      case PayloadOutcome::kTooLarge:
        out.Clear();
        AppendErrorResponse(
            out, {SEVERITY_FATAL, sqlstate::OUT_OF_MEMORY, "the message could not be buffered"});
        sink.Send(out);
        ::shutdown(client_fd, SHUT_RD);
        return;
    }

    if (session.CopyInPending()) {
      if (!HandleCopyInMessage(type, payload, session, sink, out)) {
        return;
      }
      out.Clear();
      continue;
    }
    if (type == 'S') {
      session.Sync(sink);
      continue;
    }
    if (session.ExtendedFailed()) {
      continue;
    }
    if (!HandleFrontendMessage(type, payload, session, sink, out)) {
      return;
    }

    out.Clear();
  }
}

}

}
