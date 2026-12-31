#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "duckdb/common/exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "hyleon/extension/integer_value.hpp"

namespace hyleon::extension {

using duckdb::ClientContext;
using duckdb::DBConfig;
using duckdb::Identifier;
using duckdb::idx_t;
using duckdb::InternalException;
using duckdb::InvalidInputException;
using duckdb::LogicalType;
using duckdb::LogicalTypeId;
using duckdb::NumericCast;
using duckdb::Value;
using std::string;

struct SessionOptionSpec {
  std::string_view name;
  LogicalTypeId type;
  std::string_view description;
  Value default_value;
  int64_t lowest;
  int64_t highest;
};

constexpr int64_t kSessionOptionUnbounded = INT64_MAX;

template <size_t N>
const SessionOptionSpec& FindSessionOption(const std::array<SessionOptionSpec, N>& spec,
                                           std::string_view name) {
  for (const auto& option : spec) {
    if (option.name == name) {
      return option;
    }
  }
  throw InternalException("unknown session option %s", string(name));
}

template <size_t N>
void RegisterSessionOptions(DBConfig& config, const std::array<SessionOptionSpec, N>& spec) {
  for (const auto& option : spec) {
    config.AddExtensionOption(Identifier(string(option.name)), string(option.description),
                              LogicalType(option.type), option.default_value);
  }
}

inline bool IsSessionOptionCount(const SessionOptionSpec& option) {
  return LogicalType(option.type).IsIntegral();
}

inline bool SessionOptionInSignedBounds(int64_t value, const SessionOptionSpec& option) {
  return value >= option.lowest && value <= option.highest;
}

inline bool SessionOptionInUnsignedBounds(uint64_t value, const SessionOptionSpec& option) {
  return value >= static_cast<uint64_t>(option.lowest) &&
         value <= static_cast<uint64_t>(option.highest);
}

inline bool SessionOptionValueFits(const Value& value, const SessionOptionSpec& option) {
  if (option.lowest == kSessionOptionUnbounded && option.highest == kSessionOptionUnbounded) {
    return true;
  }
  if (value.type().IsUnsigned()) {
    const auto unsigned_value = TryReadUnsignedIntegerValue(value);
    return SessionOptionInUnsignedBounds(unsigned_value.value_or(value.GetValue<uint64_t>()),
                                         option);
  }
  const auto signed_value = TryReadIntegerValue(value);
  if (signed_value) {
    return SessionOptionInSignedBounds(*signed_value, option);
  }
  return SessionOptionInUnsignedBounds(value.GetValue<uint64_t>(), option);
}

inline void RequireSessionOptionInBounds(const SessionOptionSpec& option, const Value& value) {
  if (!IsSessionOptionCount(option) || value.IsNull()) {
    return;
  }
  if (!SessionOptionValueFits(value, option)) {
    throw InvalidInputException("%s must be between %lld and %lld, %s given", string(option.name),
                                option.lowest, option.highest, value.GetValue<string>());
  }
}

inline int64_t SessionOptionAsInteger(const Value& value) {
  const auto integer_value = TryReadIntegerValue(value);
  if (integer_value) {
    return *integer_value;
  }
  return NumericCast<int64_t>(value.GetValue<uint64_t>());
}

template <size_t N>
Value ReadSessionOptionValue(ClientContext& context, const std::array<SessionOptionSpec, N>& spec,
                             std::string_view name) {
  const auto& option = FindSessionOption(spec, name);
  Value value;
  if (context.TryGetCurrentSetting(Identifier(string(option.name)), value) && !value.IsNull()) {
    return value;
  }
  return option.default_value;
}

template <size_t N>
string ReadOptionText(ClientContext& context, const std::array<SessionOptionSpec, N>& spec,
                      std::string_view name) {
  return ReadSessionOptionValue(context, spec, name).ToString();
}

template <size_t N>
idx_t ReadOptionCount(ClientContext& context, const std::array<SessionOptionSpec, N>& spec,
                      std::string_view name) {
  const auto value = ReadSessionOptionValue(context, spec, name);
  RequireSessionOptionInBounds(FindSessionOption(spec, name), value);
  return NumericCast<idx_t>(value.template GetValue<uint64_t>());
}

template <size_t N>
int64_t ReadOptionInteger(ClientContext& context, const std::array<SessionOptionSpec, N>& spec,
                          std::string_view name) {
  const auto value = ReadSessionOptionValue(context, spec, name);
  RequireSessionOptionInBounds(FindSessionOption(spec, name), value);
  return SessionOptionAsInteger(value);
}

template <size_t N>
bool ReadOptionFlag(ClientContext& context, const std::array<SessionOptionSpec, N>& spec,
                    std::string_view name) {
  return ReadSessionOptionValue(context, spec, name).template GetValue<bool>();
}

}
