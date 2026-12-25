#pragma once

#include <cerrno>
#include <string>
#include <system_error>

namespace hyleon::pgwire {

inline std::string ErrnoText(int error) {
  return std::error_code(error, std::generic_category()).message();
}

inline std::string ErrnoText() {
  return ErrnoText(errno);
}

}
