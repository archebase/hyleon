#pragma once

#include <exception>
#include <new>
#include <string>
#include <utility>

#include "hyleon/common/failure/exception_classify.hpp"

namespace hyleon::storage {

using duckdb::FatalException;
using hyleon::common::HyleonRethrowFatalAsFatal;

template <class BODY>
void HyleonRunAndRethrowFatalAsFatal(BODY&& body) {
  try {
    std::forward<BODY>(body)();
  } catch (const std::exception& error) {
    HyleonRethrowFatalAsFatal(error);
    throw;
  } catch (...) {
    throw FatalException("the operation failed with an exception that is not a std::exception");
  }
}

template <class BODY>
void HyleonRunIgnoringExceptions(BODY&& body) noexcept {
  try {
    std::forward<BODY>(body)();
  } catch (...) {
    return;
  }
}

}
