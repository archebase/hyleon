#include "hyleon/pgwire/md5.hpp"
#include <array>
#include <cstdint>
#include <duckdb/common/typedefs.hpp>
#include <string>
#include <string_view>

#include "duckdb/common/crypto/md5.hpp"

namespace hyleon::pgwire {

namespace {

std::string Md5Hex(std::string_view data) {
  duckdb::MD5Context context;
  context.Add(duckdb::const_data_ptr_cast(data.data()), static_cast<duckdb::idx_t>(data.size()));
  return context.FinishHex();
}

}

std::string Md5PasswordResponse(std::string_view user, std::string_view password,
                                const std::array<uint8_t, 4>& salt) {
  std::string const inner = Md5Hex(std::string(password) + std::string(user));
  std::string salted(inner);
  salted.append(duckdb::const_char_ptr_cast(salt.data()), salt.size());
  return "md5" + Md5Hex(salted);
}

}
