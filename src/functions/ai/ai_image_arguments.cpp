#include "duckdb/hyleon/functions/ai/ai_image_arguments.hpp"

#include "duckdb/common/types/blob.hpp"
#include "duckdb/hyleon/functions/ai/ai_internal.hpp"
#include "duckdb/hyleon/functions/image/image_format.hpp"
namespace duckdb::hyleon::functions::image {}
using namespace duckdb::hyleon::functions::image;

namespace duckdb::hyleon::functions::ai {

namespace {

string DetectImageMimeType(const string& data) {
  const auto format = duckdb::hyleon::functions::image::SniffEncodedImageFormat(data);
  if (format == duckdb::hyleon::functions::image::EncodedImageFormat::UNKNOWN) {
    throw InvalidInputException(
        "image argument must be a JPEG, PNG, or WebP BLOB; got unknown binary");
  }
  return duckdb::hyleon::functions::image::EncodedImageMimeType(format);
}

void AddImageBlob(const Value& value, vector<ImagePayload>& images) {
  auto data = StringValue::Get(value);
  images.push_back({DetectImageMimeType(data), data});
}

}

vector<ImagePayload> ParseAIImageArgument(idx_t max_images, const Value& value) {
  vector<ImagePayload> images;
  if (value.type().id() == LogicalTypeId::BLOB) {
    AddImageBlob(value, images);
  } else if (value.type().id() == LogicalTypeId::LIST &&
             ListType::GetChildType(value.type()).id() == LogicalTypeId::BLOB) {
    const auto& children = ListValue::GetChildren(value);
    if (children.empty()) {
      throw InvalidInputException("image array argument must not be empty");
    }
    for (const auto& child : children) {
      if (child.IsNull()) {
        throw InvalidInputException("image array argument must not contain NULL values");
      }
      AddImageBlob(child, images);
    }
  } else {
    throw InvalidInputException("image argument must be a BLOB or BLOB[]");
  }
  if (images.size() > max_images) {
    throw InvalidInputException("image argument contains %llu images, but at most %llu are allowed",
                                images.size(), max_images);
  }
  return images;
}

}
