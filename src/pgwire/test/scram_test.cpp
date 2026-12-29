#include "pgwire/scram.hpp"

#include "duckdb/common/typedefs.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "catch.hpp"
#include "pgwire/base64.hpp"

namespace {

using hyleon::pgwire::Base64Decode;
using hyleon::pgwire::Base64Encode;
using hyleon::pgwire::ConstantTimeEquals;
using hyleon::pgwire::GenerateScramVerifier;
using hyleon::pgwire::ParseScramVerifier;
using hyleon::pgwire::ScramServer;
using hyleon::pgwire::ScramVerifier;
using hyleon::pgwire::VerifyScramPassword;

std::vector<uint8_t> Sha256(std::string_view data) {
  std::vector<uint8_t> digest(EVP_MAX_MD_SIZE);
  unsigned int size = 0;
  REQUIRE((EVP_Digest(data.data(), data.size(), digest.data(), &size, EVP_sha256(), nullptr) == 1));
  digest.resize(size);
  return digest;
}

std::vector<uint8_t> HmacSha256(std::string_view key, std::string_view data) {
  std::vector<uint8_t> mac(EVP_MAX_MD_SIZE);
  unsigned int size = 0;
  REQUIRE(
      (HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
            duckdb::const_uchar_ptr_cast(data.data()), data.size(), mac.data(), &size) != nullptr));
  mac.resize(size);
  return mac;
}

std::vector<uint8_t> Pbkdf2Sha256(std::string_view password, std::string_view salt,
                                  int iterations) {
  std::vector<uint8_t> key(32);
  REQUIRE(
      (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                         duckdb::const_uchar_ptr_cast(salt.data()), static_cast<int>(salt.size()),
                         iterations, EVP_sha256(), static_cast<int>(key.size()), key.data()) == 1));
  return key;
}

std::string RequireBase64Decode(std::string_view text) {
  std::string out;
  REQUIRE(Base64Decode(text, out));
  return out;
}

std::string_view AsStringView(const std::vector<uint8_t>& bytes) {
  return {duckdb::const_char_ptr_cast(bytes.data()), bytes.size()};
}

std::map<char, std::string> ParseAttributes(std::string_view message) {
  std::map<char, std::string> attributes;
  size_t pos = 0;
  while (pos <= message.size()) {
    const size_t end = message.find(',', pos);
    const std::string_view field =
        message.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
    REQUIRE((field.size() >= 2));
    REQUIRE((field[1] == '='));
    attributes[field[0]] = std::string(field.substr(2));
    if (end == std::string_view::npos) {
      break;
    }
    pos = end + 1;
  }
  return attributes;
}

std::vector<uint8_t> Xor(const std::vector<uint8_t>& left, const std::vector<uint8_t>& right) {
  REQUIRE((left.size() == right.size()));
  std::vector<uint8_t> out(left.size());
  for (size_t i = 0; i < left.size(); i++) {
    out[i] = static_cast<uint8_t>(left[i] ^ right[i]);
  }
  return out;
}

constexpr std::string_view kGs2Header = "n,,";

struct ClientFinal {
  std::string channel_binding;
  std::string combined_nonce;
  std::string proof;
  std::string without_proof;
  std::string message;
  std::string expected_server_final;
};

ClientFinal BuildClientFinal(std::string_view client_first_bare, std::string_view server_first,
                             std::string_view password) {
  const std::map<char, std::string> server_attributes = ParseAttributes(server_first);
  const std::string salt = RequireBase64Decode(server_attributes.at('s'));
  const int iterations = std::stoi(server_attributes.at('i'));
  const std::vector<uint8_t> salted_password = Pbkdf2Sha256(password, salt, iterations);
  const std::vector<uint8_t> client_key = HmacSha256(AsStringView(salted_password), "Client Key");
  const std::vector<uint8_t> stored_key = Sha256(AsStringView(client_key));
  const std::string channel_binding = Base64Encode(kGs2Header);
  const std::string combined_nonce = server_attributes.at('r');
  const std::string without_proof = "c=" + channel_binding + ",r=" + combined_nonce;
  const std::string auth_message =
      std::string(client_first_bare) + "," + std::string(server_first) + "," + without_proof;
  const std::vector<uint8_t> client_signature = HmacSha256(AsStringView(stored_key), auth_message);
  const std::vector<uint8_t> server_key = HmacSha256(AsStringView(salted_password), "Server Key");
  const std::vector<uint8_t> server_signature = HmacSha256(AsStringView(server_key), auth_message);
  const std::string proof = Base64Encode(Xor(client_key, client_signature));
  return {channel_binding,
          combined_nonce,
          proof,
          without_proof,
          without_proof + ",p=" + proof,
          "v=" + Base64Encode(server_signature)};
}

