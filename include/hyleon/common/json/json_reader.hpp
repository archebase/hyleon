#pragma once

#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/string_util.hpp"
#include "yyjson.hpp"

namespace hyleon::common {

using duckdb::InternalException;
using duckdb::StringUtil;
using std::string;

[[nodiscard]] inline string FormatJSONError(const duckdb_yyjson::yyjson_read_err& error) {
  const string cause =
      error.msg != nullptr ? string(error.msg) : string("the JSON reader gave no reason");
  return cause + " at byte " + std::to_string(error.pos);
}

class JSONDocument {
public:
  JSONDocument() = default;
  explicit JSONDocument(duckdb_yyjson::yyjson_doc* document) : document_(document) {}
  JSONDocument(JSONDocument&& other) noexcept
      : document_(std::exchange(other.document_, nullptr)) {}
  JSONDocument& operator=(JSONDocument&& other) noexcept {
    if (this != &other) {
      Reset();
      document_ = std::exchange(other.document_, nullptr);
    }
    return *this;
  }
  JSONDocument(const JSONDocument&) = delete;
  JSONDocument& operator=(const JSONDocument&) = delete;
  ~JSONDocument() {
    Reset();
  }

  static JSONDocument Parse(std::string_view text, duckdb_yyjson::yyjson_read_flag flags,
                            duckdb_yyjson::yyjson_read_err& error) {
    return JSONDocument(duckdb_yyjson::yyjson_read_opts(const_cast<char*>(text.data()), text.size(),
                                                        flags, nullptr, &error));
  }

  [[nodiscard]] duckdb_yyjson::yyjson_doc* Get() const {
    return document_;
  }

  [[nodiscard]] duckdb_yyjson::yyjson_val* Root() const {
    return document_ != nullptr ? duckdb_yyjson::yyjson_doc_get_root(document_) : nullptr;
  }

  [[nodiscard]] explicit operator bool() const {
    return document_ != nullptr;
  }

private:
  void Reset() {
    if (document_ != nullptr) {
      duckdb_yyjson::yyjson_doc_free(document_);
      document_ = nullptr;
    }
  }

  duckdb_yyjson::yyjson_doc* document_ = nullptr;
};

class JSONWriteArena {
public:
  JSONWriteArena() : alc_(duckdb_yyjson::yyjson_alc_dyn_new()) {
    if (alc_ == nullptr) {
      throw InternalException("cannot allocate the JSON write arena");
    }
  }
  JSONWriteArena(const JSONWriteArena&) = delete;
  JSONWriteArena& operator=(const JSONWriteArena&) = delete;
  JSONWriteArena(JSONWriteArena&&) = delete;
  JSONWriteArena& operator=(JSONWriteArena&&) = delete;
  ~JSONWriteArena() {
    duckdb_yyjson::yyjson_alc_dyn_free(alc_);
  }

  [[nodiscard]] std::optional<string> Write(duckdb_yyjson::yyjson_val* value,
                                            duckdb_yyjson::yyjson_write_flag flags) const {
    size_t size = 0;
    auto* written = duckdb_yyjson::yyjson_val_write_opts(value, flags, alc_, &size, nullptr);
    return Take(written, size);
  }

  [[nodiscard]] std::optional<string> Write(duckdb_yyjson::yyjson_mut_doc* document,
                                            duckdb_yyjson::yyjson_write_flag flags) const {
    size_t size = 0;
    auto* written = duckdb_yyjson::yyjson_mut_write_opts(document, flags, alc_, &size, nullptr);
    return Take(written, size);
  }

private:
  std::optional<string> Take(char* written, size_t size) const {
    if (written == nullptr) {
      return std::nullopt;
    }
    string result(written, size);
    alc_->free(alc_->ctx, written);
    return result;
  }

