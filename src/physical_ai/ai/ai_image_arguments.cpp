#include "ai_image_arguments.hpp"

#include "ai_internal.hpp"
#include "duckdb/common/types/blob.hpp"
#include "image_format.hpp"

namespace duckdb {

namespace {

string DetectImageMimeType(const string& data) {
  const auto format = physical_ai::SniffEncodedImageFormat(data);
  if (format == physical_ai::EncodedImageFormat::UNKNOWN) {
    throw InvalidInputException(
        "image argument must be a JPEG, PNG, or WebP BLOB; got unknown binary");
  }
  return physical_ai::EncodedImageMimeType(format);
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
