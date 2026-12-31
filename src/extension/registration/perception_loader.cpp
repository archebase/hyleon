#include "perception_loader.hpp"
#include "hyleon/extension/scalar_function_factory.hpp"

#include "hyleon/sql/functions/blob_codec.hpp"
#include "hyleon/sql/functions/reproject_3d.hpp"
#include "hyleon/sql/functions/stamp_sync.hpp"

#include "hyleon/sql/functions/perception_math.hpp"
#include "hyleon/types/hyleon_types.hpp"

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

using namespace ::duckdb;
using namespace hyleon::extension;
using namespace hyleon::sql;
using namespace hyleon::types;

namespace hyleon::extension {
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
  hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    auto depth = hyleon::sql::DepthFromDisparity(hyleon::types::ReadImage(args, 0, row),
                                                 hyleon::types::ReadDouble(args, 1, row),
                                                 hyleon::types::ReadDouble(args, 2, row));
    hyleon::types::WriteImage(result, row, depth);
  });
}

void DepthValidStatsScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                           Vector& result) {
  auto& children = StructVector::GetEntries(result);
  const std::span<double> valid_ratio(FlatVector::GetDataMutable<double>(children[0]), args.size());
  const std::span<double> zero_ratio(FlatVector::GetDataMutable<double>(children[1]), args.size());
  const std::span<double> edge_density(FlatVector::GetDataMutable<double>(children[2]),
                                       args.size());
  hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    const auto stats = hyleon::sql::DepthValidStats(hyleon::types::ReadImage(args, 0, row),
                                                    hyleon::types::ReadBigInt(args, 1, row),
                                                    hyleon::types::ReadBigInt(args, 2, row));
    valid_ratio[row] = stats.valid_ratio;
    zero_ratio[row] = stats.zero_ratio;
    edge_density[row] = stats.edge_density;
  });
}

void CameraReprojectionErrorScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                                   Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    const auto error = hyleon::sql::CameraReprojectionError(
        hyleon::types::ReadDoubleList(args.data[0], row, "kp2d"),
        hyleon::types::ReadDoubleList(args.data[1], row, "kp3d"),
        hyleon::types::ReadCameraInfo(args, 2, row));
    std::span<double>(FlatVector::GetDataMutable<double>(result), args.size())[row] = error;
  });
}

void ZstdCompressScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    auto compressed = hyleon::sql::ZstdCompress(hyleon::types::ReadBlob(args, 0, row, "data"),
                                                hyleon::types::ReadInteger(args, 1, row));
    hyleon::types::WriteBlob(result, row, compressed.data(), compressed.size());
  });
}

void ZstdDecompressScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                          Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto decompressed = hyleon::sql::ZstdDecompress(hyleon::types::ReadBlob(args, 0, row, "data"));
    hyleon::types::WriteBlob(result, row, decompressed.data(), decompressed.size());
  });
}

LogicalType StampPairType() {
  child_list_t<LogicalType> fields;
  fields.emplace_back("l_idx", LogicalType::BIGINT);
  fields.emplace_back("r_idx", LogicalType::BIGINT);
  return LogicalType::STRUCT(std::move(fields));
}

void StampSyncScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    const auto tolerance_ns = hyleon::types::ReadOptionalInteger(args, 2, row, 0);
    const auto pairs = hyleon::sql::MatchStamps(
        hyleon::types::ReadBigIntList(args, 0, row, "left_t_ns"),
        hyleon::types::ReadBigIntList(args, 1, row, "right_t_ns"), tolerance_ns);
    const auto offset = hyleon::types::WriteStructListRow(result, row);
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
    hyleon::types::WriteStructListTail(result, row, offset, count);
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
  hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    const auto points = hyleon::sql::ReprojectImageTo3D(hyleon::types::ReadImage(args, 0, row),
                                                        hyleon::types::ReadCameraInfo(args, 1, row),
                                                        hyleon::types::ReadPose(args, 2, row));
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
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "depth_from_disparity",
      {hyleon::types::ImageType(), LogicalType::DOUBLE, LogicalType::DOUBLE},
      hyleon::types::ImageType(), DepthFromDisparityScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "depth_valid_stats", {hyleon::types::ImageType(), LogicalType::BIGINT, LogicalType::BIGINT},
      DepthValidStatsType(), DepthValidStatsScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "camera_reproject_error",
      {LogicalType::LIST(LogicalType::DOUBLE), LogicalType::LIST(LogicalType::DOUBLE),
       hyleon::types::CameraInfoType()},
      LogicalType::DOUBLE, CameraReprojectionErrorScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "reproject_image_to_3d",
      {hyleon::types::ImageType(), hyleon::types::CameraInfoType(), hyleon::types::PoseType()},
      LogicalType::LIST(DepthPointType()), ReprojectImageTo3DScalar));
  ScalarFunctionSet stamp_sync("stamp_sync");
  stamp_sync.AddFunction(hyleon::extension::MakeScalarFunction(
      "stamp_sync",
      {LogicalType::LIST(LogicalType::BIGINT), LogicalType::LIST(LogicalType::BIGINT)},
      LogicalType::LIST(StampPairType()), StampSyncScalar));
  stamp_sync.AddFunction(hyleon::extension::MakeScalarFunction(
      "stamp_sync",
      {LogicalType::LIST(LogicalType::BIGINT), LogicalType::LIST(LogicalType::BIGINT),
       LogicalType::BIGINT},
      LogicalType::LIST(StampPairType()), StampSyncScalar));
  loader.RegisterFunction(stamp_sync);
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "zstd_compress", {LogicalType::BLOB, LogicalType::INTEGER}, LogicalType::BLOB,
      ZstdCompressScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "zstd_decompress", {LogicalType::BLOB}, LogicalType::BLOB, ZstdDecompressScalar));
}

}
