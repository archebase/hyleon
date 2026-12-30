#include "hyleon/pgwire/server.hpp"

#include <poll.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <duckdb/common/shared_ptr_ipp.hpp>
#include <duckdb/main/database.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../detail/server_internal.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/pgwire/buffer.hpp"
#include "hyleon/pgwire/protocol.hpp"
#include "hyleon/pgwire/scram.hpp"
using namespace ::hyleon::common::failure;

namespace hyleon::pgwire {

using namespace detail;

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
      return StartupOutcome::Failed;
    }
    const int32_t length = DecodeInt32(header.data());
    if (length < 8 || static_cast<size_t>(length) > kMaxStartupPacket) {
      error = "invalid startup packet length";
      return StartupOutcome::Failed;
    }
    std::string payload(static_cast<size_t>(length) - 4, '\0');
    if (!ReadAll(client_fd, payload.data(), payload.size(),
                 StartupReadTimeoutMs(CurrentSocketTimeouts()))) {
      error = "client closed the connection during startup";
      return StartupOutcome::Failed;
    }

    const int32_t code = DecodeInt32(payload.data());
    if (code == kSslRequestCode) {
      if (ssl_requested) {
        error = "repeated SSL negotiation request during startup";
        return StartupOutcome::Failed;
      }
      if (negotiation_rounds >= kMaxStartupNegotiationRounds) {
        error = "too many startup negotiation rounds";
        return StartupOutcome::Failed;
      }
      ssl_requested = true;
      ++negotiation_rounds;
      if (!WriteAll(client_fd, "N", 1, CurrentSocketTimeouts().write_ms)) {
        error = "client closed the connection during startup";
        return StartupOutcome::Failed;
      }
      continue;
    }
    if (code == kCancelRequestCode) {
      if (payload.size() < 12) {
        error = "invalid cancel request";
        return StartupOutcome::Failed;
      }
      cancel.process_id = DecodeInt32(std::string_view(payload).substr(4).data());
      cancel.secret = DecodeInt32(std::string_view(payload).substr(8).data());
      return StartupOutcome::Cancel;
    }
    if (code == kGssencRequestCode) {
      if (gss_requested) {
        error = "repeated GSS negotiation request during startup";
        return StartupOutcome::Failed;
      }
      if (negotiation_rounds >= kMaxStartupNegotiationRounds) {
        error = "too many startup negotiation rounds";
        return StartupOutcome::Failed;
      }
      gss_requested = true;
      ++negotiation_rounds;
      if (!WriteAll(client_fd, "N", 1, CurrentSocketTimeouts().write_ms)) {
        error = "client closed the connection during startup";
        return StartupOutcome::Failed;
      }
      continue;
    }

    try {
      startup = ParseStartup(payload);
    } catch (const ProtocolError& protocol_error) {
      error = protocol_error.what();
      return StartupOutcome::Failed;
    }
    if ((static_cast<unsigned int>(startup.protocol_version) >> 16U) != 3) {
      error = "unsupported protocol version";
      return StartupOutcome::Failed;
    }
    return StartupOutcome::Started;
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
  if (length < 4 || static_cast<size_t>(length) > kMaxStartupPacket) {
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
    failure = AuthFailure::Role;
    error = "role \"" + user + "\" does not exist or cannot log in";
    return false;
  }
  const std::optional<LoginRole> resolved = config_.role_lookup(user);
  if (!resolved.has_value()) {
    failure = AuthFailure::Role;
    error = "role \"" + user + "\" does not exist or cannot log in";
    return false;
  }
  role = *resolved;
  if (config_.auth == AuthMethod::Trust) {
    return true;
  }
  if (config_.auth != AuthMethod::SCRAM) {
    failure = AuthFailure::Protocol;
    error = "unsupported authentication method";
    return false;
  }
  return AuthenticateScram(client_fd, role, error, failure);
}

bool Server::SharedState::AuthenticateScram(int client_fd, const LoginRole& role,
                                            std::string& error, AuthFailure& failure) {
  ScramVerifier verifier;
  if (role.password_verifier.empty() || !ParseScramVerifier(role.password_verifier, verifier)) {
    failure = AuthFailure::Credentials;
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
    failure = AuthFailure::Protocol;
    error = "invalid SASL initial response";
    return false;
  }
  if (std::string_view(payload.data(), separator) != kScramSha256Mechanism) {
    failure = AuthFailure::Protocol;
    error = "client selected an invalid SASL authentication mechanism";
    return false;
  }
  const int32_t response_length =
      DecodeInt32(std::string_view(payload).substr(separator + 1).data());
  if (response_length < 0 ||
      separator + 5 + static_cast<size_t>(response_length) > payload.size()) {
    failure = AuthFailure::Protocol;
    error = "invalid SASL initial response";
    return false;
  }
  const std::string_view client_first =
      std::string_view(payload).substr(separator + 5, static_cast<size_t>(response_length));

  ScramServer scram(role.name, verifier);
  std::string scram_error;
  const std::string server_first = scram.HandleClientFirst(client_first, scram_error);
  if (server_first.empty()) {
    failure = AuthFailure::Protocol;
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
    failure = credentials ? AuthFailure::Credentials : AuthFailure::Protocol;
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
  AppendErrorResponse(out, {kSeverityFatal, sqlstate, message});
  WriteAll(client_fd, out.Data().data(), out.Size(), CurrentSocketTimeouts().write_ms);
}

}
