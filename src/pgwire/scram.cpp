#include "hyleon/pgwire/scram.hpp"

#include "duckdb/common/typedefs.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hyleon/common/text/ascii_case.hpp"
#include "hyleon/common/text/base64.hpp"
using namespace ::hyleon::common::text;

namespace hyleon::pgwire {

bool ConstantTimeEquals(std::string_view left, std::string_view right) {
  if (left.size() != right.size()) {
    return false;
  }
  return CRYPTO_memcmp(left.data(), right.data(), left.size()) == 0;
}

namespace {

constexpr std::string_view kVerifierPrefix = "SCRAM-SHA-256$";
constexpr int kIterations = 4096;
constexpr size_t kSaltSize = 16;
constexpr size_t kNonceSize = 18;
constexpr size_t kKeySize = 32;
constexpr std::string_view kClientKeyLabel = "Client Key";
constexpr std::string_view kServerKeyLabel = "Server Key";

using Attributes = std::map<char, std::string>;

std::vector<uint8_t> RandomBytes(size_t size) {
  std::vector<uint8_t> bytes(size);
  if (RAND_bytes(bytes.data(), static_cast<int>(size)) != 1) {
    throw std::runtime_error("could not generate random bytes for SCRAM");
  }
  return bytes;
}

std::string_view AsStringView(const std::vector<uint8_t>& bytes) {
  return {duckdb::const_char_ptr_cast(bytes.data()), bytes.size()};
}

std::vector<uint8_t> BytesOf(std::string_view text) {
  std::vector<uint8_t> bytes;
  bytes.reserve(text.size());
  for (const char character : text) {
    bytes.push_back(static_cast<uint8_t>(static_cast<unsigned char>(character)));
  }
  return bytes;
}

std::vector<uint8_t> Sha256(std::string_view data) {
  std::vector<uint8_t> digest(EVP_MAX_MD_SIZE);
  unsigned int size = 0;
  if (EVP_Digest(data.data(), data.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1) {
    throw std::runtime_error("could not compute the SHA-256 digest for SCRAM");
  }
  digest.resize(size);
  return digest;
}

std::vector<uint8_t> HmacSha256(std::string_view key, std::string_view data) {
  std::vector<uint8_t> mac(EVP_MAX_MD_SIZE);
  unsigned int size = 0;
  if (HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
           duckdb::const_uchar_ptr_cast(data.data()), data.size(), mac.data(), &size) == nullptr) {
    throw std::runtime_error("could not compute the HMAC for SCRAM");
  }
  mac.resize(size);
  return mac;
}

std::vector<uint8_t> Pbkdf2Sha256(std::string_view password, std::string_view salt,
                                  int iterations) {
  std::vector<uint8_t> key(32);
  if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                        duckdb::const_uchar_ptr_cast(salt.data()), static_cast<int>(salt.size()),
                        iterations, EVP_sha256(), static_cast<int>(key.size()), key.data()) != 1) {
    throw std::runtime_error("could not derive the SCRAM key");
  }
  return key;
}

void DeriveKeys(std::string_view password, std::string_view salt, int iterations,
                std::vector<uint8_t>& stored_key, std::vector<uint8_t>& server_key) {
  const std::vector<uint8_t> salted_password = Pbkdf2Sha256(password, salt, iterations);
  const std::vector<uint8_t> client_key =
      HmacSha256(AsStringView(salted_password), kClientKeyLabel);
  stored_key = Sha256(AsStringView(client_key));
  server_key = HmacSha256(AsStringView(salted_password), kServerKeyLabel);
}

bool ParsePositiveInt(std::string_view text, int& value) {
  if (text.empty()) {
    return false;
  }
  int parsed = 0;
  for (const char character : text) {
    if (character < '0' || character > '9') {
      return false;
    }
    if (parsed > (std::numeric_limits<int>::max() - (character - '0')) / 10) {
      return false;
    }
    parsed = parsed * 10 + (character - '0');
  }
  if (parsed <= 0) {
    return false;
  }
  value = parsed;
  return true;
}

bool IsAttributeName(char name) {
  return IsAsciiLetter(name);
}

