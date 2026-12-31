#include "hyleon/sql/functions/ai_image_arguments.hpp"

#include <string>
#include "duckdb/common/types/blob.hpp"
#include "hyleon/sql/functions/image_format.hpp"
#include "sql/functions/ai/ai_internal.hpp"

using namespace ::duckdb;
using namespace hyleon::sql;

namespace hyleon::sql {

namespace {

std::string DetectImageMimeType(const std::string& data) {
  const auto format = hyleon::sql::SniffEncodedImageFormat(data);
  if (format == hyleon::sql::EncodedImageFormat::UNKNOWN) {
    throw InvalidInputException(
        "image argument must be a JPEG, PNG, or WebP BLOB; got unknown binary");
  }
  return hyleon::sql::EncodedImageMimeType(format);
}

void AddImageBlob(const duckdb::Value& value, vector<ImagePayload>& images) {
  auto data = StringValue::Get(value);
  images.push_back({DetectImageMimeType(data), data});
}

}

vector<ImagePayload> ParseAIImageArgument(duckdb::idx_t max_images, const duckdb::Value& value) {
  vector<ImagePayload> images;
  if (value.type().id() == duckdb::LogicalTypeId::BLOB) {
    AddImageBlob(value, images);
  } else if (value.type().id() == duckdb::LogicalTypeId::LIST &&
             ListType::GetChildType(value.type()).id() == duckdb::LogicalTypeId::BLOB) {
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
