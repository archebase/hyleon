#include "duckdb/hyleon/storage/lance/dataset/http_byte_count.hpp"
#include <cstdint>

#include "hyleon/common/text/numeric_text.hpp"
namespace duckdb::hyleon::storage::lance::dataset {}
using namespace duckdb::hyleon::storage::lance::dataset;
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::text;

namespace duckdb::hyleon::storage::lance::dataset {

bool TryParseHttpByteCount(const string& text, uint64_t& out) {
  uint64_t value = 0;
  if (!::hyleon::common::text::ParseDecimalInteger(text, value)) {
    return false;
  }
  out = value;
  return true;
}

}
