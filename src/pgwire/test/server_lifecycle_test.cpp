#include <arpa/inet.h>
#include <asm-generic/socket.h>
#include <bits/types.h>
#include <bits/types/struct_timeval.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "catch.hpp"

#include "duckdb.hpp"
#include "little_endian.hpp"
#include "pgwire/protocol.hpp"
#include "pgwire/scram.hpp"
#include "pgwire/security_observability.hpp"
#include "pgwire/server.hpp"
#include "pgwire_server_test_support.hpp"

namespace {

using hyleon::pgwire::testing::FrameReader;
using hyleon::pgwire::testing::MemoryDatabase;
using hyleon::pgwire::testing::RunningServer;
using hyleon::pgwire::testing::SqlStateBeforeDisconnect;
using hyleon::pgwire::testing::WaitForActiveConnections;

int Connect(uint16_t port) {
  const int client = ::socket(AF_INET, SOCK_STREAM, 0);
  if (client < 0) {
    return -1;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  if (::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1 ||
      ::connect(client, std::bit_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    ::close(client);
    return -1;
  }
  return client;
}

void AppendInt32(std::string& out, int32_t value) {
  duckdb::WriteBigEndianU32(out, static_cast<uint32_t>(value));
}

bool SendAll(int fd, const std::string& data) {
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t result =
        ::send(fd, std::string_view(data).substr(sent).data(), data.size() - sent, MSG_NOSIGNAL);
    if (result <= 0) {
      return false;
    }
    sent += static_cast<size_t>(result);
  }
  return true;
}

std::string StartupForUser(std::string_view user) {
  std::string payload;
  AppendInt32(payload, 3U << 16U);
  payload.append("user", 4);
  payload.push_back('\0');
  payload.append(user);
  payload.push_back('\0');
  payload.push_back('\0');
  std::string packet;
  AppendInt32(packet, static_cast<int32_t>(payload.size() + 4));
  packet += payload;
  return packet;
}

std::string StartupOnly() {
  return StartupForUser("hyleon");
}

std::string QueryMessage(std::string_view sql) {
  std::string packet;
  packet.push_back('Q');
  std::string query(sql);
  query.push_back('\0');
  AppendInt32(packet, static_cast<int32_t>(query.size() + 4));
  packet += query;
  return packet;
}

std::string StartupAndQuery(const std::string& sql) {
  std::string packet = StartupOnly();
  packet.push_back('Q');
  std::string query = sql;
  query.push_back('\0');
  AppendInt32(packet, static_cast<int32_t>(query.size() + 4));
  packet += query;
  return packet;
}

std::string StartupQueries(const std::string& sql) {
  std::string query = sql;
  query.push_back('\0');
  std::string message = "Q";
  AppendInt32(message, static_cast<int32_t>(query.size() + 4));
  message += query;
  return message;
}

std::string StartupWithOptions(const std::string& options) {
  std::string payload;
  AppendInt32(payload, 3U << 16U);
  payload.append("user", 4);
  payload.push_back('\0');
  payload.append("hyleon", 6);
  payload.push_back('\0');
  payload.append("options", 7);
  payload.push_back('\0');
  payload.append(options);
  payload.push_back('\0');
  payload.push_back('\0');
  std::string packet;
  AppendInt32(packet, static_cast<int32_t>(payload.size() + 4));
  packet += payload;
  return packet;
}

int CountOpenFileDescriptors() {
  int count = 0;
  std::error_code error;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", error)) {
    (void)entry;
    count++;
  }
  REQUIRE_FALSE(error);
  return count;
}

struct DescriptorLimit {
  DescriptorLimit() {
    REQUIRE((::getrlimit(RLIMIT_NOFILE, &original) == 0));
  }
  DescriptorLimit(const DescriptorLimit&) = delete;
  DescriptorLimit& operator=(const DescriptorLimit&) = delete;
  DescriptorLimit(DescriptorLimit&&) = delete;
  DescriptorLimit& operator=(DescriptorLimit&&) = delete;
  ~DescriptorLimit() {
    Restore();
  }

  void LowerTo(int soft_limit) {
    rlimit reduced = original;
    reduced.rlim_cur = static_cast<rlim_t>(soft_limit);
    saved = true;
    REQUIRE((::setrlimit(RLIMIT_NOFILE, &reduced) == 0));
  }

  void Restore() {
    if (saved) {
      ::setrlimit(RLIMIT_NOFILE, &original);
      saved = false;
    }
  }

  rlimit original{};
  bool saved{false};
};

struct FillerDescriptors {
  FillerDescriptors() = default;
  FillerDescriptors(const FillerDescriptors&) = delete;
  FillerDescriptors& operator=(const FillerDescriptors&) = delete;
  FillerDescriptors(FillerDescriptors&&) = delete;
  FillerDescriptors& operator=(FillerDescriptors&&) = delete;
  ~FillerDescriptors() {
    Clear();
  }

  void Clear() {
    for (const int fd : fds) {
      ::close(fd);
    }
    fds.clear();
  }

  std::vector<int> fds;
};

bool SendQuery(int fd, const std::string& sql) {
  std::string packet;
  packet.push_back('Q');
  std::string query = sql;
  query.push_back('\0');
  AppendInt32(packet, static_cast<int32_t>(query.size() + 4));
  packet += query;
  return SendAll(fd, packet);
}

int ConnectWithTimeout(uint16_t port) {
  const int client = Connect(port);
  if (client < 0) {
    return -1;
  }
  timeval timeout{};
  timeout.tv_sec = 30;
  if (::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
    ::close(client);
    return -1;
  }
  return client;
}

std::string StartupOptionValue(RunningServer& server, const std::string& options,
                               const char* query) {
  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupWithOptions(options)));
  REQUIRE(FrameReader(client).UntilReady());
  REQUIRE(SendQuery(client, query));
  const std::string text = FrameReader(client).FirstColumnText();
  ::close(client);
  return text;
}

void RequireStartupOptionRejected(RunningServer& server, const std::string& options) {
  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupWithOptions(options)));
  REQUIRE((FrameReader(client).ErrorSqlState() == "08P01"));
  REQUIRE(FrameReader(client).Eof());
  ::close(client);
}

bool ReadExactly(int fd, char* data, size_t size) {
  const std::span<char> buffer(data, size);
  size_t received = 0;
  while (received < size) {
    const ssize_t result = ::recv(fd, buffer.subspan(received).data(), size - received, 0);
    if (result < 0 && errno == EINTR) {
      continue;
    }
    if (result <= 0) {
      return false;
    }
    received += static_cast<size_t>(result);
  }
  return true;
}