bool IsAttributeValue(std::string_view value) {
  return std::ranges::all_of(value, [](char character) { return character != '\0'; });
}

bool ParseAttributes(std::string_view message, Attributes& attributes, std::string& error) {
  if (message.empty()) {
    error = "SCRAM message is empty";
    return false;
  }
  size_t pos = 0;
  while (pos <= message.size()) {
    const size_t end = message.find(',', pos);
    const std::string_view field =
        message.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
    if (field.size() < 2 || field[1] != '=' || !IsAttributeName(field[0]) ||
        !IsAttributeValue(field.substr(2))) {
      error = "SCRAM message has a malformed attribute";
      return false;
    }
    const char name = field[0];
    if (attributes.contains(name)) {
      error = std::string("SCRAM message repeats the '") + name + "' attribute";
      return false;
    }
    if (name == 'm') {
      error = "SCRAM client requested a mandatory extension the server does not support";
      return false;
    }
    attributes.emplace(name, std::string(field.substr(2)));
    if (end == std::string_view::npos) {
      break;
    }
    pos = end + 1;
  }
  return true;
}

}

bool ParseScramVerifier(std::string_view text, ScramVerifier& verifier) {
  if (!text.starts_with(kVerifierPrefix)) {
    return false;
  }
  text.remove_prefix(kVerifierPrefix.size());
  const size_t separator = text.find('$');
  if (separator == std::string_view::npos ||
      text.find('$', separator + 1) != std::string_view::npos) {
    return false;
  }
  const std::string_view parameters = text.substr(0, separator);
  const std::string_view keys = text.substr(separator + 1);
  const size_t parameter_colon = parameters.find(':');
  if (parameter_colon == std::string_view::npos ||
      parameters.find(':', parameter_colon + 1) != std::string_view::npos) {
    return false;
  }
  const size_t key_colon = keys.find(':');
  if (key_colon == std::string_view::npos ||
      keys.find(':', key_colon + 1) != std::string_view::npos) {
    return false;
  }
  int iterations = 0;
  if (!ParsePositiveInt(parameters.substr(0, parameter_colon), iterations)) {
    return false;
  }
  const std::string_view salt_text = parameters.substr(parameter_colon + 1);
  if (salt_text.empty()) {
    return false;
  }
  ScramVerifier parsed;
  parsed.iterations = iterations;
  if (!Base64Decode(salt_text, parsed.salt) || parsed.salt.empty()) {
    return false;
  }
  if (!Base64Decode(keys.substr(0, key_colon), parsed.stored_key) ||
      parsed.stored_key.size() != kKeySize) {
    return false;
  }
  if (!Base64Decode(keys.substr(key_colon + 1), parsed.server_key) ||
      parsed.server_key.size() != kKeySize) {
    return false;
  }
  verifier = std::move(parsed);
  return true;
}

std::string GenerateScramVerifier(std::string_view password) {
  const std::vector<uint8_t> salt = RandomBytes(kSaltSize);
  const std::string_view salt_text = AsStringView(salt);
  std::vector<uint8_t> stored_key;
  std::vector<uint8_t> server_key;
  DeriveKeys(password, salt_text, kIterations, stored_key, server_key);
  return std::string(kVerifierPrefix) + std::to_string(kIterations) + ":" + Base64Encode(salt) +
         "$" + Base64Encode(stored_key) + ":" + Base64Encode(server_key);
}

bool VerifyScramPassword(std::string_view verifier, std::string_view password) {
  ScramVerifier parsed;
  if (!ParseScramVerifier(verifier, parsed)) {
    return false;
  }
  std::vector<uint8_t> stored_key;
  std::vector<uint8_t> server_key;
  DeriveKeys(password, parsed.salt, parsed.iterations, stored_key, server_key);
  return ConstantTimeEquals(AsStringView(stored_key), AsStringView(BytesOf(parsed.stored_key)));
}

ScramServer::ScramServer(std::string_view user, std::string_view password)
    : user_(user), salt_(RandomBytes(kSaltSize)), iterations_(kIterations) {
  DeriveKeys(password, AsStringView(salt_), iterations_, stored_key_, server_key_);
}

