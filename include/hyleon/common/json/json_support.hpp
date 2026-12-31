#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "duckdb/common/common.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string.hpp"

namespace hyleon::common {

using duckdb::InternalException;
using std::string;

inline string JsonEscape(const string& value) {
  string result;
  result.reserve(value.size() + 8);
  for (const char character : value) {
    switch (character) {
      case '"':
        result += "\\\"";
        break;
      case '\\':
        result += "\\\\";
        break;
      case '\b':
        result += "\\b";
        break;
      case '\f':
        result += "\\f";
        break;
      case '\n':
        result += "\\n";
        break;
      case '\r':
        result += "\\r";
        break;
      case '\t':
        result += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(character) < 0x20) {
          std::array<char, 8> escaped{};
          const int written =
              snprintf(escaped.data(), escaped.size(), "\\u%04x",
                       static_cast<unsigned int>(static_cast<unsigned char>(character)));
          if (written < 0 || static_cast<size_t>(written) >= escaped.size()) {
            throw InternalException("could not escape a JSON control character");
          }
          result += escaped.data();
        } else {
          result.push_back(character);
        }
        break;
    }
  }
  return result;
}

inline string JsonQuote(const string& value) {
  string quoted = "\"";
  quoted += JsonEscape(value);
  quoted += "\"";
  return quoted;
}

inline string JsonDouble(double value) {
  if (!std::isfinite(value)) {
    return "null";
  }
  std::array<char, 32> printed{};
  const int written = snprintf(printed.data(), printed.size(), "%.17g", value);
  if (written < 0 || static_cast<size_t>(written) >= printed.size()) {
    throw InternalException("could not format a double");
  }
  return printed.data();
}

template <class VALUES>
inline string JsonQuotedArray(const VALUES& values) {
  string json = "[";
  for (size_t index = 0; index < values.size(); index++) {
    if (index > 0) {
      json.push_back(',');
    }
    json += JsonQuote(values[index]);
  }
  json.push_back(']');
  return json;
}

inline string JsonShape(const std::vector<int64_t>& shape) {
  string json = "[";
  for (size_t index = 0; index < shape.size(); index++) {
    if (index > 0) {
      json += ", ";
    }
    json += std::to_string(shape[index]);
  }
  json.push_back(']');
  return json;
}

inline string JsonDoubleArray(const std::vector<double>& values) {
  string json = "[";
  for (size_t index = 0; index < values.size(); index++) {
    if (index > 0) {
      json += ", ";
    }
    json += JsonDouble(values[index]);
  }
  json.push_back(']');
  return json;
}

inline string JsonArrayElementPrefix(bool& first, bool spaced) {
  if (first) {
    first = false;
    return {};
  }
  return spaced ? ", " : ",";
}

inline string JsonArrayElements(const std::vector<string>& elements, bool spaced) {
  string json = "[";
  bool first = true;
  for (const auto& element : elements) {
    json += JsonArrayElementPrefix(first, spaced);
    json += element;
  }
  json.push_back(']');
  return json;
}

inline void JsonAppendObjectField(string& json, bool& first, const string& key,
                                  const string& value_json, bool spaced = false) {
  json += JsonArrayElementPrefix(first, spaced);
  json += JsonQuote(key);
  json.push_back(':');
  if (spaced) {
    json.push_back(' ');
  }
  json += value_json;
}

inline void JsonAppendObjectField(string& json, bool& first, const string& key, int64_t value,
                                  bool spaced = false) {
  JsonAppendObjectField(json, first, key, std::to_string(value), spaced);
}

inline string JsonObjectElements(const std::vector<std::pair<string, string>>& fields,
                                 bool spaced = false) {
  string json = "{";
  bool first = true;
  for (const auto& field : fields) {
    JsonAppendObjectField(json, first, field.first, field.second, spaced);
  }
  json.push_back('}');
  return json;
}

}
