#include "image_loader.hpp"
#include <cstdint>
#include "duckdb/hyleon/extension/scalar_function_factory.hpp"
#include "duckdb/hyleon/media/resize_options.hpp"

#include "duckdb/hyleon/functions/image/image_decode.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::functions::image {}
using namespace duckdb::hyleon::functions::image;
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::extension::registration {

namespace {

void ImagePixelsScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    auto image = duckdb::hyleon::types::ReadImage(args, 0, row);
    auto plane = duckdb::hyleon::functions::image::DecodeImageToPlane(
        image, duckdb::hyleon::types::ReadString(args, 1, row));
    duckdb::hyleon::types::WriteBlob(result, row, plane.data(), plane.size());
  });
}

void ImageResizeScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    int32_t quality = 0;
    if (args.ColumnCount() > 2 && !duckdb::hyleon::types::RowIsNull(args, 2, row)) {
      quality = duckdb::hyleon::types::ReadInteger(args, 2, row);
    }
    const auto max_dim = duckdb::hyleon::types::ReadBigInt(args, 1, row);
    const duckdb::hyleon::media::ResizeOptions options{max_dim, quality};
    auto resized = duckdb::hyleon::functions::image::ResizeEncodedImage(
        duckdb::hyleon::types::ReadString(args, 0, row), options);
    duckdb::hyleon::types::WriteBlob(result, row, resized.data(), resized.size());
  });
}

}

void RegisterImage(ExtensionLoader& loader) {
  ScalarFunctionSet functions("image_pixels");
  functions.AddFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "image_pixels", {duckdb::hyleon::types::ImageType(), LogicalType::VARCHAR}, LogicalType::BLOB,
      ImagePixelsScalar));
  loader.RegisterFunction(functions);

  ScalarFunctionSet resize("image_resize");
  resize.AddFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "image_resize", {LogicalType::BLOB, LogicalType::INTEGER}, LogicalType::BLOB,
      ImageResizeScalar));
  resize.AddFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "image_resize", {LogicalType::BLOB, LogicalType::INTEGER, LogicalType::INTEGER},
      LogicalType::BLOB, ImageResizeScalar));
  loader.RegisterFunction(resize);
}

}