ScramServer::ScramServer(std::string_view user, const ScramVerifier& verifier)
    : user_(user),
      salt_(BytesOf(verifier.salt)),
      iterations_(verifier.iterations),
      stored_key_(BytesOf(verifier.stored_key)),
      server_key_(BytesOf(verifier.server_key)) {}

int ScramIterations() {
  return kIterations;
}

std::string ScramServer::HandleClientFirst(std::string_view client_first, std::string& error) {
  const std::string_view header = client_first.substr(0, std::min<size_t>(3, client_first.size()));
  if (header != "n,," && header != "y,,") {
    error = "SCRAM client first message has an unsupported GS2 header";
    return {};
  }
  Attributes attributes;
  if (!ParseAttributes(client_first.substr(3), attributes, error)) {
    return {};
  }
  const auto client_nonce = attributes.find('r');
  if (client_nonce == attributes.end() || client_nonce->second.empty()) {
    error = "SCRAM client first message has no nonce";
    return {};
  }
  gs2_header_.assign(header);
  client_first_bare_.assign(client_first.substr(3));
  server_nonce_ = client_nonce->second + Base64Encode(RandomBytes(kNonceSize));
  server_first_ =
      "r=" + server_nonce_ + ",s=" + Base64Encode(salt_) + ",i=" + std::to_string(iterations_);
  return server_first_;
}

bool ScramServer::HandleClientFinal(std::string_view client_final, std::string& server_final,
                                    std::string& error, bool& credentials) {
  credentials = false;
  Attributes attributes;
  if (!ParseAttributes(client_final, attributes, error)) {
    return false;
  }
  const auto client_nonce = attributes.find('r');
  if (client_nonce == attributes.end()) {
    error = "SCRAM client final message has no nonce attribute";
    return false;
  }
  const auto channel_binding_attribute = attributes.find('c');
  if (channel_binding_attribute == attributes.end()) {
    error = "SCRAM client final message has no channel binding attribute";
    return false;
  }
  const auto proof_attribute = attributes.find('p');
  if (proof_attribute == attributes.end()) {
    error = "SCRAM client final message has no proof attribute";
    return false;
  }
  if (!ConstantTimeEquals(client_nonce->second, server_nonce_)) {
    error = "SCRAM nonce does not match the one the server sent";
    return false;
  }
  const std::string channel_binding = Base64Encode(gs2_header_);
  if (!ConstantTimeEquals(channel_binding_attribute->second, channel_binding)) {
    error = "SCRAM channel binding does not match the one the client first sent";
    return false;
  }
  const size_t proof_at = client_final.rfind(",p=");
  if (proof_at == std::string_view::npos ||
      client_final.find(',', proof_at + 1) != std::string_view::npos) {
    error = "SCRAM proof is not the last attribute of the client final message";
    return false;
  }
  std::string proof;
  if (!Base64Decode(proof_attribute->second, proof)) {
    error = "SCRAM proof is not valid base64";
    return false;
  }
  const std::string auth_message = client_first_bare_ + "," + server_first_ + "," +
                                   std::string(client_final.substr(0, proof_at));

  const std::vector<uint8_t> client_signature = HmacSha256(AsStringView(stored_key_), auth_message);
  if (proof.size() != client_signature.size()) {
    credentials = true;
    error = "password authentication failed for user \"" + user_ + "\"";
    return false;
  }
  std::string recovered(proof.size(), '\0');
  for (size_t i = 0; i < recovered.size(); i++) {
    recovered[i] = static_cast<char>(static_cast<uint8_t>(proof[i]) ^ client_signature[i]);
  }
  const std::vector<uint8_t> recovered_key = Sha256(recovered);
  if (!ConstantTimeEquals(AsStringView(recovered_key), AsStringView(stored_key_))) {
    credentials = true;
    error = "password authentication failed for user \"" + user_ + "\"";
    return false;
  }

  server_final = "v=" + Base64Encode(HmacSha256(AsStringView(server_key_), auth_message));
  return true;
}

}
