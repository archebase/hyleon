#ifndef HYLEON_PHYSICAL_AI_WHITESPACE_HPP
#define HYLEON_PHYSICAL_AI_WHITESPACE_HPP

#include <cstddef>
#include <string>
#include <string_view>

#include "pgwire/whitespace.hpp"

namespace hyleon::physical_ai {

using hyleon::pgwire::TrimSpace;
using hyleon::pgwire::TrimSpaceCopy;
using hyleon::pgwire::TrimSpaceInPlace;

inline bool IsAsciiSpace(char c) {
  return hyleon::pgwire::IsAsciiSpace(c);
}

}

#endif