  duckdb_yyjson::yyjson_alc* alc_;
};

[[nodiscard]] inline duckdb_yyjson::yyjson_val* JSONField(duckdb_yyjson::yyjson_val* object,
                                                          const char* key) {
  return object != nullptr && duckdb_yyjson::yyjson_is_obj(object)
             ? duckdb_yyjson::yyjson_obj_get(object, key)
             : nullptr;
}

[[nodiscard]] inline bool JSONIsArray(duckdb_yyjson::yyjson_val* value) {
  return value != nullptr && duckdb_yyjson::yyjson_is_arr(value);
}

[[nodiscard]] inline bool JSONIsObject(duckdb_yyjson::yyjson_val* value) {
  return value != nullptr && duckdb_yyjson::yyjson_is_obj(value);
}

template <class Visit>
void ForEachJSONArrayItem(duckdb_yyjson::yyjson_val* array, Visit visit) {
  if (!JSONIsArray(array)) {
    return;
  }
  duckdb_yyjson::yyjson_arr_iter iterator;
  duckdb_yyjson::yyjson_arr_iter_init(array, &iterator);
  for (auto* item = duckdb_yyjson::yyjson_arr_iter_next(&iterator); item != nullptr;
       item = duckdb_yyjson::yyjson_arr_iter_next(&iterator)) {
    visit(item);
  }
}

template <class Visit>
void ForEachJSONObjectField(duckdb_yyjson::yyjson_val* object, Visit visit) {
  if (!JSONIsObject(object)) {
    return;
  }
  duckdb_yyjson::yyjson_obj_iter iterator;
  duckdb_yyjson::yyjson_obj_iter_init(object, &iterator);
  for (auto* key = duckdb_yyjson::yyjson_obj_iter_next(&iterator); key != nullptr;
       key = duckdb_yyjson::yyjson_obj_iter_next(&iterator)) {
    visit(std::string_view(duckdb_yyjson::yyjson_get_str(key), duckdb_yyjson::yyjson_get_len(key)),
          duckdb_yyjson::yyjson_obj_iter_get_val(key));
  }
}

[[nodiscard]] inline std::optional<string> TryReadJSONString(duckdb_yyjson::yyjson_val* value) {
  if (value == nullptr || !duckdb_yyjson::yyjson_is_str(value)) {
    return std::nullopt;
  }
  return string(duckdb_yyjson::yyjson_get_str(value), duckdb_yyjson::yyjson_get_len(value));
}

[[nodiscard]] inline bool TryReadJSONStringField(duckdb_yyjson::yyjson_val* object, const char* key,
                                                 string& result) {
  auto text = TryReadJSONString(JSONField(object, key));
  if (!text) {
    return false;
  }
  result = std::move(*text);
  return true;
}

[[nodiscard]] inline std::optional<int64_t> TryReadJSONInt64(duckdb_yyjson::yyjson_val* value) {
  if (value == nullptr || !duckdb_yyjson::yyjson_is_int(value)) {
    return std::nullopt;
  }
  if (duckdb_yyjson::yyjson_is_uint(value)) {
    const auto unsigned_value = duckdb_yyjson::yyjson_get_uint(value);
    if (unsigned_value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return std::nullopt;
    }
    return static_cast<int64_t>(unsigned_value);
  }
  return duckdb_yyjson::yyjson_get_sint(value);
}

template <class Value, class Read>
[[nodiscard]] inline std::optional<std::vector<Value>> TryReadJSONItems(
    duckdb_yyjson::yyjson_val* root, Read read) {
  if (!JSONIsArray(root)) {
    return std::nullopt;
  }
  std::vector<Value> items;
  bool every_item_read = true;
  ForEachJSONArrayItem(root, [&](duckdb_yyjson::yyjson_val* item) {
    if (!every_item_read) {
      return;
    }
    std::optional<Value> value = read(item);
    if (!value) {
      every_item_read = false;
      return;
    }
    items.push_back(std::move(*value));
  });
  if (!every_item_read) {
    return std::nullopt;
  }
  return items;
}

[[nodiscard]] inline std::optional<string> TryReadJSONStringArray(duckdb_yyjson::yyjson_val* root,
                                                                  const char* separator) {
  if (!JSONIsArray(root)) {
    return std::nullopt;
  }
  string joined;
  bool every_item_is_string = true;
  ForEachJSONArrayItem(root, [&](duckdb_yyjson::yyjson_val* item) {
    if (!every_item_is_string) {
      return;
    }
    auto text = TryReadJSONString(item);
    if (!text) {
      every_item_is_string = false;
      return;
    }
    if (!joined.empty()) {
      joined.append(separator);
    }
    joined.append(*text);
  });
  if (!every_item_is_string) {
    return std::nullopt;
  }
  return joined;
}

[[nodiscard]] inline string DecodeIndexColumnsJson(std::string_view columns_json) {
  string trimmed(columns_json);
  StringUtil::Trim(trimmed);
  duckdb_yyjson::yyjson_read_err error{};
  auto document = JSONDocument::Parse(trimmed, duckdb_yyjson::YYJSON_READ_NOFLAG, error);
  const auto joined = TryReadJSONStringArray(document.Root(), ", ");
  if (joined) {
    return *joined;
  }
  return trimmed;
}

}