struct BackendKey {
  int32_t process_id = 0;
  int32_t secret = 0;
};

BackendKey ReadBackendKey(int fd) {
  for (;;) {
    std::array<char, 5> header{};
    if (!ReadExactly(fd, header.data(), header.size())) {
      return {};
    }
    const int32_t length =
        hyleon::pgwire::testing::DecodeInt32(std::span<const char>(header).subspan(1).data());
    if (length < 4) {
      return {};
    }
    std::string payload(static_cast<size_t>(length) - 4, '\0');
    if (!payload.empty() && !ReadExactly(fd, payload.data(), payload.size())) {
      return {};
    }
    if (header[0] == 'K' && payload.size() >= 8) {
      return BackendKey{
          hyleon::pgwire::testing::DecodeInt32(payload.data()),
          hyleon::pgwire::testing::DecodeInt32(std::span<const char>(payload).subspan(4).data())};
    }
  }
}

void SendCancelRequest(uint16_t port, const BackendKey& key) {
  const int client = ConnectWithTimeout(port);
  REQUIRE((client >= 0));
  std::string packet;
  AppendInt32(packet, 16);
  AppendInt32(packet, hyleon::pgwire::CANCEL_REQUEST_CODE);
  AppendInt32(packet, key.process_id);
  AppendInt32(packet, key.secret);
  REQUIRE(SendAll(client, packet));
  ::shutdown(client, SHUT_WR);
  std::array<char, 16> drained{};
  while (::recv(client, drained.data(), drained.size(), 0) > 0) {
  }
  ::close(client);
}

bool HasPendingFrame(int fd) {
  char byte = '\0';
  const ssize_t result = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
  return result > 0;
}

std::string NegotiationRequest(int32_t code) {
  std::string packet;
  AppendInt32(packet, 8);
  AppendInt32(packet, code);
  return packet;
}

char ReadNegotiationReply(int fd) {
  char reply = '\0';
  if (::recv(fd, &reply, 1, 0) != 1) {
    return '\0';
  }
  return reply;
}

int OpenBlockedStatement(const std::string& fifo) {
  int writer = -1;
  for (int attempt = 0; attempt < 3000 && writer < 0; attempt++) {
    writer = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK);
    if (writer < 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  return writer;
}

void ReleaseBlockedStatement(int writer) {
  const std::string csv = "value\n1\n";
  REQUIRE((::write(writer, csv.data(), csv.size()) == static_cast<ssize_t>(csv.size())));
  ::close(writer);
}

void ResetScratchDirectory(const std::filesystem::path& path) {
  std::filesystem::remove_all(path);
  std::filesystem::create_directories(path);
}

struct ScratchDirectory {
  explicit ScratchDirectory(const char* name)
      : path(std::filesystem::temp_directory_path() / name) {
    ResetScratchDirectory(path);
  }
  ScratchDirectory(const ScratchDirectory&) = delete;
  ScratchDirectory& operator=(const ScratchDirectory&) = delete;
  ScratchDirectory(ScratchDirectory&&) = delete;
  ScratchDirectory& operator=(ScratchDirectory&&) = delete;
  ~ScratchDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }

  std::filesystem::path path;
};

struct BlockedStatement {
  explicit BlockedStatement(const std::string& fifo) : writer(OpenBlockedStatement(fifo)) {
    REQUIRE((writer >= 0));
  }
  BlockedStatement(const BlockedStatement&) = delete;
  BlockedStatement& operator=(const BlockedStatement&) = delete;
  BlockedStatement(BlockedStatement&&) = delete;
  BlockedStatement& operator=(BlockedStatement&&) = delete;
  ~BlockedStatement() {
    if (writer >= 0) {
      ReleaseBlockedStatement(writer);
    }
  }

  int Abandon() {
    const int released = writer;
    writer = -1;
    return released;
  }

  int writer;
};

std::string FifoPath(const std::filesystem::path& directory, const char* name) {
  const std::string fifo = (directory / name).string();
  REQUIRE((::mkfifo(fifo.c_str(), 0600) == 0));
  return fifo;
}

int ConnectWithBlockedStatement(RunningServer& server, const std::string& fifo,
                                bool query_ready = true) {
  const int client = Connect(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupAndQuery("SELECT count(*) FROM read_csv('" + fifo + "')")));
  if (query_ready) {
    REQUIRE(FrameReader(client).UntilReady());
  }
  return client;
}

void RunLifecycle() {
  std::cout << "  a running connection does not outlive the server" << '\n';
  RunningServer server;
  const int client = Connect(server.port);
  REQUIRE((client >= 0));
  WaitForActiveConnections(*server, 1);

  REQUIRE(server.Stop());
  REQUIRE((server->ActiveConnections() == 0));
  server.Join();
  ::close(client);
}

void RunStopDuringAccept() {
  std::cout << "  a connection accepted while stopping leaves no thread behind" << '\n';
  const auto database = duckdb::make_shared_ptr<duckdb::DuckDB>(nullptr);
  for (int attempt = 0; attempt < 50; attempt++) {
    RunningServer server(database);
    const int client = Connect(server.port);
    REQUIRE((client >= 0));

    REQUIRE(server.Stop());
    REQUIRE((server->ActiveConnections() == 0));
    ::close(client);
  }
}

constexpr int kBlockedShutdownTimeoutMs = 300;

void RequireStopTimesOutWithTheBlockedStatement(RunningServer& server) {
  const auto started = std::chrono::steady_clock::now();
  const bool drained = server.Stop();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  REQUIRE(!drained);
  REQUIRE((elapsed.count() >= kBlockedShutdownTimeoutMs));
  REQUIRE((elapsed.count() < kBlockedShutdownTimeoutMs + 3000));
  REQUIRE((server->ActiveConnections() == 1));
}

void RequireRepeatedStopReturnsPromptly(RunningServer& server) {
  const auto repeated = std::chrono::steady_clock::now();
  REQUIRE(!server.Stop());
  REQUIRE((std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 repeated)
               .count() < 100));
}

