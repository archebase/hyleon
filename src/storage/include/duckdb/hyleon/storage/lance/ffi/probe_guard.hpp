#pragma once

#include <exception>
#include <utility>

#include "duckdb/common/types/value.hpp"
#include "hyleon/common/failure/exception_classify.hpp"
using namespace ::hyleon::common::failure;

namespace duckdb::hyleon::storage::lance::ffi {

inline bool LanceProbeRethrows(const std::exception& error) {
  return HyleonIsFatalException(error, ::hyleon::common::failure::FailureGranularity::Row);
}

template <class FN>
bool LanceProbeAllows(FN&& probe) {
  try {
    std::forward<FN>(probe)();
    return true;
  } catch (const std::exception& error) {
    if (LanceProbeRethrows(error)) {
      throw;
    }
    return false;
  } catch (...) {
    throw FatalException("the Lance probe threw a value that is not a std::exception");
  }
}

inline bool LanceTryCastConstant(const Value& value, const LogicalType& target_type, Value& out) {
  return LanceProbeAllows([&] { out = value.DefaultCastAs(target_type); });
}

}
