#pragma once

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <sys/socket.h>
#include <unistd.h>

#include "catch.hpp"
#include "duckdb.hpp"
#include "hyleon/pgwire/server.hpp"

using namespace ::hyleon::pgwire;

namespace hyleon::testing {

inline std::string ErrorField(std::string_view payload, char wanted) {
  size_t position = 0;
  while (position < payload.size()) {
    const char code = payload[position++];
    if (code == '\0') {
      break;
    }
    const auto end = payload.find('\0', position);
    if (end == std::string_view::npos) {
      break;
    }
    if (code == wanted) {
      return std::string(payload.substr(position, end - position));
    }
    position = end + 1;
  }
  return {};
}

inline int32_t DecodeInt32(const char* bytes) {
  return static_cast<int32_t>(ReadBigEndianUInt32(std::string_view(bytes, 4), 0));
}

class FrameReader {
public:
  explicit FrameReader(int fd) : fd_(fd) {}

  [[nodiscard]] bool Eof() const {
    std::array<char, 64> chunk{};
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
      const ssize_t result = ::recv(fd_, chunk.data(), chunk.size(), 0);
      if (result == 0) {
        return true;
      }
      if (result < 0 && errno != EINTR) {
        return false;
      }
    }
    return false;
  }

  [[nodiscard]] bool UntilReady() {
    char type = '\0';
    std::string payload;
    while (Next(type, payload)) {
      if (type == 'Z') {
        return true;
      }
      if (type == 'E') {
        return false;
      }
    }
    return false;
  }

  [[nodiscard]] std::string ErrorSqlState() {
    char type = '\0';
    std::string payload;
    while (Next(type, payload)) {
      if (type == 'E') {
        return ErrorField(payload, 'C');
      }
      if (type == 'Z') {
        return {};
      }
    }
    return {};
  }

  [[nodiscard]] std::string FirstColumnText() {
    char type = '\0';
    std::string payload;
    while (Next(type, payload)) {
      if (type == 'E' || type == 'Z') {
        return {};
      }
      if (type != 'D') {
        continue;
      }
      if (payload.size() < 6) {
        return {};
      }
      const int32_t length = DecodeInt32(payload.substr(2, 4).data());
      if (length < 0 || payload.size() < static_cast<std::size_t>(length) + 6) {
        return {};
      }
      return payload.substr(6, static_cast<std::size_t>(length));
    }
    return {};
  }

private:
  bool Next(char& type, std::string& payload) {
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    for (;;) {
      if (buffered_.size() >= 5) {
        const int32_t length = DecodeInt32(buffered_.substr(1, 4).data());
        if (length >= 4 && buffered_.size() >= static_cast<std::size_t>(length) + 1) {
          type = buffered_[0];
          payload = buffered_.substr(5, static_cast<std::size_t>(length) - 4);
          buffered_.erase(0, static_cast<std::size_t>(length) + 1);
          return true;
        }
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::array<char, 512> chunk{};
      const ssize_t result = ::recv(fd_, chunk.data(), chunk.size(), 0);
      if (result <= 0) {
        if (result < 0 && errno == EINTR) {
          continue;
        }
        return false;
      }
      buffered_.append(chunk.data(), static_cast<std::size_t>(result));
    }
  }

  static constexpr std::chrono::seconds kTimeout{30};

  int fd_;
  std::string buffered_;
};

inline std::string SqlStateBeforeDisconnect(int fd) {
  FrameReader reader(fd);
  std::string sqlstate = reader.ErrorSqlState();
  if (sqlstate.empty() || !reader.Eof()) {
    return {};
  }
  return sqlstate;
}

struct RunningServerOptions {
  int max_connections = 128;
  int shutdown_timeout_ms = 5000;
  bool attach_memory_catalog = false;
  size_t max_message_size = 0;
  int connect_timeout_ms = 10000;
  int idle_timeout_ms = 0;
};

inline void AttachMemoryCatalog(const duckdb::shared_ptr<duckdb::DuckDB>& database) {
  duckdb::Connection connection(*database);
  REQUIRE((connection.Query("ATTACH ':memory:' AS hyleon") != nullptr));
}

inline duckdb::shared_ptr<duckdb::DuckDB> MemoryDatabase() {
  auto database = duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr);
  AttachMemoryCatalog(database);
  return database;
}

class RunningServer {
public:
  explicit RunningServer(RunningServerOptions options = {})
      : RunningServer(duckdb::shared_ptr<duckdb::DuckDB>(), options) {}

  explicit RunningServer(duckdb::shared_ptr<duckdb::DuckDB> database,
                         RunningServerOptions options = {}) {
    if (database == nullptr) {
      database = duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr);
      if (options.attach_memory_catalog) {
        AttachMemoryCatalog(database);
      }
    }
    database_ = std::move(database);
    ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.auth = AuthMethod::Trust;
    config.role_lookup = [](std::string_view user) -> std::optional<LoginRole> {
      if (user != "hyleon") {
        return std::nullopt;
      }
      return LoginRole{0, "hyleon", true, {}};
    };
    config.max_connections = options.max_connections;
    config.shutdown_timeout_ms = options.shutdown_timeout_ms;
    config.connect_timeout_ms = options.connect_timeout_ms;
    config.idle_timeout_ms = options.idle_timeout_ms;
    if (options.max_message_size != 0) {
      config.max_message_size = options.max_message_size;
    }
    server_ = std::make_unique<PgWireServer>(database_, config);
    std::string error;
    REQUIRE((server_->Start(error)));
    port = server_->BoundPort();
    serving_ = std::thread([this]() { server_->Serve(); });
  }

  RunningServer(const RunningServer&) = delete;
  RunningServer& operator=(const RunningServer&) = delete;
  RunningServer(RunningServer&&) = delete;
  RunningServer& operator=(RunningServer&&) = delete;

  ~RunningServer() {
    Stop();
    Join();
  }

  [[nodiscard]] PgWireServer* operator->() const {
    return server_.get();
  }

  [[nodiscard]] PgWireServer& operator*() const {
    return *server_;
  }

  bool Stop() {
    return server_ != nullptr && server_->Stop();
  }

  void Join() {
    if (serving_.joinable()) {
      serving_.join();
    }
  }

  void DestroyWithoutDraining() {
    server_.reset();
  }

  [[nodiscard]] const duckdb::shared_ptr<duckdb::DuckDB>& Database() const {
    return database_;
  }

  uint16_t port = 0;

private:
  duckdb::shared_ptr<duckdb::DuckDB> database_;
  std::unique_ptr<PgWireServer> server_;
  std::thread serving_;
};

inline void WaitForActiveConnections(const PgWireServer& server, int expected, int attempts = 500) {
  for (int attempt = 0; attempt < attempts && server.ActiveConnections() != expected; attempt++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE((server.ActiveConnections() == expected));
}

}
