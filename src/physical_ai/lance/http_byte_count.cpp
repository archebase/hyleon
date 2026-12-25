#include <cstdint>
#include "lance_http_byte_count.hpp"

#include "pgwire/numeric_text.hpp"

namespace duckdb {

bool TryParseHttpByteCount(const string& text, uint64_t& out) {
  uint64_t value = 0;
  if (!hyleon::pgwire::ParseDecimalInteger(text, value)) {
    return false;
  }
  out = value;
  return true;
}

}
