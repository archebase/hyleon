#include "video_loader.hpp"
#include <cstddef>
#include <cstdint>
#include <utility>
#include "hyleon/extension/scalar_function_factory.hpp"
#include "hyleon/sql/functions/video_decode.hpp"
#include "hyleon/sql/functions/video_gop_split.hpp"
#include "hyleon/types/hyleon_types.hpp"

#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
using namespace ::duckdb;
namespace hyleon::extension {}
using namespace hyleon::extension;
namespace hyleon::sql {}
using namespace hyleon::sql;
namespace hyleon::types {}
using namespace hyleon::types;

namespace hyleon::extension {

namespace {

void DecodeFmp4FrameScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                           Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    const auto frame_index = hyleon::types::ReadBigInt(args, 2, row);
    RequireNonNegativeFrameIndex(frame_index);
    auto frames = DecodeFmp4FramesToFormat(
        hyleon::types::ReadBlob(args, 0, row, "init segment"),
        hyleon::types::ReadBlob(args, 1, row, "media fragment"), {frame_index},
        hyleon::types::ReadOptionalString(args, 3, row, "jpeg"),
        hyleon::types::ReadOptionalInteger(args, 4, row, 0),
        static_cast<int32_t>(hyleon::types::ReadOptionalInteger(args, 5, row, 0)));
    result.SetValue(row, hyleon::types::BlobValue(frames[0]));
  });
}

void DecodeFmp4FramesScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                            Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 3, result, [&](idx_t row) {
    auto frame_indices = hyleon::types::ReadBigIntList(args, 2, row, "frame_indices");
    RequireNonNegativeFrameIndexes(frame_indices);
    auto frames = DecodeFmp4FramesToFormat(
        hyleon::types::ReadBlob(args, 0, row, "init segment"),
        hyleon::types::ReadBlob(args, 1, row, "media fragment"), frame_indices,
        hyleon::types::ReadOptionalString(args, 3, row, "jpeg"),
        hyleon::types::ReadOptionalInteger(args, 4, row, 0),
        static_cast<int32_t>(hyleon::types::ReadOptionalInteger(args, 5, row, 0)));

    vector<Value> values;
    values.reserve(frames.size());
    for (auto& frame : frames) {
      values.push_back(hyleon::types::BlobValue(frame));
    }
    result.SetValue(row, Value::LIST(LogicalType::BLOB, std::move(values)));
  });
}

void DecodeH264FrameScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                           Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    const auto frame_index = hyleon::types::ReadBigInt(args, 1, row);
    RequireNonNegativeFrameIndex(frame_index);
    auto frames = DecodeH264FramesToFormat(
        hyleon::types::ReadBlob(args, 0, row, "H.264 data"), {frame_index},
        hyleon::types::ReadOptionalString(args, 2, row, "jpeg"),
        hyleon::types::ReadOptionalInteger(args, 3, row, 0),
        static_cast<int32_t>(hyleon::types::ReadOptionalInteger(args, 4, row, 0)));
    result.SetValue(row, hyleon::types::BlobValue(frames[0]));
  });
}

void DecodeH264FramesScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state,
                            Vector& result) {
  hyleon::extension::ForEachNonNullScalarRow(args, 2, result, [&](idx_t row) {
    auto frame_indices = hyleon::types::ReadBigIntList(args, 1, row, "frame_indices");
    RequireNonNegativeFrameIndexes(frame_indices);
    auto frames = DecodeH264FramesToFormat(
        hyleon::types::ReadBlob(args, 0, row, "H.264 data"), frame_indices,
        hyleon::types::ReadOptionalString(args, 2, row, "jpeg"),
        hyleon::types::ReadOptionalInteger(args, 3, row, 0),
        static_cast<int32_t>(hyleon::types::ReadOptionalInteger(args, 4, row, 0)));

    vector<Value> values;
    values.reserve(frames.size());
    for (auto& frame : frames) {
      values.push_back(hyleon::types::BlobValue(frame));
    }
    result.SetValue(row, Value::LIST(LogicalType::BLOB, std::move(values)));
  });
}

LogicalType DecodedFrameType() {
  child_list_t<LogicalType> children;
  children.push_back(make_pair("frame_index", LogicalType::BIGINT));
  children.push_back(make_pair("data", LogicalType::BLOB));
  return LogicalType::STRUCT(std::move(children));
}

