#include "catch.hpp"

#include <cstdint>
#include <string>
#include <vector>

#include "hyleon/common/json/json_reader.hpp"
#include "hyleon/common/json/json_support.hpp"
#include "hyleon/common/text/base64.hpp"
#include "hyleon/extension/positional_arguments.hpp"
#include "hyleon/storage/ffi/lance_ffi.hpp"
#include "hyleon/storage/lance_common.hpp"

using namespace hyleon::common;

TEST_CASE("Arrow IPC binary batch round-trips through the FFI", "[arrow_ipc]") {
  const std::vector<std::string> values = {"first-descriptor", std::string("a\0b", 3),
                                           ""};
  std::vector<const uint8_t*> pointers;
  std::vector<int64_t> lengths;
  for (const auto& value : values) {
    pointers.push_back(reinterpret_cast<const uint8_t*>(value.data()));
    lengths.push_back(static_cast<int64_t>(value.size()));
  }
  char* encoded_text = nullptr;
  REQUIRE((lance_arrow_ipc_encode_binary_batch(pointers.data(), lengths.data(),
                                               static_cast<int64_t>(values.size()),
                                               &encoded_text) == 0));
  REQUIRE((encoded_text != nullptr));
  const std::string encoded_json = hyleon::storage::LanceTakeFfiString(encoded_text);
  duckdb_yyjson::yyjson_read_err error{};
  JSONDocument encoded = JSONDocument::Parse(encoded_json, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
  REQUIRE((static_cast<bool>(encoded)));
  std::string schema_b64;
  std::string header_b64;
  std::string body_b64;
  REQUIRE(TryReadJSONStringField(encoded.Root(), "schema_b64", schema_b64));
  REQUIRE(TryReadJSONStringField(encoded.Root(), "header_b64", header_b64));
  REQUIRE(TryReadJSONStringField(encoded.Root(), "body_b64", body_b64));
  REQUIRE((!schema_b64.empty()));
  REQUIRE((!header_b64.empty()));
  char* decoded_text = nullptr;
  REQUIRE((lance_arrow_ipc_decode_binary_batch(schema_b64.c_str(), header_b64.c_str(),
                                               body_b64.c_str(), &decoded_text) == 0));
  REQUIRE((decoded_text != nullptr));
  const std::string decoded_json = hyleon::storage::LanceTakeFfiString(decoded_text);
  JSONDocument decoded = JSONDocument::Parse(decoded_json, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
  REQUIRE((static_cast<bool>(decoded)));
  auto* array = JSONField(decoded.Root(), "values_b64");
  REQUIRE((array != nullptr));
  std::vector<std::string> decoded_values;
  ForEachJSONArrayItem(array, [&](duckdb_yyjson::yyjson_val* item) {
    const auto* text = duckdb_yyjson::yyjson_get_str(item);
    REQUIRE((text != nullptr));
    std::string bytes;
    REQUIRE(Base64Decode(text, bytes));
    decoded_values.push_back(std::move(bytes));
  });
  REQUIRE((decoded_values == values));
}

TEST_CASE("Arrow IPC decoder rejects an incomplete payload", "[arrow_ipc]") {
  char* decoded_text = nullptr;
  REQUIRE((lance_arrow_ipc_decode_binary_batch("", "", "", &decoded_text) != 0));
  REQUIRE((decoded_text == nullptr));
}