struct Conversation {
  ScramServer server{"alice", "correct horse"};
  std::string client_first_bare = "n=alice,r=clientnonce0123456789";
  std::string client_first = "n,," + client_first_bare;
  std::string error;
  std::string server_first;
  ClientFinal final_message;

  Conversation() {
    server_first = server.HandleClientFirst(client_first, error);
    REQUIRE_FALSE(server_first.empty());
    REQUIRE(error.empty());
    final_message = BuildClientFinal(client_first_bare, server_first, "correct horse");
  }
};

bool Authenticate(ScramServer& server, const ClientFinal& client_final, std::string& server_final,
                  std::string& error, bool& credentials) {
  return server.HandleClientFinal(client_final.message, server_final, error, credentials);
}

void CheckClientFirst(std::string_view client_first,
                      std::optional<std::string_view> expected_error) {
  ScramServer server("alice", "correct horse");
  std::string error;
  const std::string server_first = server.HandleClientFirst(client_first, error);
  if (expected_error.has_value()) {
    CHECK(server_first.empty());
    CHECK((error.find(*expected_error) != std::string::npos));
  } else {
    CHECK_FALSE(server_first.empty());
    CHECK(error.empty());
  }
}

void CheckClientFinalRejected(Conversation& conversation, const ClientFinal& client_final,
                              std::optional<bool> expected_credentials,
                              std::string_view expected_error) {
  std::string server_final;
  std::string error;
  bool credentials = true;
  CHECK_FALSE(Authenticate(conversation.server, client_final, server_final, error, credentials));
  if (expected_credentials.has_value()) {
    CHECK((credentials == *expected_credentials));
  }
  CHECK((error.find(expected_error) != std::string::npos));
}

}

TEST_CASE("SCRAM completes an authentication exchange", "[scram]") {
  Conversation conversation;
  std::string server_final;
  std::string error;
  bool credentials = true;
  REQUIRE(Authenticate(conversation.server, conversation.final_message, server_final, error,
                       credentials));
  CHECK_FALSE(credentials);
  CHECK(error.empty());
  CHECK((server_final == conversation.final_message.expected_server_final));
}

TEST_CASE("SCRAM fails authentication when the client uses the wrong password", "[scram]") {
  Conversation conversation;
  const ClientFinal wrong_password =
      BuildClientFinal(conversation.client_first_bare, conversation.server_first, "wrong horse");
  std::string server_final;
  std::string error;
  bool credentials = false;
  CHECK_FALSE(Authenticate(conversation.server, wrong_password, server_final, error, credentials));
  CHECK(credentials);
  CHECK((error.find("password authentication failed") != std::string::npos));
}

TEST_CASE("SCRAM rejects a client first message with a mandatory extension", "[scram]") {
  CheckClientFirst("n,,m=channel-binding,n=alice,r=abc", "mandatory extension");
}

TEST_CASE("SCRAM rejects duplicated attributes in the client first message", "[scram]") {
  CheckClientFirst("n,,n=alice,r=abc,r=def", "repeats the 'r' attribute");
}

TEST_CASE("SCRAM rejects a malformed client first message", "[scram]") {
  CheckClientFirst("n,,n=alice,r", "malformed attribute");
}

TEST_CASE("SCRAM rejects an unsupported GS2 header", "[scram]") {
  CheckClientFirst("p=tls-unique,,n=alice,r=abc", "unsupported GS2 header");
}

TEST_CASE("SCRAM rejects a client first message without a nonce", "[scram]") {
  CheckClientFirst("n,,n=alice", "no nonce");
}

TEST_CASE("SCRAM rejects a client final message with a mandatory extension", "[scram]") {
  Conversation conversation;
  ClientFinal client_final = conversation.final_message;
  client_final.message = client_final.without_proof + ",m=channel-binding,p=" + client_final.proof;
  CheckClientFinalRejected(conversation, client_final, false, "mandatory extension");
}

