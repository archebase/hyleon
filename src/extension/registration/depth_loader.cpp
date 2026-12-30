#include "depth_loader.hpp"
#include "duckdb/hyleon/extension/scalar_function_factory.hpp"

#include "duckdb/hyleon/functions/depth/depth_image.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::functions::depth {}
using namespace duckdb::hyleon::functions::depth;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::extension::registration {

namespace {

template <DepthCodec Codec>
void DepthCompressImageScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                              Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto compressed = CompressDepthImage(Codec, duckdb::hyleon::types::ReadImage(args, 0, row));
    duckdb::hyleon::types::WriteBlob(result, row, compressed.data(), compressed.size());
  });
}

template <DepthCodec Codec>
void DepthDecompressImageScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                                Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto image = DecompressDepthImage(Codec, duckdb::hyleon::types::ReadString(args, 0, row));
    duckdb::hyleon::types::WriteImage(result, row, image);
  });
}

void RegisterDepthFunctions(ExtensionLoader& loader) {
  const auto image_args = vector<LogicalType>{duckdb::hyleon::types::ImageType()};
  const auto image_type = duckdb::hyleon::types::ImageType();
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "depth_compress_rvl", image_args, LogicalType::BLOB,
      DepthCompressImageScalar<DepthCodec::RVL>));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "depth_compress_png", image_args, LogicalType::BLOB,
      DepthCompressImageScalar<DepthCodec::PNG>));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "depth_compress_ffv1", image_args, LogicalType::BLOB,
      DepthCompressImageScalar<DepthCodec::FFV1>));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "depth_decompress_rvl", {LogicalType::BLOB}, image_type,
      DepthDecompressImageScalar<DepthCodec::RVL>));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "depth_decompress_png", {LogicalType::BLOB}, image_type,
      DepthDecompressImageScalar<DepthCodec::PNG>));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "depth_decompress_ffv1", {LogicalType::BLOB}, image_type,
      DepthDecompressImageScalar<DepthCodec::FFV1>));
}

}

void RegisterDepth(ExtensionLoader& loader) {
  RegisterDepthFunctions(loader);
}

}