void RequireConnectionsDrained(RunningServer& server) {
  for (int attempt = 0; attempt < 1000 && server->ActiveConnections() != 0; attempt++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  REQUIRE((server->ActiveConnections() == 0));
}

void RunStopWithAStatementInTheEngine() {
  std::cout << "  a statement inside the engine does not hold the stop" << '\n';
  const ScratchDirectory scratch("hyleon-pgwire-blocked");
  const std::string fifo = FifoPath(scratch.path, "blocked.csv");

  RunningServer server(
      {.shutdown_timeout_ms = kBlockedShutdownTimeoutMs, .attach_memory_catalog = true});

  const int client = ConnectWithBlockedStatement(server, fifo);
  int writer = -1;
  {
    BlockedStatement blocked(fifo);
    REQUIRE((server->ActiveConnections() == 1));
    RequireStopTimesOutWithTheBlockedStatement(server);
    RequireRepeatedStopReturnsPromptly(server);
    writer = blocked.Abandon();
  }
  ReleaseBlockedStatement(writer);
  RequireConnectionsDrained(server);

  server.Join();
  ::close(client);
}

bool RunDestroyRound(const duckdb::shared_ptr<duckdb::DuckDB>& database, int attempt) {
  const ScratchDirectory scratch("hyleon-pgwire-destroyed");
  const std::string name = "blocked-" + std::to_string(attempt) + ".csv";
  const std::string fifo = FifoPath(scratch.path, name.c_str());

  RunningServer server(database, {.shutdown_timeout_ms = kBlockedShutdownTimeoutMs});
  const int client = ConnectWithBlockedStatement(server, fifo);
  const BlockedStatement blocked(fifo);
  REQUIRE((server->ActiveConnections() == 1));

  if (server.Stop()) {
    ::close(client);
    return false;
  }

  server.DestroyWithoutDraining();
  server.Join();
  ::close(client);
  return true;
}

void RunDestroyAfterAStopThatDidNotDrain() {
  std::cout << "  a statement inside the engine does not outlive the server" << '\n';
  const auto database = MemoryDatabase();

  int destroyed_rounds = 0;
  for (int attempt = 0; attempt < 20 && destroyed_rounds < 3; attempt++) {
    if (RunDestroyRound(database, attempt)) {
      destroyed_rounds++;
    }
  }

  REQUIRE((destroyed_rounds == 3));
  std::this_thread::sleep_for(std::chrono::milliseconds(500));

  RunningServer server;
  REQUIRE((server->BoundPort() != 0));
  REQUIRE(server.Stop());
}

void RequireStartupOptionsAccepted(RunningServer& server, const std::string& options) {
  const int legal = Connect(server.port);
  REQUIRE((legal >= 0));
  REQUIRE(SendAll(legal, StartupWithOptions(options)));
  REQUIRE(FrameReader(legal).UntilReady());
  ::close(legal);
}

void RequireNoStartupOptionInjection(RunningServer& server) {
  duckdb::Connection connection(*server.Database());
  auto result = connection.Query(
      "SELECT count(*) FROM duckdb_tables() "
      "WHERE table_name = 'startup_option_injected'");
  REQUIRE((result != nullptr));
  REQUIRE((!result->HasError()));
  REQUIRE((result->RowCount() > 0));
  REQUIRE((result->Collection().GetValue(0, 0).ToString() == "0"));
}

void RunStartupOptionNameIsRejected() {
  std::cout << "  a malformed startup option name is rejected before any statement runs" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = Connect(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupWithOptions("-cTimeZone/**/TO/**/'UTC';CREATE/**/TABLE/**/"
                                             "startup_option_injected(x/**/INTEGER);--=1")));
  REQUIRE((FrameReader(client).ErrorSqlState() == "08P01"));
  ::close(client);

  RequireStartupOptionsAccepted(server, "-c TimeZone=UTC --client_encoding=UTF8");
  RequireNoStartupOptionInjection(server);

  REQUIRE(server.Stop());
}

std::string StartupValue(uint16_t port, const std::string& options, const char* query) {
  const int client = ConnectWithTimeout(port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupWithOptions(options)));
  REQUIRE(FrameReader(client).UntilReady());
  REQUIRE(SendQuery(client, query));
  const std::string text = FrameReader(client).FirstColumnText();
  ::close(client);
  return text;
}

void ExpectStartupRejected(uint16_t port, const std::string& options) {
  const int client = ConnectWithTimeout(port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupWithOptions(options)));
  REQUIRE((FrameReader(client).ErrorSqlState() == "08P01"));
  REQUIRE(FrameReader(client).Eof());
  ::close(client);
}

void RunStartupOptionQuotesAreUnquoted() {
  std::cout << "  quoted startup option values arrive without their quotes" << '\n';
  RunningServer server({.attach_memory_catalog = true});
  {
    duckdb::Connection connection(*server.Database());
    REQUIRE((connection.Query("CREATE SCHEMA \"hyleon\".\"my schema\"") != nullptr));
  }

  REQUIRE((StartupValue(server.port, "-c TimeZone='UTC'", "SHOW TimeZone") == "UTC"));
  REQUIRE((StartupValue(server.port, "-c TimeZone=\"UTC\"", "SHOW TimeZone") == "UTC"));
  REQUIRE((StartupValue(server.port, "-c search_path=\"my schema\"", "SHOW search_path") ==
           "hyleon.my schema"));

  ExpectStartupRejected(server.port, "-c search_path=\"main");
  ExpectStartupRejected(server.port, "-c TimeZone='UTC");

  REQUIRE(server.Stop());
}

void RunStartupOptionEscapedSpace() {
  std::cout << "  a backslash keeps an escaped space inside one startup option value" << '\n';
  RunningServer server({.attach_memory_catalog = true});
  {
    duckdb::Connection connection(*server.Database());
    REQUIRE((connection.Query("CREATE SCHEMA \"hyleon\".\"a b\"") != nullptr));
  }
  const std::string unquoted =
      StartupOptionValue(server, R"(-c search_path=a\ b)", "SHOW search_path");
  const std::string quoted =
      StartupOptionValue(server, R"(-c search_path="a\ b")", "SHOW search_path");
  REQUIRE((unquoted == "hyleon.a b"));
  REQUIRE((quoted == "hyleon.a b"));
  REQUIRE(server.Stop());
}

void RunStartupOptionEscapedDoubleQuote() {
  std::cout << "  an escaped double quote stays inside a quoted startup option value" << '\n';
  RunningServer server({.attach_memory_catalog = true});
  const std::string value =
      StartupOptionValue(server, R"(-c application_name="a\"b")", "SHOW application_name");
  REQUIRE((value == "a\"b"));
  REQUIRE(server.Stop());
}

