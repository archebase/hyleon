#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hyleon::pgwire {

bool ConstantTimeEquals(std::string_view left, std::string_view right);

struct ScramVerifier {
  int iterations = 0;
  std::string salt;
  std::string stored_key;
  std::string server_key;
};

bool ParseScramVerifier(std::string_view text, ScramVerifier& verifier);
std::string GenerateScramVerifier(std::string_view password);
bool VerifyScramPassword(std::string_view verifier, std::string_view password);

class ScramServer {
public:
  ScramServer(std::string_view user, std::string_view password);
  ScramServer(std::string_view user, const ScramVerifier& verifier);

  std::string HandleClientFirst(std::string_view client_first, std::string& error);

  bool HandleClientFinal(std::string_view client_final, std::string& server_final,
                         std::string& error, bool& credentials);

private:
  std::string user_;
  std::string gs2_header_;
  std::string client_first_bare_;
  std::string server_first_;
  std::string server_nonce_;
  std::vector<uint8_t> salt_;
  int iterations_ = 0;
  std::vector<uint8_t> stored_key_;
  std::vector<uint8_t> server_key_;
};

int ScramIterations();

}
