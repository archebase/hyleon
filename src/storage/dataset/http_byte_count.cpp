#include "hyleon/storage/dataset/http_byte_count.hpp"
#include <cstdint>

#include "hyleon/common/text/numeric_text.hpp"
using namespace ::duckdb;
namespace hyleon::storage {}
using namespace hyleon::storage;
using namespace hyleon::storage;
using namespace ::hyleon::common;

namespace hyleon::storage {

bool TryParseHttpByteCount(const string& text, uint64_t& out) {
  uint64_t value = 0;
  if (!::hyleon::common::ParseDecimalInteger(text, value)) {
    return false;
  }
  out = value;
  return true;
}

}
