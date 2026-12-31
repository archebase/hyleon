#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "duckdb.hpp"

#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/protocol.hpp"

namespace hyleon::pgwire {

class Session;

inline constexpr size_t kMinimumMaxMessageSize = 1024;
inline constexpr size_t kMaximumMaxMessageSize = 0x3ffffffe;

enum class AuthMethod : uint8_t { Trust, SCRAM };

struct LoginRole {
  int64_t id = 0;
  std::string name;
  bool superuser = false;
  std::string password_verifier;
};

using RoleLookup = std::function<std::optional<LoginRole>(std::string_view)>;

struct ServerConfig {
  std::string host = "127.0.0.1";
  uint16_t port = 5432;
  AuthMethod auth = AuthMethod::Trust;
  RoleLookup role_lookup;
  std::string catalog = "hyleon";
  std::string server_version = "16.0";
  std::string timezone = "UTC";
  std::vector<std::string> grammar_extensions;
  std::string max_streaming_buffer_size;
  int max_connections = 128;
  size_t max_message_size = kMaximumMaxMessageSize;
  int shutdown_timeout_ms = 5000;
  int connect_timeout_ms = 10000;
  int idle_timeout_ms = 0;
  int write_timeout_ms = 30000;
};

class PgWireServer {
public:
  PgWireServer(duckdb::shared_ptr<duckdb::DuckDB> database, ServerConfig config);
  ~PgWireServer();

  PgWireServer(const PgWireServer&) = delete;
  PgWireServer& operator=(const PgWireServer&) = delete;
  PgWireServer(PgWireServer&&) = delete;
  PgWireServer& operator=(PgWireServer&&) = delete;

  bool Start(std::string& error);
  void Serve();
  bool Stop();

  [[nodiscard]] uint16_t BoundPort() const {
    return bound_port_;
  }
  [[nodiscard]] int ActiveConnections() const;
  [[nodiscard]] int WakeFd() const {
    return wake_fds_[1];
  }

private:
  struct SharedState;

  enum class WaitOutcome : uint8_t { ConnectionPending, StopRequested, Failed };
  void WakeAcceptLoop();
  WaitOutcome WaitForConnection();
  bool RegisterConnection(int client_fd, uint64_t& connection_id);
  bool OpenWakePair(std::string& error);
  bool ListenOnConfiguredAddress(std::string& error);
  static uint16_t BoundPortOf(int listen_fd);
  static void PrepareClientSocket(int client_fd);

  std::shared_ptr<SharedState> state_;
  int listen_fd_ = -1;
  std::array<int, 2> wake_fds_ = {-1, -1};
  uint16_t bound_port_ = 0;
  uint64_t next_connection_id_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> stopping_{false};
};

}