TEST_CASE("SCRAM rejects duplicated attributes in the client final message", "[scram]") {
  Conversation conversation;
  ClientFinal client_final = conversation.final_message;
  client_final.message = "c=" + client_final.channel_binding + ",r=" + client_final.combined_nonce +
                         ",r=" + client_final.combined_nonce + ",p=" + client_final.proof;
  CheckClientFinalRejected(conversation, client_final, std::nullopt, "repeats the 'r' attribute");
}

TEST_CASE("SCRAM rejects a client final message with a wrong nonce", "[scram]") {
  Conversation conversation;
  ClientFinal client_final = conversation.final_message;
  client_final.message =
      "c=" + client_final.channel_binding + ",r=clientnonce0123456789" + ",p=" + client_final.proof;
  CheckClientFinalRejected(conversation, client_final, false, "nonce does not match");
}

TEST_CASE("SCRAM rejects a client final message with a wrong channel binding", "[scram]") {
  Conversation conversation;
  ClientFinal client_final = conversation.final_message;
  client_final.message = "c=" + Base64Encode("p=tls-unique,,") +
                         ",r=" + client_final.combined_nonce + ",p=" + client_final.proof;
  CheckClientFinalRejected(conversation, client_final, false, "channel binding");
}

TEST_CASE("SCRAM rejects a client final message where the proof is not the last attribute",
          "[scram]") {
  Conversation conversation;
  ClientFinal client_final = conversation.final_message;
  client_final.message = client_final.without_proof + ",p=" + client_final.proof + ",x=trailing";
  CheckClientFinalRejected(conversation, client_final, std::nullopt, "not the last attribute");
}

TEST_CASE("SCRAM rejects a client final message with a proof that is not base64", "[scram]") {
  Conversation conversation;
  ClientFinal client_final = conversation.final_message;
  client_final.message = client_final.without_proof + ",p=notbase64!";
  CheckClientFinalRejected(conversation, client_final, false, "not valid base64");
}

TEST_CASE("SCRAM rejects a client final message without a channel binding", "[scram]") {
  Conversation conversation;
  ClientFinal client_final = conversation.final_message;
  client_final.message = "r=" + client_final.combined_nonce + ",p=" + client_final.proof;
  CheckClientFinalRejected(conversation, client_final, false, "no channel binding attribute");
}

TEST_CASE("SCRAM rejects a client final message whose proof is the first attribute", "[scram]") {
  Conversation conversation;
  ClientFinal client_final = conversation.final_message;
  client_final.message = "p=" + client_final.proof + ",c=" + client_final.channel_binding +
                         ",r=" + client_final.combined_nonce;
  CheckClientFinalRejected(conversation, client_final, false, "not the last attribute");
}

TEST_CASE("SCRAM accepts an unknown non-mandatory client extension", "[scram]") {
  CheckClientFirst("n,,n=alice,r=clientnonce,x=1", std::nullopt);
}

TEST_CASE("SCRAM accepts a UTF-8 user name in the client first message", "[scram]") {
  CheckClientFirst("n,,n=\xe5\xbc\xa0\xe4\xb8\x89,r=clientnonce", std::nullopt);
}

TEST_CASE("SCRAM rejects an attribute value that carries a NUL byte", "[scram]") {
  std::string client_first = "n,,n=alice,r=abc";
  client_first.push_back('\0');
  client_first += "def";
  CheckClientFirst(client_first, "malformed attribute");
}

TEST_CASE("ConstantTimeEquals matches equal values and rejects different ones", "[scram]") {
  CHECK(ConstantTimeEquals("proof", "proof"));
  CHECK_FALSE(ConstantTimeEquals("proof", "pro0f"));
  CHECK_FALSE(ConstantTimeEquals("proof", "proofs"));
  CHECK(ConstantTimeEquals("", ""));
}

