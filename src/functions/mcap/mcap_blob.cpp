#include "duckdb/hyleon/functions/mcap/mcap_blob.hpp"
#include "duckdb/hyleon/extension/scalar_function_factory.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::functions::mcap {
namespace {

void BlobSlice(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  const auto count = args.size();
  UnifiedVectorFormat data_format;
  UnifiedVectorFormat offset_format;
  UnifiedVectorFormat length_format;
  args.data[0].ToUnifiedFormat(data_format);
  args.data[1].ToUnifiedFormat(offset_format);
  args.data[2].ToUnifiedFormat(length_format);
  const std::span<const string_t> data_values(UnifiedVectorFormat::GetData<string_t>(data_format),
                                              static_cast<size_t>(count));
  const std::span<const int64_t> offset_values(UnifiedVectorFormat::GetData<int64_t>(offset_format),
                                               static_cast<size_t>(count));
  const std::span<const int64_t> length_values(UnifiedVectorFormat::GetData<int64_t>(length_format),
                                               static_cast<size_t>(count));
  for (idx_t index = 0; index < count; index++) {
    const auto data_index = data_format.sel->get_index(index);
    const auto offset_index = offset_format.sel->get_index(index);
    const auto length_index = length_format.sel->get_index(index);
    if (!data_format.validity.RowIsValid(data_index) ||
        !offset_format.validity.RowIsValid(offset_index) ||
        !length_format.validity.RowIsValid(length_index)) {
      duckdb::hyleon::types::SetRowNull(result, index);
      continue;
    }
    const auto& data = data_values[data_index];
    const auto offset = offset_values[offset_index];
    const auto length = length_values[length_index];
    if (offset < 0 || length < 0 || static_cast<uint64_t>(offset) > data.GetSize()) {
      throw InvalidInputException(
          "blob_slice: offset %lld or length %lld does not fit a blob of "
          "%llu bytes",
          offset, length, data.GetSize());
    }
    const auto available = data.GetSize() - static_cast<uint64_t>(offset);
    const auto take = std::min<uint64_t>(static_cast<uint64_t>(length), available);
    const std::span<const char> blob(data.GetData(), data.GetSize());
    const auto* bytes = blob.subspan(static_cast<size_t>(offset)).data();
    WriteBlob(result, index, bytes, take);
  }
}

}

void RegisterMcapBlobFunctions(ExtensionLoader& loader) {
  loader.RegisterFunction(MakeScalarFunction(
      "blob_slice", {LogicalType::BLOB, LogicalType::BIGINT, LogicalType::BIGINT},
      LogicalType::BLOB, BlobSlice));
}

}