LogicalType GopType() {
  child_list_t<LogicalType> children;
  children.push_back(make_pair("gop_index", LogicalType::BIGINT));
  children.push_back(make_pair("first_frame", LogicalType::BIGINT));
  children.push_back(make_pair("frame_count", LogicalType::BIGINT));
  children.push_back(make_pair("starts_with_keyframe", LogicalType::BOOLEAN));
  children.push_back(make_pair("segment", LogicalType::BLOB));
  return LogicalType::STRUCT(std::move(children));
}

LogicalType AccessUnitType() {
  child_list_t<LogicalType> children;
  children.push_back(make_pair("frame_index", LogicalType::BIGINT));
  children.push_back(make_pair("is_keyframe", LogicalType::BOOLEAN));
  children.push_back(make_pair("data", LogicalType::BLOB));
  return LogicalType::STRUCT(std::move(children));
}

void DecodeH264AllScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  const auto type = LogicalType::LIST(DecodedFrameType());
  hyleon::extension::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto data = hyleon::types::ReadBlob(args, 0, row, "H.264 data");
    const auto frames =
        DecodeH264AllFrames(data, hyleon::types::ReadOptionalString(args, 1, row, "jpeg"));
    vector<Value> values;
    values.reserve(frames.size());
    for (const auto& frame : frames) {
      vector<Value> fields;
      fields.push_back(Value::BIGINT(frame.frame_index));
      fields.push_back(hyleon::types::BlobValue(frame.data));
      values.push_back(Value::STRUCT(DecodedFrameType(), std::move(fields)));
    }
    result.SetValue(row, Value::LIST(ListType::GetChildType(type), std::move(values)));
  });
}

void GopSplitScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  const auto type = LogicalType::LIST(GopType());
  hyleon::extension::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto data = hyleon::types::ReadBlob(args, 0, row, "H.264 data");
    const auto gop_frames =
        static_cast<int32_t>(hyleon::types::ReadOptionalInteger(args, 1, row, 20));
    const auto gops = SplitH264Gops(data, gop_frames);
    vector<Value> values;
    values.reserve(gops.size());
    for (size_t index = 0; index < gops.size(); index++) {
      const auto& gop = gops[index];
      vector<Value> fields;
      fields.push_back(Value::BIGINT(static_cast<int64_t>(index)));
      fields.push_back(Value::BIGINT(gop.first_frame));
      fields.push_back(Value::BIGINT(gop.frame_count));
      fields.push_back(Value::BOOLEAN(gop.starts_with_key_frame));
      fields.push_back(hyleon::types::BlobValue(gop.segment));
      values.push_back(Value::STRUCT(GopType(), std::move(fields)));
    }
    result.SetValue(row, Value::LIST(ListType::GetChildType(type), std::move(values)));
  });
}

void AccessUnitsScalar(DataChunk& args, [[maybe_unused]] ExpressionState& state, Vector& result) {
  const auto type = LogicalType::LIST(AccessUnitType());
  hyleon::extension::ForEachNonNullScalarRow(args, 1, result, [&](idx_t row) {
    auto data = hyleon::types::ReadBlob(args, 0, row, "H.264 data");
    const auto units = SplitH264AccessUnits(data);
    vector<Value> values;
    values.reserve(units.size());
    for (const auto& unit : units) {
      vector<Value> fields;
      fields.push_back(Value::BIGINT(unit.frame_index));
      fields.push_back(Value::BOOLEAN(unit.is_key_frame));
      fields.push_back(hyleon::types::BlobValue(unit.data));
      values.push_back(Value::STRUCT(AccessUnitType(), std::move(fields)));
    }
    result.SetValue(row, Value::LIST(ListType::GetChildType(type), std::move(values)));
  });
}

