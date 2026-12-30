#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace hyleon::pgwire {

std::string Md5PasswordResponse(std::string_view user, std::string_view password,
                                const std::array<uint8_t, 4>& salt);

}
