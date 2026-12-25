#include "depth_loader.hpp"
#include "scalar_function_factory.hpp"

#include "depth_image.hpp"
#include "physical_ai_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

namespace {

template <DepthCodec Codec>
void DepthCompressImageScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                              Vector& result) {
  physical_ai::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto compressed = CompressDepthImage(Codec, physical_ai::ReadImage(args, 0, row));
    physical_ai::WriteBlob(result, row, compressed.data(), compressed.size());
  });
}

template <DepthCodec Codec>
void DepthDecompressImageScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                                Vector& result) {
  physical_ai::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto image = DecompressDepthImage(Codec, physical_ai::ReadString(args, 0, row));
    physical_ai::WriteImage(result, row, image);
  });
}

void RegisterDepthFunctions(ExtensionLoader& loader) {
  const auto image_args = vector<LogicalType>{physical_ai::ImageType()};
  const auto image_type = physical_ai::ImageType();
  loader.RegisterFunction(
      physical_ai::MakeScalarFunction("depth_compress_rvl", image_args, LogicalType::BLOB,
                                      DepthCompressImageScalar<DepthCodec::RVL>));
  loader.RegisterFunction(
      physical_ai::MakeScalarFunction("depth_compress_png", image_args, LogicalType::BLOB,
                                      DepthCompressImageScalar<DepthCodec::PNG>));
  loader.RegisterFunction(
      physical_ai::MakeScalarFunction("depth_compress_ffv1", image_args, LogicalType::BLOB,
                                      DepthCompressImageScalar<DepthCodec::FFV1>));
  loader.RegisterFunction(
      physical_ai::MakeScalarFunction("depth_decompress_rvl", {LogicalType::BLOB}, image_type,
                                      DepthDecompressImageScalar<DepthCodec::RVL>));
  loader.RegisterFunction(
      physical_ai::MakeScalarFunction("depth_decompress_png", {LogicalType::BLOB}, image_type,
                                      DepthDecompressImageScalar<DepthCodec::PNG>));
  loader.RegisterFunction(
      physical_ai::MakeScalarFunction("depth_decompress_ffv1", {LogicalType::BLOB}, image_type,
                                      DepthDecompressImageScalar<DepthCodec::FFV1>));
}

}

void LoadDepth(ExtensionLoader& loader) {
  RegisterDepthFunctions(loader);
}

}
