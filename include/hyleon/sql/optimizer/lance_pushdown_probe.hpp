#pragma once

#include <exception>
#include <utility>

#include "duckdb/common/types/value.hpp"
#include "hyleon/common/failure/exception_classify.hpp"

namespace hyleon::storage {

using duckdb::FatalException;
using duckdb::LogicalType;
using duckdb::Value;

inline bool LancePushdownRethrows(const std::exception& error) {
  return HyleonIsFatalException(error, ::hyleon::common::FailureGranularity::Row);
}

template <class FN>
bool LancePushdownAllows(FN&& probe) {
  try {
    std::forward<FN>(probe)();
    return true;
  } catch (const std::exception& error) {
    if (LancePushdownRethrows(error)) {
      throw;
    }
    return false;
  } catch (...) {
    throw FatalException("the Lance probe threw a value that is not a std::exception");
  }
}

inline bool LanceTryCastConstant(const Value& value, const LogicalType& target_type, Value& out) {
  return LancePushdownAllows([&] { out = value.DefaultCastAs(target_type); });
}

}  // namespace hyleon::storage