void RunStartupOptionEscapedBackslash() {
  std::cout << "  a doubled backslash yields one literal backslash in a startup option value"
            << '\n';
  RunningServer server({.attach_memory_catalog = true});
  const std::string value =
      StartupOptionValue(server, R"(-c application_name="a\\b")", "SHOW application_name");
  REQUIRE((value == "a\\b"));
  REQUIRE(server.Stop());
}

void RunStartupOptionTrailingDashCIsRejected() {
  std::cout << "  a trailing -c without an assignment is rejected" << '\n';
  RunningServer server({.attach_memory_catalog = true});
  RequireStartupOptionRejected(server, "-c TimeZone=UTC -c");
  REQUIRE(server.Stop());
}

void RunStartupOptionAssignmentWithoutEqualsIsRejected() {
  std::cout << "  a startup option assignment without an equals sign is rejected" << '\n';
  RunningServer server({.attach_memory_catalog = true});
  RequireStartupOptionRejected(server, "-c TimeZone=UTC -c search_path");
  REQUIRE(server.Stop());
}

void RunRefusedConnectionIsClosed() {
  std::cout << "  a refused connection is closed after the too-many-clients error" << '\n';
  RunningServer server({.max_connections = 1});

  const int held = Connect(server.port);
  REQUIRE((held >= 0));
  WaitForActiveConnections(*server, 1);

  const int refused = Connect(server.port);
  REQUIRE((refused >= 0));
  REQUIRE(SendAll(refused, StartupOnly()));
  REQUIRE((FrameReader(refused).ErrorSqlState() == "53300"));
  REQUIRE(FrameReader(refused).Eof());
  ::close(refused);

  REQUIRE(server.Stop());
  ::close(held);
}

void RunRefusedConnectionsDoNotLeakFileDescriptors() {
  std::cout << "  refused connections do not leak file descriptors" << '\n';
  RunningServer server({.max_connections = 1});

  const int held = Connect(server.port);
  REQUIRE((held >= 0));
  WaitForActiveConnections(*server, 1);
  const int baseline = CountOpenFileDescriptors();

  for (int attempt = 0; attempt < 64; attempt++) {
    const int refused = Connect(server.port);
    REQUIRE((refused >= 0));
    REQUIRE(SendAll(refused, StartupOnly()));
    REQUIRE((FrameReader(refused).ErrorSqlState() == "53300"));
    ::close(refused);
  }

  int after = CountOpenFileDescriptors();
  for (int attempt = 0; attempt < 300 && after > baseline + 4; attempt++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    after = CountOpenFileDescriptors();
  }
  REQUIRE((after <= baseline + 4));

  REQUIRE(server.Stop());
  ::close(held);
}

void RunAcceptSurvivesFileDescriptorExhaustion() {
  std::cout << "  an accept that runs out of file descriptors keeps the server accepting" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  DescriptorLimit limit;
  FillerDescriptors fillers;
  const int baseline = CountOpenFileDescriptors();
  limit.LowerTo(baseline + 32);

  for (;;) {
    const int filler = ::open("/dev/null", O_RDONLY);
    if (filler < 0) {
      break;
    }
    fillers.fds.push_back(filler);
  }
  const int fill_error = errno;
  REQUIRE((fill_error == EMFILE || fill_error == ENFILE));
  REQUIRE(!fillers.fds.empty());

  REQUIRE((::close(fillers.fds.back()) == 0));
  fillers.fds.pop_back();

  const int starved = Connect(server.port);
  REQUIRE((starved >= 0));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  ::close(starved);
  fillers.Clear();
  limit.Restore();

  const int recovered = Connect(server.port);
  REQUIRE((recovered >= 0));
  REQUIRE(SendAll(recovered, StartupAndQuery("SELECT 1")));
  REQUIRE(FrameReader(recovered).UntilReady());
  ::close(recovered);

  REQUIRE(server.Stop());
}

void RequireRepeatedNegotiationRejected(uint16_t port, const std::string& request) {
  const int client = ConnectWithTimeout(port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, request));
  REQUIRE((ReadNegotiationReply(client) == 'N'));
  REQUIRE(SendAll(client, request));
  REQUIRE((FrameReader(client).ErrorSqlState() == "08P01"));
  REQUIRE(FrameReader(client).Eof());
  ::close(client);
}

void RequireStartupQueryStillServed(uint16_t port) {
  const int client = ConnectWithTimeout(port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupAndQuery("SELECT 1")));
  REQUIRE(FrameReader(client).UntilReady());
  ::close(client);
}

void RunRepeatedNegotiationIsRejected() {
  std::cout << "  a repeated SSL or GSS request is rejected" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  RequireRepeatedNegotiationRejected(server.port,
                                     NegotiationRequest(hyleon::pgwire::SSL_REQUEST_CODE));
  RequireRepeatedNegotiationRejected(server.port,
                                     NegotiationRequest(hyleon::pgwire::GSSENC_REQUEST_CODE));
  RequireStartupQueryStillServed(server.port);

  REQUIRE(server.Stop());
}

void RunGssThenSslNegotiationIsAccepted() {
  std::cout << "  a GSS request followed by one SSL request keeps negotiating" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, NegotiationRequest(hyleon::pgwire::GSSENC_REQUEST_CODE)));
  REQUIRE((ReadNegotiationReply(client) == 'N'));
  REQUIRE(SendAll(client, NegotiationRequest(hyleon::pgwire::SSL_REQUEST_CODE)));
  REQUIRE((ReadNegotiationReply(client) == 'N'));
  REQUIRE(SendAll(client, StartupAndQuery("SELECT 1")));
  REQUIRE(FrameReader(client).UntilReady());
  ::close(client);

  REQUIRE(server.Stop());
}

void RunStartupWithoutNegotiation() {
  std::cout << "  a startup message without negotiation starts a session" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupAndQuery("SELECT 1")));
  REQUIRE(FrameReader(client).UntilReady());
  ::close(client);

  REQUIRE(server.Stop());
}

