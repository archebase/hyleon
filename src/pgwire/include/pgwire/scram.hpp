#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hyleon::pgwire {

bool ConstantTimeEquals(std::string_view left, std::string_view right);

class ScramServer {
public:
  ScramServer(std::string_view user, std::string_view password);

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
  std::vector<uint8_t> salted_password_;
};

int ScramIterations();

}
