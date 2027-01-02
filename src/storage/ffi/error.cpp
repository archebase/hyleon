#include "hyleon/storage/lance_common.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "hyleon/common/failure/errors.hpp"
#include "hyleon/metadata/metadata_types.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include "hyleon/storage/ffi/lance_ffi.hpp"

using namespace ::duckdb;

namespace hyleon::storage {

LanceError LanceConsumeLastError() {
  LanceError error;
  error.code = lance_last_error_code();
  error.message = LanceTakeFfiString(lance_last_error_message());
  error.raw_message = LanceTakeFfiString(lance_last_error_raw());
  return error;
}

string LanceErrorText(const string& error) {
  if (error.empty()) {
    return "unknown error";
  }
  return error;
}

string LanceErrorText(const LanceError& error) {
  if (error.IsEmpty()) {
    return "unknown error";
  }
  if (error.message.empty()) {
    return "the Lance layer reported an error without a message";
  }
  return error.message;
}

string LanceErrorRawText(const LanceError& error) {
  if (!error.raw_message.empty()) {
    return error.raw_message;
  }
  return LanceErrorText(error);
}

string LanceFormatErrorSuffix() {
  auto error = LanceConsumeLastError();
  if (error.IsEmpty()) {
    return "";
  }
  return " (Lance error: " + LanceErrorText(error) + ")";
}

string LanceSuccessText(const string& prefix, const string& reason) {
  if (reason.empty()) {
    return prefix + LanceFormatErrorSuffix();
  }
  return prefix + " (Lance error: " + reason + ")";
}

string LanceCrossDatasetConflictMessage() {
  return "Cross-dataset transaction conflict: retry the transaction (40001)";
}

void ThrowLanceCrossDatasetConflict() {
  throw SerializationException("%s", LanceCrossDatasetConflictMessage());
}

bool LanceIsMetadataConflict(const ::hyleon::metadata::MetadataError& error) {
  return error.sqlstate() == ::hyleon::common::kSerializationFailure;
}

void LanceThrowIfOptimisticConflict(const string& message) {
  if (message.find("Stale SSTable compaction") != string::npos ||
      message.find("transaction conflict") != string::npos ||
      message.find("40001") != string::npos) {
    ThrowLanceCrossDatasetConflict();
  }
}

string LanceTakeFfiString(const char* ptr) {
  if (ptr == nullptr) {
    return {};
  }
  string taken = ptr;
  lance_free_string(ptr);
  return taken;
}

void LanceFreeFfiString(const char* ptr) {
  lance_free_string(ptr);
}

vector<string> LanceSplitFfiLines(const char* ptr) {
  const string joined = LanceTakeFfiString(ptr);
  vector<string> out;
  for (auto& line : StringUtil::Split(joined, '\n')) {
    if (!line.empty()) {
      out.push_back(std::move(line));
    }
  }
  return out;
}

vector<pair<string, string>> LanceParseFfiTsvRows(const char* ptr) {
  vector<pair<string, string>> out;
  for (auto& line : LanceSplitFfiLines(ptr)) {
    auto parts = StringUtil::Split(line, '\t');
    if (parts.size() != 2) {
      continue;
    }
    out.emplace_back(std::move(parts[0]), std::move(parts[1]));
  }
  return out;
}

namespace {

constexpr std::string_view kEncodedMetadataPrefix = "\x1fhex:";

int MetadataHexValue(char value) {
  if (value >= '0' && value <= '9') {
    return value - '0';
  }
  if (value >= 'a' && value <= 'f') {
    return value - 'a' + 10;
  }
  if (value >= 'A' && value <= 'F') {
    return value - 'A' + 10;
  }
  return -1;
}

}

string EncodeLanceMetadataValue(const string& value) {
  if (value.find_first_of("\t\n") == string::npos && value.find('\0') == string::npos) {
    return value;
  }
  string encoded(kEncodedMetadataPrefix);
  encoded.reserve(encoded.size() + value.size() * 2);
  const auto hex_digit = [](unsigned char digit) -> char {
    return static_cast<char>(digit < 10 ? '0' + digit : 'a' + (digit - 10));
  };
  for (const unsigned char byte : value) {
    encoded.push_back(hex_digit(byte >> 4U));
    encoded.push_back(hex_digit(byte & 0x0fU));
  }
  return encoded;
}

string DecodeLanceMetadataValue(const string& value) {
  if (value.size() < kEncodedMetadataPrefix.size() ||
      value.compare(0, kEncodedMetadataPrefix.size(), kEncodedMetadataPrefix) != 0) {
    return value;
  }
  const auto encoded = std::string_view(value).substr(kEncodedMetadataPrefix.size());
  if (encoded.size() % 2 != 0) {
    return value;
  }
  string decoded;
  decoded.reserve(encoded.size() / 2);
  for (size_t index = 0; index < encoded.size(); index += 2) {
    const int high = MetadataHexValue(encoded[index]);
    const int low = MetadataHexValue(encoded[index + 1]);
    if (high < 0 || low < 0) {
      return value;
    }
    decoded.push_back(static_cast<char>((static_cast<unsigned int>(high) << 4U) |
                                        static_cast<unsigned int>(low)));
  }
  return decoded;
}

unordered_map<string, string> LanceParseMetadataTsv(const char* ptr, const string& what) {
  if (ptr == nullptr) {
    throw IOException("Failed to list " + what + " from Lance dataset" + LanceFormatErrorSuffix());
  }
  unordered_map<string, string> out;
  for (auto& row : LanceParseFfiTsvRows(ptr)) {
    out[std::move(row.first)] = DecodeLanceMetadataValue(row.second);
  }
  return out;
}

LanceNamedFieldStats* LanceListNamedFieldStats(void* dataset, size_t& count) {
  count = 0;
  auto* stats = lance_dataset_list_named_field_stats(dataset, &count);
  if (stats == nullptr) {
    throw IOException("Failed to list the named field stats of the Lance dataset" +
                      LanceFormatErrorSuffix());
  }
  return stats;
}

LanceFragmentStats* LanceListFragmentStats(void* dataset, size_t& count) {
  count = 0;
  auto* stats = lance_dataset_list_fragment_stats(dataset, &count);
  if (stats == nullptr) {
    throw IOException("Failed to list the fragment stats of the Lance dataset" +
                      LanceFormatErrorSuffix());
  }
  return stats;
}

}