void RunConnectionsDrainTheRegistry() {
  std::cout << "  connections that come and go leave the registry empty" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  for (int attempt = 0; attempt < 32; attempt++) {
    const int client = ConnectWithTimeout(server.port);
    REQUIRE((client >= 0));
    REQUIRE(SendAll(client, StartupAndQuery("SELECT 1")));
    REQUIRE(FrameReader(client).UntilReady());
    ::close(client);
  }

  WaitForActiveConnections(*server, 0);

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  REQUIRE(FrameReader(client).UntilReady());
  WaitForActiveConnections(*server, 1);

  REQUIRE(server.Stop());
  ::close(client);
}

BackendKey OpenStartupSession(uint16_t port, int& client) {
  client = ConnectWithTimeout(port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  const BackendKey key = ReadBackendKey(client);
  REQUIRE((key.process_id != 0));
  return key;
}

void SendLongRunningQuery(int client) {
  REQUIRE(SendQuery(client, "SELECT sum(range) FROM range(1000000000)"));
}

void RequireCancelledSession(uint16_t port, const BackendKey& key, FrameReader& reader) {
  SendCancelRequest(port, key);
  REQUIRE((reader.ErrorSqlState() == "57014"));
  REQUIRE(reader.UntilReady());
}

void RequireSessionServesAQuery(int client, FrameReader& reader) {
  REQUIRE(SendQuery(client, "SELECT 1"));
  REQUIRE((reader.FirstColumnText() == "1"));
}

void RunSessionsKeepTheirOwnCancelEntry() {
  std::cout << "  a cancel request reaches the session it names and no other" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  int first = -1;
  const BackendKey first_key = OpenStartupSession(server.port, first);
  int second = -1;
  const BackendKey second_key = OpenStartupSession(server.port, second);
  REQUIRE((second_key.process_id != first_key.process_id));

  FrameReader first_reader(first);
  FrameReader second_reader(second);
  REQUIRE(first_reader.UntilReady());
  REQUIRE(second_reader.UntilReady());

  SendLongRunningQuery(first);
  SendLongRunningQuery(second);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));

  RequireCancelledSession(server.port, first_key, first_reader);

  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  REQUIRE_FALSE(HasPendingFrame(second));

  RequireCancelledSession(server.port, second_key, second_reader);

  RequireSessionServesAQuery(first, first_reader);
  RequireSessionServesAQuery(second, second_reader);

  REQUIRE(server.Stop());
  ::close(first);
  ::close(second);
}

void RunMalformedStartupIsProtocolViolation() {
  std::cout << "  a malformed startup packet is answered with a protocol violation" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  std::string packet;
  AppendInt32(packet, 9);
  AppendInt32(packet, 3U << 16U);
  packet.push_back('x');
  REQUIRE(SendAll(client, packet));
  REQUIRE((SqlStateBeforeDisconnect(client) == "08P01"));
  ::close(client);

  const int legal = ConnectWithTimeout(server.port);
  REQUIRE((legal >= 0));
  REQUIRE(SendAll(legal, StartupAndQuery("SELECT 1")));
  REQUIRE(FrameReader(legal).UntilReady());
  ::close(legal);

  REQUIRE(server.Stop());
}

void RunInvalidMessageLengthIsProtocolViolation() {
  std::cout << "  an invalid frontend message length is answered with a protocol violation" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  for (const int32_t length : {3, 0x7fffffff}) {
    const int client = ConnectWithTimeout(server.port);
    REQUIRE((client >= 0));
    REQUIRE(SendAll(client, StartupOnly()));
    REQUIRE(FrameReader(client).UntilReady());
    std::string frame;
    frame.push_back('Q');
    AppendInt32(frame, length);
    REQUIRE(SendAll(client, frame));
    REQUIRE((SqlStateBeforeDisconnect(client) == "08P01"));
    ::close(client);
  }

  REQUIRE(server.Stop());
}

void RunOversizedMessageIsRejectedBeforeTheContent() {
  std::cout << "  an oversized message length is rejected before its content arrives" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  REQUIRE(FrameReader(client).UntilReady());
  std::string frame;
  frame.push_back('Q');
  AppendInt32(frame, 0x7fffffff);
  REQUIRE(SendAll(client, frame));
  REQUIRE((SqlStateBeforeDisconnect(client) == "08P01"));
  ::close(client);

  const int legal = ConnectWithTimeout(server.port);
  REQUIRE((legal >= 0));
  REQUIRE(SendAll(legal, StartupAndQuery("SELECT 1")));
  REQUIRE(FrameReader(legal).UntilReady());
  ::close(legal);

  REQUIRE(server.Stop());
}

void RunMessageCutShortIsProtocolViolation() {
  std::cout << "  a message cut short of its declared length is a protocol violation" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  REQUIRE(FrameReader(client).UntilReady());
  std::string frame;
  frame.push_back('Q');
  AppendInt32(frame, 1024);
  frame.append("SELECT 1");
  REQUIRE(SendAll(client, frame));
  ::shutdown(client, SHUT_WR);
  REQUIRE((SqlStateBeforeDisconnect(client) == "08P01"));
  ::close(client);

  const int legal = ConnectWithTimeout(server.port);
  REQUIRE((legal >= 0));
  REQUIRE(SendAll(legal, StartupAndQuery("SELECT 1")));
  REQUIRE(FrameReader(legal).UntilReady());
  ::close(legal);

  REQUIRE(server.Stop());
}

void RunLargeMessageIsBufferedIncrementally() {
  std::cout << "  a message larger than one read chunk is buffered as it arrives" << '\n';
  constexpr size_t kPayload = static_cast<size_t>(4) * 1024 * 1024;
  RunningServer server(
      {.attach_memory_catalog = true, .max_message_size = static_cast<size_t>(8) * 1024 * 1024});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  REQUIRE(FrameReader(client).UntilReady());
  std::string sql = "SELECT length('";
  sql.append(kPayload, 'x');
  sql.append("')");
  sql.push_back('\0');
  std::string frame;
  frame.push_back('Q');
  AppendInt32(frame, static_cast<int32_t>(sql.size() + 4));
  frame += sql;
  REQUIRE(SendAll(client, frame));
  REQUIRE((FrameReader(client).FirstColumnText() == std::to_string(kPayload)));
  ::close(client);

  REQUIRE(server.Stop());
}

void RunHalfClosedClientStopsTheConnection() {
  std::cout << "  a client that half-closes while a reply is outstanding ends the connection"
            << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupAndQuery("SELECT 1")));
  FrameReader reader(client);
  REQUIRE(reader.UntilReady());

  REQUIRE(SendAll(client, StartupQueries("SELECT repeat('x', 40000) FROM range(64) tbl(i)")));
  REQUIRE((::shutdown(client, SHUT_RD) == 0));
  REQUIRE(reader.Eof());
  ::close(client);

  WaitForActiveConnections(*server, 0);
  REQUIRE(server.Stop());
}

