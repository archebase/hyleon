#pragma once

#include <cstdint>
#include <initializer_list>
#include <string>

#include "duckdb/common/common.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "hyleon/common/text/ascii_case.hpp"

namespace hyleon::extension {

using duckdb::BigIntValue;
using duckdb::BooleanValue;
using duckdb::CopyInfo;
using duckdb::CopyOption;
using duckdb::CopyOptionMode;
using duckdb::CopyOptionsInput;
using duckdb::DConstants;
using duckdb::DoubleValue;
using duckdb::Identifier;
using duckdb::idx_t;
using duckdb::InternalException;
using duckdb::InvalidInputException;
using duckdb::LogicalType;
using duckdb::StringValue;
using duckdb::Value;
using duckdb::vector;

inline const Value* CopyOptionValue(const CopyInfo& info, const std::string& name) {
  const auto found = info.options.find(Identifier(name));
  if (found == info.options.end() || found->second.empty() || found->second[0].IsNull()) {
    return nullptr;
  }
  return &found->second[0];
}

inline bool CopyOptionSupplied(const CopyInfo& info, const std::string& name) {
  return info.options.find(Identifier(name)) != info.options.end();
}

inline std::string StringOption(const CopyInfo& info, const std::string& name,
                                const std::string& fallback) {
  const auto* value = CopyOptionValue(info, name);
  return value == nullptr ? fallback : StringValue::Get(*value);
}

inline int64_t IntegerOption(const CopyInfo& info, const std::string& name, int64_t fallback) {
  const auto* value = CopyOptionValue(info, name);
  return value == nullptr ? fallback : BigIntValue::Get(value->DefaultCastAs(LogicalType::BIGINT));
}

inline double DoubleOption(const CopyInfo& info, const std::string& name, double fallback) {
  const auto* value = CopyOptionValue(info, name);
  return value == nullptr ? fallback : DoubleValue::Get(value->DefaultCastAs(LogicalType::DOUBLE));
}

inline int64_t BoundedIntegerOption(const CopyInfo& info, const std::string& name, int64_t fallback,
                                    int64_t minimum, int64_t maximum) {
  const auto value = IntegerOption(info, name, fallback);
  if (value < minimum || value > maximum) {
    throw InvalidInputException("%s must be between %lld and %lld, %lld given",
                                ::hyleon::common::UnfoldAscii(name), minimum, maximum, value);
  }
  return value;
}

inline double BoundedDoubleOption(const CopyInfo& info, const std::string& name, double fallback,
                                  double minimum, double maximum) {
  const auto value = DoubleOption(info, name, fallback);
  if (!(value >= minimum) || !(value <= maximum)) {
    throw InvalidInputException("%s must be between %g and %g, %g given",
                                ::hyleon::common::UnfoldAscii(name), minimum, maximum, value);
  }
  return value;
}

inline bool BoolOption(const CopyInfo& info, const std::string& name) {
  const auto* value = CopyOptionValue(info, name);
  return value != nullptr && BooleanValue::Get(value->DefaultCastAs(LogicalType::BOOLEAN));
}

struct CopyOptionEntry {
  const char* name;
  LogicalType type;
};

class CopyOptionTable {
public:
  CopyOptionTable(std::initializer_list<CopyOptionEntry> entries) : entries_(entries) {}

  CopyOptionTable(const CopyOptionTable&) = default;
  CopyOptionTable(CopyOptionTable&&) = default;
  CopyOptionTable& operator=(const CopyOptionTable&) = delete;
  CopyOptionTable& operator=(CopyOptionTable&&) = delete;
  ~CopyOptionTable() = default;

  void Register(CopyOptionsInput& input) const {
    for (const auto& entry : entries_) {
      input.options[entry.name] = CopyOption(entry.type, CopyOptionMode::WRITE_ONLY);
    }
  }

  const CopyOptionEntry& operator[](const char* name) const {
    for (const auto& entry : entries_) {
      if (std::string(entry.name) == name) {
        return entry;
      }
    }
    throw InternalException("COPY option %s is not in this format's option table", name);
  }

  std::string Read(const CopyInfo& info, const char* name, const std::string& fallback) const {
    return StringOption(info, (*this)[name].name, fallback);
  }

  int64_t Read(const CopyInfo& info, const char* name, int64_t fallback) const {
    return IntegerOption(info, (*this)[name].name, fallback);
  }

  bool Read(const CopyInfo& info, const char* name) const {
    return BoolOption(info, (*this)[name].name);
  }

private:
  vector<CopyOptionEntry> entries_;
};

inline idx_t FindColumn(const vector<Identifier>& names, const char* name) {
  for (idx_t index = 0; index < names.size(); index++) {
    if (names[index] == name) {
      return index;
    }
  }
  return DConstants::INVALID_INDEX;
}

}