TEST_CASE("a SCRAM verifier parses and checks its password", "[scram]") {
  constexpr std::string_view vector =
      "SCRAM-SHA-256$4096:MDEyMzQ1Njc4OWFiY2RlZg==$"
      "tSgetjYW5SQlNzIxJAKMryuDGH8Snw5oWcj1eOW0ZyI=:"
      "bbZ1dJMgYYaKKR1fU1oGHkWJzi9OQY4yU8Fuksa1t70=";
  ScramVerifier verifier;
  REQUIRE(ParseScramVerifier(vector, verifier));
  CHECK((verifier.iterations == 4096));
  CHECK((verifier.salt == "0123456789abcdef"));
  CHECK((verifier.stored_key.size() == 32));
  CHECK((verifier.server_key.size() == 32));
  CHECK(VerifyScramPassword(vector, "correct horse"));
  CHECK_FALSE(VerifyScramPassword(vector, "wrong horse"));
}

TEST_CASE("a generated SCRAM verifier carries a fresh salt and verifies", "[scram]") {
  const std::string verifier = GenerateScramVerifier("secret");
  CHECK((verifier.starts_with("SCRAM-SHA-256$4096:")));
  ScramVerifier parsed;
  REQUIRE(ParseScramVerifier(verifier, parsed));
  CHECK((parsed.salt.size() == 16));
  CHECK(VerifyScramPassword(verifier, "secret"));
  CHECK_FALSE(VerifyScramPassword(verifier, "other"));
  CHECK((GenerateScramVerifier("secret") != verifier));
}

TEST_CASE("a malformed SCRAM verifier is rejected", "[scram]") {
  ScramVerifier verifier;
  constexpr std::string_view valid =
      "SCRAM-SHA-256$4096:MDEyMzQ1Njc4OWFiY2RlZg==$"
      "tSgetjYW5SQlNzIxJAKMryuDGH8Snw5oWcj1eOW0ZyI=:"
      "bbZ1dJMgYYaKKR1fU1oGHkWJzi9OQY4yU8Fuksa1t70=";
  CHECK_FALSE(ParseScramVerifier("", verifier));
  CHECK_FALSE(ParseScramVerifier("SCRAM-SHA-1$4096:Zm9v$Zm9v:Zm9v", verifier));
  CHECK_FALSE(ParseScramVerifier("SCRAM-SHA-256$0:Zm9v$Zm9v:Zm9v", verifier));
  CHECK_FALSE(ParseScramVerifier("SCRAM-SHA-256$abc:Zm9v$Zm9v:Zm9v", verifier));
  CHECK_FALSE(ParseScramVerifier("SCRAM-SHA-256$4096:Zm9v$Zm9v", verifier));
  CHECK_FALSE(ParseScramVerifier("SCRAM-SHA-256$4096:Zm9v$Zm9v:Zm9v:Zm9v", verifier));
  CHECK_FALSE(ParseScramVerifier("SCRAM-SHA-256$4096:$Zm9v:Zm9v", verifier));
  CHECK_FALSE(ParseScramVerifier("SCRAM-SHA-256$4096:notbase64!$Zm9v:Zm9v", verifier));
  CHECK(ParseScramVerifier(valid, verifier));
  std::string const truncated(valid.substr(0, valid.size() - 4));
  CHECK_FALSE(ParseScramVerifier(truncated, verifier));
  CHECK_FALSE(VerifyScramPassword("not-a-verifier", "secret"));
}

TEST_CASE("SCRAM authenticates from a stored verifier without the plaintext password", "[scram]") {
  constexpr std::string_view vector =
      "SCRAM-SHA-256$4096:MDEyMzQ1Njc4OWFiY2RlZg==$"
      "tSgetjYW5SQlNzIxJAKMryuDGH8Snw5oWcj1eOW0ZyI=:"
      "bbZ1dJMgYYaKKR1fU1oGHkWJzi9OQY4yU8Fuksa1t70=";
  ScramVerifier verifier;
  REQUIRE(ParseScramVerifier(vector, verifier));
  ScramServer server("alice", verifier);
  constexpr std::string_view client_first_bare = "n=alice,r=clientnonce0123456789";
  std::string client_first("n,,");
  client_first.append(client_first_bare);
  std::string error;
  const std::string server_first = server.HandleClientFirst(client_first, error);
  REQUIRE_FALSE(server_first.empty());
  CHECK(error.empty());
  const ClientFinal client_final =
      BuildClientFinal(client_first_bare, server_first, "correct horse");
  std::string server_final;
  bool credentials = true;
  REQUIRE(server.HandleClientFinal(client_final.message, server_final, error, credentials));
  CHECK_FALSE(credentials);
  CHECK((server_final == client_final.expected_server_final));
}
