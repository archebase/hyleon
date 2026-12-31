#include "hyleon/pgwire/server.hpp"

#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <duckdb/common/shared_ptr_ipp.hpp>
#include <duckdb/main/database.hpp>

#include <memory>
#include <new>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../detail/server_internal.hpp"
#include "../detail/session_scan.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/numeric_text.hpp"
#include "hyleon/common/text/whitespace.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/security_observability.hpp"
#include "hyleon/pgwire/server_diagnostics.hpp"
#include "hyleon/pgwire/session.hpp"
#include "hyleon/pgwire/sql_tokens.hpp"
using namespace ::hyleon::common;

namespace hyleon::pgwire {

using namespace detail;

namespace {

bool IsStartupOptionName(std::string_view name) {
  if (name.empty() || name.size() > kMaxStartupOptionName) {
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
  auto* const storage =
      reinterpret_cast<sockaddr*>(&address);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
  if (::getpeername(client_fd, storage, &length) != 0) {
    return {};
  }
  std::array<char, NI_MAXHOST> host{};
  std::array<char, NI_MAXSERV> service{};
  if (::getnameinfo(storage, length, host.data(), host.size(), service.data(), service.size(),
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
    return {};
  }
  std::string remote(host.data());
  if (service[0] != '\0') {
    if (address.ss_family == AF_INET6) {
      remote = "[" + remote + "]:";
    } else {
      remote += ":";
    }
    remote += service.data();
  }
  return remote;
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
      WriteFatal(connection.fd, hyleon::common::kOutOfMemory, error.what());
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
  if (ReadStartup(client_fd, startup, cancel, error) == StartupOutcome::Started) {
    WriteFatal(client_fd, hyleon::common::kTooManyConnections, "sorry, too many clients already");
  }
}

namespace {

void ServeMessages(int client_fd, Session& session, SocketSink& sink, size_t max_message_size);

}

void Server::SharedState::HandleClient(int client_fd) {
  auto& timeouts = CurrentSocketTimeouts();
  SocketSink sink(client_fd, timeouts.write_ms);

  std::string error;
  StartupMessage startup;
  CancelKey cancel;
  const StartupOutcome outcome = ReadStartup(client_fd, startup, cancel, error);
  if (outcome == StartupOutcome::Failed) {
    WriteFatal(client_fd, hyleon::common::kProtocolViolation, error);
    return;
  }
  if (outcome == StartupOutcome::Cancel) {
    Cancel(cancel);
    return;
  }

  AuthFailure auth_failure = AuthFailure::Protocol;
  LoginRole role;
  const std::string method = config_.auth == AuthMethod::Trust ? "trust" : "scram-sha-256";
  const std::string remote = RemoteAddress(client_fd);
  if (!Authenticate(client_fd, startup, error, auth_failure, role)) {
    std::string_view auth_state = hyleon::common::kProtocolViolation;
    if (auth_failure == AuthFailure::Role) {
      auth_state = hyleon::common::kInvalidAuthorization;
    } else if (auth_failure == AuthFailure::Credentials) {
      auth_state = hyleon::common::kInvalidPassword;
    }
    LogAuthEvent(false, startup.Parameter("user"), method, remote, auth_state);
    WriteFatal(client_fd, auth_state, error);
    return;
  }
  LogAuthEvent(true, role.name, method, remote, "00000");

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
    WriteFatal(client_fd, hyleon::common::kProtocolViolation, startup_option_error);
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
  AppendErrorResponse(out, {kSeverityFatal, hyleon::common::kProtocolViolation, message});
  SendAfterInboundFailure(sink, out);
  ::shutdown(client_fd, SHUT_RD);
}

bool ServeCopyData(int client_fd, Session& session, SocketSink& sink, size_t length,
                   std::vector<char>& copy_chunk, Buffer& out) {
  size_t remaining = length;
  const size_t wanted = std::min(remaining, kCopyDataChunkSize);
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
      AppendErrorResponse(out, {kSeverityError, hyleon::common::kProtocolViolation,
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
            out, {kSeverityError, hyleon::common::kProtocolViolation, "unsupported message type"});
        sink.Send(out);
        return false;
    }
  } catch (const ProtocolError& protocol_error) {
    AppendErrorResponse(
        out, {kSeverityError, hyleon::common::kProtocolViolation, protocol_error.what()});
    if (type == 'Q') {
      AppendReadyForQuery(out, session.StatusByte());
    } else {
      session.NoteProtocolError();
    }
    sink.Send(out);
  } catch (const SqlRewriteErrorSignal& signal) {
    const SqlRewriteRejection rejection = signal.rejection();
    AppendErrorResponse(out, {kSeverityFatal, rejection.sqlstate(), rejection.what()});
    sink.Send(out);
    return false;
  } catch (const std::bad_alloc& error) {
    AppendErrorResponse(out, {kSeverityFatal, hyleon::common::kOutOfMemory, error.what()});
    sink.Send(out);
    return false;
  } catch (...) {
    const FailureReport report = DescribeCaughtException("statement failed");
    AppendErrorResponse(out, {kSeverityFatal, report.sqlstate, report.message});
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
      AppendErrorResponse(out, {kSeverityFatal, hyleon::common::kProtocolViolation,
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
      if (size > 0 && reader.Read(size, payload) != PayloadOutcome::Read) {
        ReportInboundFailure(client_fd, sink, out,
                             "the client closed a message before its declared length");
      }
      return;
    }

    switch (reader.Read(size, payload)) {
      case PayloadOutcome::Read:
        break;
      case PayloadOutcome::ClientGone:
        ReportInboundFailure(client_fd, sink, out,
                             "the client closed a message before its declared length");
        return;
      case PayloadOutcome::TooLarge:
        out.Clear();
        AppendErrorResponse(out, {kSeverityFatal, hyleon::common::kOutOfMemory,
                                  "the message could not be buffered"});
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