void RunRewriteRejectionKeepsTheSession() {
  std::cout << "  a statement the rewriter refuses is an error that keeps the session" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  REQUIRE(FrameReader(client).UntilReady());

  FrameReader reader(client);
  REQUIRE(SendQuery(client, "SELECT 1 #>> '{x}'"));
  REQUIRE((reader.ErrorSqlState() == "0A000"));
  REQUIRE(reader.UntilReady());
  REQUIRE(SendQuery(client, "SELECT 1"));
  REQUIRE((reader.FirstColumnText() == "1"));
  ::close(client);

  REQUIRE(server.Stop());
}

void RunHandlerFallbackMapsEngineException() {
  std::cout << "  a statement the engine rejects keeps its SQLSTATE and the session" << '\n';
  RunningServer server({.attach_memory_catalog = true});

  const int client = ConnectWithTimeout(server.port);
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  REQUIRE(FrameReader(client).UntilReady());
  REQUIRE(SendQuery(client, "SELECT jsonb_array_length('[1,2'"));
  FrameReader reader(client);
  REQUIRE((reader.ErrorSqlState() == "42601"));
  REQUIRE(reader.UntilReady());
  REQUIRE(SendQuery(client, "SELECT 1"));
  REQUIRE((reader.FirstColumnText() == "1"));
  ::close(client);

  REQUIRE(server.Stop());
}

}

TEST_CASE("stop with a live connection", "[pgwire_server]") {
  RunLifecycle();
}

TEST_CASE("stop while a connection is being accepted", "[pgwire_server]") {
  RunStopDuringAccept();
}

TEST_CASE("stop with a statement inside the engine", "[pgwire_server]") {
  RunStopWithAStatementInTheEngine();
}

TEST_CASE("destroy after a stop that did not drain", "[pgwire_server]") {
  RunDestroyAfterAStopThatDidNotDrain();
}

TEST_CASE("a malformed startup option name", "[pgwire_server]") {
  RunStartupOptionNameIsRejected();
}

TEST_CASE("quoted startup option values", "[pgwire_server]") {
  RunStartupOptionQuotesAreUnquoted();
}

TEST_CASE("an escaped space in a startup option value", "[pgwire_server]") {
  RunStartupOptionEscapedSpace();
}

TEST_CASE("an escaped double quote in a startup option value", "[pgwire_server]") {
  RunStartupOptionEscapedDoubleQuote();
}

TEST_CASE("an escaped backslash in a startup option value", "[pgwire_server]") {
  RunStartupOptionEscapedBackslash();
}

TEST_CASE("a trailing -c without an assignment", "[pgwire_server]") {
  RunStartupOptionTrailingDashCIsRejected();
}

TEST_CASE("a startup option assignment without an equals sign", "[pgwire_server]") {
  RunStartupOptionAssignmentWithoutEqualsIsRejected();
}

TEST_CASE("a refused connection is closed after the error", "[pgwire_server]") {
  RunRefusedConnectionIsClosed();
}

TEST_CASE("refused connections do not leak file descriptors", "[pgwire_server]") {
  RunRefusedConnectionsDoNotLeakFileDescriptors();
}

TEST_CASE("an accept out of file descriptors keeps accepting", "[pgwire_server]") {
  RunAcceptSurvivesFileDescriptorExhaustion();
}

TEST_CASE("a repeated negotiation request", "[pgwire_server]") {
  RunRepeatedNegotiationIsRejected();
}

TEST_CASE("a GSS request followed by an SSL request", "[pgwire_server]") {
  RunGssThenSslNegotiationIsAccepted();
}

TEST_CASE("a startup message without negotiation", "[pgwire_server]") {
  RunStartupWithoutNegotiation();
}

TEST_CASE("closed connections leave the connection registry empty", "[pgwire_server]") {
  RunConnectionsDrainTheRegistry();
}

TEST_CASE("two sessions keep separate cancel entries", "[pgwire_server]") {
  RunSessionsKeepTheirOwnCancelEntry();
}

TEST_CASE("a malformed startup packet", "[pgwire_server]") {
  RunMalformedStartupIsProtocolViolation();
}

TEST_CASE("an invalid frontend message length", "[pgwire_server]") {
  RunInvalidMessageLengthIsProtocolViolation();
}

TEST_CASE("an oversized message is rejected before its content", "[pgwire_server]") {
  RunOversizedMessageIsRejectedBeforeTheContent();
}

TEST_CASE("a message cut short of its declared length", "[pgwire_server]") {
  RunMessageCutShortIsProtocolViolation();
}

TEST_CASE("a message larger than one read chunk", "[pgwire_server]") {
  RunLargeMessageIsBufferedIncrementally();
}

TEST_CASE("an engine exception in a message handler", "[pgwire_server]") {
  RunHandlerFallbackMapsEngineException();
}

TEST_CASE("a statement the rewriter refuses", "[pgwire_server]") {
  RunRewriteRejectionKeepsTheSession();
}

TEST_CASE("a client that half-closes while a reply is outstanding", "[pgwire_server]") {
  RunHalfClosedClientStopsTheConnection();
}

namespace {

bool WaitsClosedWithin(int fd, int milliseconds) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  while (std::chrono::steady_clock::now() < deadline) {
    timeval timeout{};
    timeout.tv_usec = static_cast<__suseconds_t>(50 * 1000);
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
      return false;
    }
    std::array<char, 16> buffer{};
    const ssize_t got = ::recv(fd, buffer.data(), buffer.size(), 0);
    if (got == 0) {
      return true;
    }
    if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
      return true;
    }
  }
  return false;
}

hyleon::pgwire::ServerConfig ConnectTimeoutConfig(hyleon::pgwire::AuthMethod auth) {
  hyleon::pgwire::ServerConfig config;
  config.host = "127.0.0.1";
  config.port = 0;
  config.auth = auth;
  config.role_lookup = [](std::string_view user) -> std::optional<hyleon::pgwire::LoginRole> {
    if (user != "hyleon") {
      return std::nullopt;
    }
    return hyleon::pgwire::LoginRole{0, "hyleon", true,
                                     hyleon::pgwire::GenerateScramVerifier("secret")};
  };
  config.connect_timeout_ms = 200;
  config.shutdown_timeout_ms = 2000;
  return config;
}

