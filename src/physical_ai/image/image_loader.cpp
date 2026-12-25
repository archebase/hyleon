#include "image_loader.hpp"
#include <cstdint>
#include "resize_options.hpp"
#include "scalar_function_factory.hpp"

#include "image_decode.hpp"
#include "physical_ai_types.hpp"

#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

namespace {

void ImagePixelsScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  physical_ai::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    auto image = physical_ai::ReadImage(args, 0, row);
    auto plane = physical_ai::DecodeImageToPlane(image, physical_ai::ReadString(args, 1, row));
    physical_ai::WriteBlob(result, row, plane.data(), plane.size());
  });
}

void ImageResizeScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  physical_ai::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    int32_t quality = 0;
    if (args.ColumnCount() > 2 && !physical_ai::RowIsNull(args, 2, row)) {
      quality = physical_ai::ReadInteger(args, 2, row);
    }
    const auto max_dim = physical_ai::ReadBigInt(args, 1, row);
    const physical_ai::ResizeOptions options{max_dim, quality};
    auto resized = physical_ai::ResizeEncodedImage(physical_ai::ReadString(args, 0, row), options);
    physical_ai::WriteBlob(result, row, resized.data(), resized.size());
  });
}

}

void LoadImage(ExtensionLoader& loader) {
  ScalarFunctionSet functions("image_pixels");
  functions.AddFunction(physical_ai::MakeScalarFunction(
      "image_pixels", {physical_ai::ImageType(), LogicalType::VARCHAR}, LogicalType::BLOB,
      ImagePixelsScalar));
  loader.RegisterFunction(functions);

  ScalarFunctionSet resize("image_resize");
  resize.AddFunction(physical_ai::MakeScalarFunction("image_resize",
                                                     {LogicalType::BLOB, LogicalType::INTEGER},
                                                     LogicalType::BLOB, ImageResizeScalar));
  resize.AddFunction(physical_ai::MakeScalarFunction(
      "image_resize", {LogicalType::BLOB, LogicalType::INTEGER, LogicalType::INTEGER},
      LogicalType::BLOB, ImageResizeScalar));
  loader.RegisterFunction(resize);
}

}