void RegisterVideoFunctions(ExtensionLoader& loader) {
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_fmp4_frame", {LogicalType::BLOB, LogicalType::BLOB, LogicalType::INTEGER},
      LogicalType::BLOB, DecodeFmp4FrameScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_fmp4_frames",
      {LogicalType::BLOB, LogicalType::BLOB, LogicalType::LIST(LogicalType::INTEGER)},
      LogicalType::LIST(LogicalType::BLOB), DecodeFmp4FramesScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_frame", {LogicalType::BLOB, LogicalType::INTEGER}, LogicalType::BLOB,
      DecodeH264FrameScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_frames", {LogicalType::BLOB, LogicalType::LIST(LogicalType::INTEGER)},
      LogicalType::LIST(LogicalType::BLOB), DecodeH264FramesScalar));

  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_fmp4_frame",
      {LogicalType::BLOB, LogicalType::BLOB, LogicalType::INTEGER, LogicalType::VARCHAR},
      LogicalType::BLOB, DecodeFmp4FrameScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_fmp4_frames",
      {LogicalType::BLOB, LogicalType::BLOB, LogicalType::LIST(LogicalType::INTEGER),
       LogicalType::VARCHAR},
      LogicalType::LIST(LogicalType::BLOB), DecodeFmp4FramesScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_frame", {LogicalType::BLOB, LogicalType::INTEGER, LogicalType::VARCHAR},
      LogicalType::BLOB, DecodeH264FrameScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_frames",
      {LogicalType::BLOB, LogicalType::LIST(LogicalType::INTEGER), LogicalType::VARCHAR},
      LogicalType::LIST(LogicalType::BLOB), DecodeH264FramesScalar));

  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_fmp4_frame",
      {LogicalType::BLOB, LogicalType::BLOB, LogicalType::INTEGER, LogicalType::VARCHAR,
       LogicalType::INTEGER},
      LogicalType::BLOB, DecodeFmp4FrameScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_fmp4_frame",
      {LogicalType::BLOB, LogicalType::BLOB, LogicalType::INTEGER, LogicalType::VARCHAR,
       LogicalType::INTEGER, LogicalType::INTEGER},
      LogicalType::BLOB, DecodeFmp4FrameScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_fmp4_frames",
      {LogicalType::BLOB, LogicalType::BLOB, LogicalType::LIST(LogicalType::INTEGER),
       LogicalType::VARCHAR, LogicalType::INTEGER},
      LogicalType::LIST(LogicalType::BLOB), DecodeFmp4FramesScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_fmp4_frames",
      {LogicalType::BLOB, LogicalType::BLOB, LogicalType::LIST(LogicalType::INTEGER),
       LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER},
      LogicalType::LIST(LogicalType::BLOB), DecodeFmp4FramesScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_frame",
      {LogicalType::BLOB, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::INTEGER},
      LogicalType::BLOB, DecodeH264FrameScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_frame",
      {LogicalType::BLOB, LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::INTEGER,
       LogicalType::INTEGER},
      LogicalType::BLOB, DecodeH264FrameScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_frames",
      {LogicalType::BLOB, LogicalType::LIST(LogicalType::INTEGER), LogicalType::VARCHAR,
       LogicalType::INTEGER},
      LogicalType::LIST(LogicalType::BLOB), DecodeH264FramesScalar));
  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_frames",
      {LogicalType::BLOB, LogicalType::LIST(LogicalType::INTEGER), LogicalType::VARCHAR,
       LogicalType::INTEGER, LogicalType::INTEGER},
      LogicalType::LIST(LogicalType::BLOB), DecodeH264FramesScalar));

  ScalarFunctionSet decode_all("decode_h264_all");
  decode_all.AddFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_all", {LogicalType::BLOB}, LogicalType::LIST(DecodedFrameType()),
      DecodeH264AllScalar));
  decode_all.AddFunction(hyleon::extension::MakeScalarFunction(
      "decode_h264_all", {LogicalType::BLOB, LogicalType::VARCHAR},
      LogicalType::LIST(DecodedFrameType()), DecodeH264AllScalar));
  loader.RegisterFunction(decode_all);

  ScalarFunctionSet gop_split("video_gop_split");
  gop_split.AddFunction(hyleon::extension::MakeScalarFunction(
      "video_gop_split", {LogicalType::BLOB}, LogicalType::LIST(GopType()), GopSplitScalar));
  gop_split.AddFunction(hyleon::extension::MakeScalarFunction(
      "video_gop_split", {LogicalType::BLOB, LogicalType::INTEGER}, LogicalType::LIST(GopType()),
      GopSplitScalar));
  loader.RegisterFunction(gop_split);

  loader.RegisterFunction(hyleon::extension::MakeScalarFunction(
      "h264_access_units", {LogicalType::BLOB}, LogicalType::LIST(AccessUnitType()),
      AccessUnitsScalar));
}

}

void RegisterVideo(ExtensionLoader& loader) {
  RegisterVideoFunctions(loader);
}

}
