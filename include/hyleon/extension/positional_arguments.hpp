#pragma once

#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

#include <cstdint>
#include <string>

namespace hyleon::extension {

using duckdb::BigIntValue;
using duckdb::BooleanValue;
using duckdb::DoubleValue;
using duckdb::idx_t;
using duckdb::IntegerValue;
using duckdb::InvalidInputException;
using duckdb::LogicalType;
using duckdb::StringValue;
using duckdb::TableFunctionBindInput;
using duckdb::Value;

inline const Value& Argument(const TableFunctionBindInput& input, idx_t index,
                             const char* function_name) {
  if (index >= input.inputs.size()) {
    throw InvalidInputException("%s: expected at least %llu positional argument(s), got %llu",
                                function_name, static_cast<uint64_t>(index + 1),
                                static_cast<uint64_t>(input.inputs.size()));
  }
  return input.inputs[index];
}

inline std::string ArgumentString(const TableFunctionBindInput& input, idx_t index,
                                  const char* function_name) {
  return Argument(input, index, function_name).ToString();
}

inline std::string ArgumentCastString(const TableFunctionBindInput& input, idx_t index,
                                      const char* function_name) {
  return StringValue::Get(
      Argument(input, index, function_name).DefaultCastAs(LogicalType::VARCHAR));
}

inline bool ArgumentBool(const TableFunctionBindInput& input, idx_t index,
                         const char* function_name) {
  return BooleanValue::Get(Argument(input, index, function_name));
}

inline bool ArgumentCastBool(const TableFunctionBindInput& input, idx_t index,
                             const char* function_name) {
  return BooleanValue::Get(
      Argument(input, index, function_name).DefaultCastAs(LogicalType::BOOLEAN));
}

inline int64_t ArgumentBigInt(const TableFunctionBindInput& input, idx_t index,
                              const char* function_name) {
  return Argument(input, index, function_name).GetValue<int64_t>();
}

inline int32_t ArgumentInt(const TableFunctionBindInput& input, idx_t index,
                           const char* function_name) {
  return IntegerValue::Get(Argument(input, index, function_name));
}

inline const Value& RequiredArgument(const TableFunctionBindInput& input, idx_t index,
                                     const char* function_name, const char* argument_name) {
  if (index >= input.inputs.size() || input.inputs[index].IsNull()) {
    throw InvalidInputException("%s: %s must not be NULL", function_name, argument_name);
  }
  return input.inputs[index];
}

inline std::string RequiredArgumentCastString(const TableFunctionBindInput& input, idx_t index,
                                              const char* function_name,
                                              const char* argument_name) {
  return StringValue::Get(RequiredArgument(input, index, function_name, argument_name)
                              .DefaultCastAs(LogicalType::VARCHAR));
}

inline int32_t RequiredArgumentInt(const TableFunctionBindInput& input, idx_t index,
                                   const char* function_name, const char* argument_name) {
  return IntegerValue::Get(RequiredArgument(input, index, function_name, argument_name)
                               .DefaultCastAs(LogicalType::INTEGER));
}

inline int64_t RequiredArgumentBigInt(const TableFunctionBindInput& input, idx_t index,
                                      const char* function_name, const char* argument_name) {
  return BigIntValue::Get(RequiredArgument(input, index, function_name, argument_name)
                              .DefaultCastAs(LogicalType::BIGINT));
}

inline double RequiredArgumentDouble(const TableFunctionBindInput& input, idx_t index,
                                     const char* function_name, const char* argument_name) {
  return DoubleValue::Get(RequiredArgument(input, index, function_name, argument_name)
                              .DefaultCastAs(LogicalType::DOUBLE));
}

}
