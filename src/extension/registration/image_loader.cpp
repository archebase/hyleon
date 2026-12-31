#include "image_loader.hpp"
#include <cstdint>
#include "hyleon/extension/scalar_function_factory.hpp"
#include "hyleon/media/resize_options.hpp"

#include "hyleon/sql/functions/image_decode.hpp"
#include "hyleon/types/hyleon_types.hpp"

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
using namespace ::duckdb;
namespace hyleon::extension {}
using namespace hyleon::extension;
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::media {}
using namespace hyleon::media;
namespace hyleon::types {}
using namespace hyleon::types;

namespace hyleon::extension {

namespace {

void ImagePixelsScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    auto image = hyleon::types::ReadImage(args, 0, row);
    auto plane = hyleon::sql::DecodeImageToPlane(
        image, hyleon::types::ReadString(args, 1, row));
    hyleon::types::WriteBlob(result, row, plane.data(), plane.size());
  });
}

void ImageResizeScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    int32_t quality = 0;
    if (args.ColumnCount() > 2 && !hyleon::types::RowIsNull(args, 2, row)) {
      quality = hyleon::types::ReadInteger(args, 2, row);
    }
    const auto max_dim = hyleon::types::ReadBigInt(args, 1, row);
    const hyleon::media::ResizeOptions options{max_dim, quality};
    auto resized = hyleon::sql::ResizeEncodedImage(
        hyleon::types::ReadString(args, 0, row), options);
    hyleon::types::WriteBlob(result, row, resized.data(), resized.size());
  });
}

}

void RegisterImage(ExtensionLoader& loader) {
  ScalarFunctionSet functions("image_pixels");
  functions.AddFunction(hyleon::extension::MakeScalarFunction(
      "image_pixels", {hyleon::types::ImageType(), LogicalType::VARCHAR}, LogicalType::BLOB,
      ImagePixelsScalar));
  loader.RegisterFunction(functions);

  ScalarFunctionSet resize("image_resize");
  resize.AddFunction(hyleon::extension::MakeScalarFunction(
      "image_resize", {LogicalType::BLOB, LogicalType::INTEGER}, LogicalType::BLOB,
      ImageResizeScalar));
  resize.AddFunction(hyleon::extension::MakeScalarFunction(
      "image_resize", {LogicalType::BLOB, LogicalType::INTEGER, LogicalType::INTEGER},
      LogicalType::BLOB, ImageResizeScalar));
  loader.RegisterFunction(resize);
}

}
