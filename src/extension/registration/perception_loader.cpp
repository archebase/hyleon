#include "perception_loader.hpp"
#include "duckdb/hyleon/extension/scalar_function_factory.hpp"

#include "duckdb/hyleon/functions/perception/blob_codec.hpp"
#include "duckdb/hyleon/functions/perception/reproject_3d.hpp"
#include "duckdb/hyleon/functions/perception/stamp_sync.hpp"

#include "duckdb/hyleon/functions/perception/perception_math.hpp"
#include "duckdb/hyleon/types/hyleon_types.hpp"

#include <cstdint>
#include <span>
#include <utility>

#include "duckdb.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
namespace duckdb::hyleon::extension {}
using namespace duckdb::hyleon::extension;
namespace duckdb::hyleon::functions::perception {}
using namespace duckdb::hyleon::functions::perception;
namespace duckdb::hyleon::types {}
using namespace duckdb::hyleon::types;

namespace duckdb::hyleon::extension::registration {
namespace {

LogicalType DepthValidStatsType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("valid_ratio", LogicalType::DOUBLE);
  fields.emplace_back("zero_ratio", LogicalType::DOUBLE);
  fields.emplace_back("edge_density", LogicalType::DOUBLE);
  return LogicalType::STRUCT(std::move(fields));
}

void DepthFromDisparityScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                              Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    auto depth = duckdb::hyleon::functions::perception::DepthFromDisparity(
        duckdb::hyleon::types::ReadImage(args, 0, row),
        duckdb::hyleon::types::ReadDouble(args, 1, row),
        duckdb::hyleon::types::ReadDouble(args, 2, row));
    duckdb::hyleon::types::WriteImage(result, row, depth);
  });
}

void DepthValidStatsScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                           Vector& result) {
  auto& children = StructVector::GetEntries(result);
  const std::span<double> valid_ratio(FlatVector::GetDataMutable<double>(children[0]), args.size());
  const std::span<double> zero_ratio(FlatVector::GetDataMutable<double>(children[1]), args.size());
  const std::span<double> edge_density(FlatVector::GetDataMutable<double>(children[2]),
                                       args.size());
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    const auto stats = duckdb::hyleon::functions::perception::DepthValidStats(
        duckdb::hyleon::types::ReadImage(args, 0, row),
        duckdb::hyleon::types::ReadBigInt(args, 1, row),
        duckdb::hyleon::types::ReadBigInt(args, 2, row));
    valid_ratio[row] = stats.valid_ratio;
    zero_ratio[row] = stats.zero_ratio;
    edge_density[row] = stats.edge_density;
  });
}

void CameraReprojectionErrorScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                                   Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    const auto error = duckdb::hyleon::functions::perception::CameraReprojectionError(
        duckdb::hyleon::types::ReadDoubleList(args.data[0], row, "kp2d"),
        duckdb::hyleon::types::ReadDoubleList(args.data[1], row, "kp3d"),
        duckdb::hyleon::types::ReadCameraInfo(args, 2, row));
    std::span<double>(FlatVector::GetDataMutable<double>(result), args.size())[row] = error;
  });
}

void ZstdCompressScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    auto compressed = duckdb::hyleon::functions::perception::ZstdCompress(
        duckdb::hyleon::types::ReadBlob(args, 0, row, "data"),
        duckdb::hyleon::types::ReadInteger(args, 1, row));
    duckdb::hyleon::types::WriteBlob(result, row, compressed.data(), compressed.size());
  });
}

void ZstdDecompressScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                          Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto decompressed = duckdb::hyleon::functions::perception::ZstdDecompress(
        duckdb::hyleon::types::ReadBlob(args, 0, row, "data"));
    duckdb::hyleon::types::WriteBlob(result, row, decompressed.data(), decompressed.size());
  });
}

LogicalType StampPairType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("l_idx", LogicalType::BIGINT);
  fields.emplace_back("r_idx", LogicalType::BIGINT);
  return LogicalType::STRUCT(std::move(fields));
}

void StampSyncScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    const auto tolerance_ns = duckdb::hyleon::types::ReadOptionalInteger(args, 2, row, 0);
    const auto pairs = duckdb::hyleon::functions::perception::MatchStamps(
        duckdb::hyleon::types::ReadBigIntList(args, 0, row, "left_t_ns"),
        duckdb::hyleon::types::ReadBigIntList(args, 1, row, "right_t_ns"), tolerance_ns);
    const auto offset = duckdb::hyleon::types::WriteStructListRow(result, row);
    const auto count = pairs.size();
    const auto total = offset + count;
    ListVector::Reserve(result, total);
    auto& entries = StructVector::GetEntries(ListVector::GetChildMutable(result));
    for (idx_t index = 0; index < count; index++) {
      const auto target = offset + index;
      std::span<int64_t>(FlatVector::GetDataMutable<int64_t>(entries[0]), total)[target] =
          pairs[index].first;
      std::span<int64_t>(FlatVector::GetDataMutable<int64_t>(entries[1]), total)[target] =
          pairs[index].second;
    }
    duckdb::hyleon::types::WriteStructListTail(result, row, offset, count);
  });
}

LogicalType DepthPointType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("x", LogicalType::DOUBLE);
  fields.emplace_back("y", LogicalType::DOUBLE);
  fields.emplace_back("z", LogicalType::DOUBLE);
  fields.emplace_back("d", LogicalType::BIGINT);
  return LogicalType::STRUCT(std::move(fields));
}

void ReprojectImageTo3DScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                              Vector& result) {
  duckdb::hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    const auto points = duckdb::hyleon::functions::perception::ReprojectImageTo3D(
        duckdb::hyleon::types::ReadImage(args, 0, row),
        duckdb::hyleon::types::ReadCameraInfo(args, 1, row),
        duckdb::hyleon::types::ReadPose(args, 2, row));
    const auto offset = ListVector::GetListSize(result);
    const auto count = offset + points.size();
    ListVector::Reserve(result, count);
    auto& entries = StructVector::GetEntries(ListVector::GetChildMutable(result));
    const std::span<double> x_values(FlatVector::GetDataMutable<double>(entries[0]), count);
    const std::span<double> y_values(FlatVector::GetDataMutable<double>(entries[1]), count);
    const std::span<double> z_values(FlatVector::GetDataMutable<double>(entries[2]), count);
    const std::span<int64_t> depths(FlatVector::GetDataMutable<int64_t>(entries[3]), count);
    for (idx_t index = 0; index < points.size(); index++) {
      const auto point_index = offset + index;
      x_values[point_index] = points[index].x;
      y_values[point_index] = points[index].y;
      z_values[point_index] = points[index].z;
      depths[point_index] = points[index].depth_mm;
    }
    ListVector::SetListSize(result, count);
    std::span<list_entry_t>(FlatVector::GetDataMutable<list_entry_t>(result), args.size())[row] = {
        offset, points.size()};
  });
}

}

void RegisterPerception(ExtensionLoader& loader) {
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "depth_from_disparity",
      {duckdb::hyleon::types::ImageType(), LogicalType::DOUBLE, LogicalType::DOUBLE},
      duckdb::hyleon::types::ImageType(), DepthFromDisparityScalar));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "depth_valid_stats",
      {duckdb::hyleon::types::ImageType(), LogicalType::BIGINT, LogicalType::BIGINT},
      DepthValidStatsType(), DepthValidStatsScalar));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "camera_reproject_error",
      {LogicalType::LIST(LogicalType::DOUBLE), LogicalType::LIST(LogicalType::DOUBLE),
       duckdb::hyleon::types::CameraInfoType()},
      LogicalType::DOUBLE, CameraReprojectionErrorScalar));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "reproject_image_to_3d",
      {duckdb::hyleon::types::ImageType(), duckdb::hyleon::types::CameraInfoType(),
       duckdb::hyleon::types::PoseType()},
      LogicalType::LIST(DepthPointType()), ReprojectImageTo3DScalar));
  ScalarFunctionSet stamp_sync("stamp_sync");
  stamp_sync.AddFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "stamp_sync",
      {LogicalType::LIST(LogicalType::BIGINT), LogicalType::LIST(LogicalType::BIGINT)},
      LogicalType::LIST(StampPairType()), StampSyncScalar));
  stamp_sync.AddFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "stamp_sync",
      {LogicalType::LIST(LogicalType::BIGINT), LogicalType::LIST(LogicalType::BIGINT),
       LogicalType::BIGINT},
      LogicalType::LIST(StampPairType()), StampSyncScalar));
  loader.RegisterFunction(stamp_sync);
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "zstd_compress", {LogicalType::BLOB, LogicalType::INTEGER}, LogicalType::BLOB,
      ZstdCompressScalar));
  loader.RegisterFunction(duckdb::hyleon::extension::MakeScalarFunction(
      "zstd_decompress", {LogicalType::BLOB}, LogicalType::BLOB, ZstdDecompressScalar));
}

}