void RunSlowStartupIsDroppedByConnectTimeout() {
  duckdb::shared_ptr<duckdb::DuckDB> const database = MemoryDatabase();
  hyleon::pgwire::Server server(database, ConnectTimeoutConfig(hyleon::pgwire::AuthMethod::Trust));
  std::string error;
  REQUIRE(server.Start(error));
  std::thread serving([&server]() { server.Serve(); });
  const int client = ConnectWithTimeout(server.BoundPort());
  REQUIRE((client >= 0));
  const std::array<char, 2> partial{};
  REQUIRE((::send(client, partial.data(), partial.size(), 0) == 2));
  const auto begin = std::chrono::steady_clock::now();
  const bool dropped = WaitsClosedWithin(client, 1500);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  ::close(client);
  REQUIRE(server.Stop());
  serving.join();
  INFO("elapsed ms=" << elapsed.count());
  REQUIRE(dropped);
}

void RunSlowPayloadIsDroppedByIdleTimeout() {
  duckdb::shared_ptr<duckdb::DuckDB> const database = MemoryDatabase();
  hyleon::pgwire::ServerConfig config;
  config.host = "127.0.0.1";
  config.port = 0;
  config.auth = hyleon::pgwire::AuthMethod::Trust;
  config.role_lookup = [](std::string_view user) -> std::optional<hyleon::pgwire::LoginRole> {
    if (user != "hyleon") {
      return std::nullopt;
    }
    return hyleon::pgwire::LoginRole{0, "hyleon", true, {}};
  };
  config.idle_timeout_ms = 200;
  config.shutdown_timeout_ms = 2000;
  hyleon::pgwire::Server server(database, config);
  std::string error;
  REQUIRE(server.Start(error));
  std::thread serving([&server]() { server.Serve(); });
  const int client = ConnectWithTimeout(server.BoundPort());
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  REQUIRE(FrameReader(client).UntilReady());
  std::string frame;
  frame.push_back('Q');
  AppendInt32(frame, 1024);
  frame.append("SELECT 1");
  REQUIRE(SendAll(client, frame));
  const auto begin = std::chrono::steady_clock::now();
  const bool dropped = WaitsClosedWithin(client, 1500);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  ::close(client);
  REQUIRE(server.Stop());
  serving.join();
  INFO("elapsed ms=" << elapsed.count());
  REQUIRE(dropped);
}

void RunSlowRefusedStartupIsDroppedByConnectTimeout() {
  RunningServer server({.max_connections = 1, .connect_timeout_ms = 200});
  const int held = Connect(server.port);
  REQUIRE((held >= 0));
  WaitForActiveConnections(*server, 1);
  const int refused = ConnectWithTimeout(server.port);
  REQUIRE((refused >= 0));
  const auto begin = std::chrono::steady_clock::now();
  const bool dropped = WaitsClosedWithin(refused, 1500);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  ::close(refused);
  ::close(held);
  REQUIRE(server.Stop());
  INFO("elapsed ms=" << elapsed.count());
  REQUIRE(dropped);
}

void RunSlowAuthenticationIsDroppedByConnectTimeout() {
  duckdb::shared_ptr<duckdb::DuckDB> const database = MemoryDatabase();
  hyleon::pgwire::Server server(database, ConnectTimeoutConfig(hyleon::pgwire::AuthMethod::SCRAM));
  std::string error;
  REQUIRE(server.Start(error));
  std::thread serving([&server]() { server.Serve(); });
  const int client = ConnectWithTimeout(server.BoundPort());
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupOnly()));
  std::array<char, 5> header{};
  REQUIRE(ReadExactly(client, header.data(), header.size()));
  REQUIRE((header[0] == 'R'));
  const int32_t length = hyleon::pgwire::testing::DecodeInt32(header.data() + 1);
  REQUIRE((length >= 4));
  std::string payload(static_cast<size_t>(length) - 4, '\0');
  REQUIRE(ReadExactly(client, payload.data(), payload.size()));
  const auto begin = std::chrono::steady_clock::now();
  const bool dropped = WaitsClosedWithin(client, 1500);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  ::close(client);
  REQUIRE(server.Stop());
  serving.join();
  INFO("elapsed ms=" << elapsed.count());
  REQUIRE(dropped);
}

hyleon::pgwire::ServerConfig AuthConfig(hyleon::pgwire::AuthMethod auth,
                                        hyleon::pgwire::RoleLookup lookup) {
  hyleon::pgwire::ServerConfig config;
  config.host = "127.0.0.1";
  config.port = 0;
  config.auth = auth;
  config.role_lookup = std::move(lookup);
  config.shutdown_timeout_ms = 2000;
  return config;
}

void RunStartupAuthRejection(hyleon::pgwire::ServerConfig config, std::string_view user,
                             std::string_view expected_sqlstate) {
  duckdb::shared_ptr<duckdb::DuckDB> const database = MemoryDatabase();
  hyleon::pgwire::Server server(database, std::move(config));
  std::string error;
  REQUIRE(server.Start(error));
  std::thread serving([&server]() { server.Serve(); });
  const int client = ConnectWithTimeout(server.BoundPort());
  REQUIRE((client >= 0));
  REQUIRE(SendAll(client, StartupForUser(user)));
  REQUIRE((FrameReader(client).ErrorSqlState() == expected_sqlstate));
  ::close(client);
  REQUIRE(server.Stop());
  serving.join();
}

std::string SessionValue(hyleon::pgwire::testing::FrameReader& reader, int client,
                         std::string_view sql) {
  REQUIRE(SendAll(client, QueryMessage(sql)));
  return reader.FirstColumnText();
}

class StderrCapture {
public:
  StderrCapture() : previous_(std::cerr.rdbuf(stream_.rdbuf())) {}
  ~StderrCapture() {
    std::cerr.rdbuf(previous_);
  }
  StderrCapture(const StderrCapture&) = delete;
  StderrCapture& operator=(const StderrCapture&) = delete;
  StderrCapture(StderrCapture&&) = delete;
  StderrCapture& operator=(StderrCapture&&) = delete;

  std::string Text() {
    return stream_.str();
  }

private:
  std::ostringstream stream_;
  std::streambuf* previous_;
};

}

