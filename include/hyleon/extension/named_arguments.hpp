#pragma once

#include <cstdint>
#include <string>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/function/table_function.hpp"

namespace hyleon::extension {

using duckdb::Identifier;
using duckdb::InvalidInputException;
using duckdb::LogicalType;
using duckdb::TableFunctionBindInput;
using duckdb::Value;

inline const Value* NamedArgument(const TableFunctionBindInput& input, const char* name) {
  const auto found = input.named_parameters.find(Identifier(name));
  if (found == input.named_parameters.end() || found->second.IsNull()) {
    return nullptr;
  }
  return &found->second;
}

inline std::string StringArgument(const TableFunctionBindInput& input, const char* name,
                                  const std::string& fallback) {
  const auto* value = NamedArgument(input, name);
  if (value == nullptr) {
    return fallback;
  }
  return value->DefaultCastAs(LogicalType::VARCHAR).GetValue<std::string>();
}

inline int64_t IntegerArgument(const TableFunctionBindInput& input, const char* name,
                               int64_t fallback) {
  const auto* value = NamedArgument(input, name);
  if (value == nullptr) {
    return fallback;
  }
  return value->DefaultCastAs(LogicalType::BIGINT).GetValue<int64_t>();
}

inline double DoubleArgument(const TableFunctionBindInput& input, const char* name,
                             double fallback) {
  const auto* value = NamedArgument(input, name);
  if (value == nullptr) {
    return fallback;
  }
  return value->DefaultCastAs(LogicalType::DOUBLE).GetValue<double>();
}

inline bool BooleanArgument(const TableFunctionBindInput& input, const char* name, bool fallback) {
  const auto* value = NamedArgument(input, name);
  if (value == nullptr) {
    return fallback;
  }
  return value->DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
}

inline int32_t GopFramesArgument(const TableFunctionBindInput& input, int32_t fallback) {
  int32_t gop_frames = fallback;
  if (input.inputs.size() > 1 && !input.inputs[1].IsNull()) {
    const auto read = input.inputs[1].DefaultCastAs(LogicalType::INTEGER).GetValue<int32_t>();
    if (read < 1) {
      throw InvalidInputException("gop_frames must be at least 1, %d given", read);
    }
    gop_frames = read;
  }
  return gop_frames;
}

}