TEST_CASE("a client that stalls the startup phase is dropped after connect_timeout_ms",
          "[pgwire_server]") {
  RunSlowStartupIsDroppedByConnectTimeout();
}

TEST_CASE("a client that stalls the password phase is dropped after connect_timeout_ms",
          "[pgwire_server]") {
  RunSlowAuthenticationIsDroppedByConnectTimeout();
}

TEST_CASE("a client that stalls inside a message is dropped after idle_timeout_ms",
          "[pgwire_server]") {
  RunSlowPayloadIsDroppedByIdleTimeout();
}

TEST_CASE("a refused client that stalls the startup phase is dropped after connect_timeout_ms",
          "[pgwire_server]") {
  RunSlowRefusedStartupIsDroppedByConnectTimeout();
}

TEST_CASE("a trusted connection needs a role the lookup returns", "[pgwire_server]") {
  RunStartupAuthRejection(
      AuthConfig(hyleon::pgwire::AuthMethod::Trust,
                 [](std::string_view) -> std::optional<hyleon::pgwire::LoginRole> {
                   return std::nullopt;
                 }),
      "missing_role", "28000");
}

TEST_CASE("a SCRAM connection without a password verifier is refused", "[pgwire_server]") {
  RunStartupAuthRejection(
      AuthConfig(hyleon::pgwire::AuthMethod::SCRAM,
                 [](std::string_view user) -> std::optional<hyleon::pgwire::LoginRole> {
                   if (user != "nopass") {
                     return std::nullopt;
                   }
                   return hyleon::pgwire::LoginRole{0, "nopass", false, {}};
                 }),
      "nopass", "28P01");
}

TEST_CASE("a trusted session reports its authenticated role and superuser flag",
          "[pgwire_server]") {
  duckdb::shared_ptr<duckdb::DuckDB> const database = MemoryDatabase();
  hyleon::pgwire::Server server(
      database, AuthConfig(hyleon::pgwire::AuthMethod::Trust,
                           [](std::string_view user) -> std::optional<hyleon::pgwire::LoginRole> {
                             if (user == "reader") {
                               return hyleon::pgwire::LoginRole{0, "reader", false, {}};
                             }
                             if (user == "admin") {
                               return hyleon::pgwire::LoginRole{0, "admin", true, {}};
                             }
                             return std::nullopt;
                           }));
  std::string error;
  REQUIRE(server.Start(error));
  std::thread serving([&server]() { server.Serve(); });
  const auto check = [&](std::string_view user, std::string_view superuser) {
    const int client = ConnectWithTimeout(server.BoundPort());
    REQUIRE((client >= 0));
    REQUIRE(SendAll(client, StartupForUser(user)));
    hyleon::pgwire::testing::FrameReader reader(client);
    REQUIRE(reader.UntilReady());
    const std::string identity_sql =
        "SELECT current_user || '|' || current_role || '|' || session_user || '|' || "
        "current_setting('is_superuser') || '|' || current_setting('session_authorization')";
    const std::string expected = std::string(user) + "|" + std::string(user) + "|" +
                                 std::string(user) + "|" + std::string(superuser) + "|" +
                                 std::string(user);
    REQUIRE((SessionValue(reader, client, identity_sql) == expected));
    ::close(client);
  };
  check("reader", "off");
  check("admin", "on");
  REQUIRE(server.Stop());
  serving.join();
}

TEST_CASE("server sessions log authentication events and track role connections",
          "[pgwire_server]") {
  hyleon::pgwire::ResetSecurityObservabilityForTests();
  std::string output;
  {
    StderrCapture capture;
    duckdb::shared_ptr<duckdb::DuckDB> const database = MemoryDatabase();
    hyleon::pgwire::Server server(
        database, AuthConfig(hyleon::pgwire::AuthMethod::Trust,
                             [](std::string_view user) -> std::optional<hyleon::pgwire::LoginRole> {
                               if (user == "reader") {
                                 return hyleon::pgwire::LoginRole{7, "reader", false, {}};
                               }
                               return std::nullopt;
                             }));
    std::string error;
    REQUIRE(server.Start(error));
    std::thread serving([&server]() { server.Serve(); });
    const int denied = ConnectWithTimeout(server.BoundPort());
    REQUIRE((denied >= 0));
    REQUIRE(SendAll(denied, StartupForUser("missing")));
    REQUIRE((hyleon::pgwire::testing::FrameReader(denied).ErrorSqlState() == "28000"));
    ::close(denied);
    const int client = ConnectWithTimeout(server.BoundPort());
    REQUIRE((client >= 0));
    REQUIRE(SendAll(client, StartupForUser("reader")));
    hyleon::pgwire::testing::FrameReader reader(client);
    REQUIRE(reader.UntilReady());
    auto rows = hyleon::pgwire::SecurityMetricsSnapshot();
    bool reader_active = false;
    for (const auto& row : rows) {
      if (row.metric == "auth_successes") {
        REQUIRE((row.value == 1.0));
      }
      if (row.metric == "auth_failures") {
        REQUIRE((row.value == 1.0));
      }
      if (row.metric == "connections_by_role" &&
          row.details.find("\"role\":\"reader\"") != std::string::npos) {
        reader_active = true;
        REQUIRE((row.value == 1.0));
      }
    }
    REQUIRE(reader_active);
    ::close(client);
    REQUIRE(server.Stop());
    serving.join();
    rows = hyleon::pgwire::SecurityMetricsSnapshot();
    bool reader_inactive = false;
    for (const auto& row : rows) {
      if (row.metric == "connections_by_role" &&
          row.details.find("\"role\":\"reader\"") != std::string::npos) {
        reader_inactive = true;
        REQUIRE((row.value == 0.0));
      }
    }
    REQUIRE(reader_inactive);
    output = capture.Text();
  }
  REQUIRE((output.find("\"event\":\"auth_failure\"") != std::string::npos));
  REQUIRE((output.find("\"role\":\"missing\"") != std::string::npos));
  REQUIRE((output.find("\"method\":\"trust\"") != std::string::npos));
  REQUIRE((output.find("\"sqlstate\":\"28000\"") != std::string::npos));
  REQUIRE((output.find("\"event\":\"auth_success\"") != std::string::npos));
  REQUIRE((output.find("\"role\":\"reader\"") != std::string::npos));
  REQUIRE((output.find("\"sqlstate\":\"00000\"") != std::string::npos));
  REQUIRE((output.find("127.0.0.1:") != std::string::npos));
}
