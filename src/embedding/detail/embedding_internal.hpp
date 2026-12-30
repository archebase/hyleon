#pragma once

#include <exception>
#include <new>
#include <string>
#include <string_view>

namespace hyleon::embedding::detail {

inline constexpr const char* kUnknownEngineError = "unknown error";

inline std::string OperationErrorText(std::string_view operation, const char* detail) {
  return std::string(operation) + ": " + (detail != nullptr ? detail : kUnknownEngineError);
}

inline std::string OperationOutOfMemoryText(std::string_view operation) {
  return std::string(operation) + ": out of memory";
}

inline std::string OperationUnreasonedFailureText(std::string_view operation) {
  return std::string(operation) + ": the operation failed without a reason";
}

template <class FALLBACK, class RECORD, class BODY>
FALLBACK AbiBoundary(const char* operation, RECORD record, FALLBACK failure, BODY body) {
  try {
    return body();
  } catch (const std::bad_alloc&) {
    record(OperationOutOfMemoryText(operation));
  } catch (const std::exception& error) {
    record(OperationErrorText(operation, error.what()));
  } catch (...) {
    record(OperationUnreasonedFailureText(operation));
  }
  return failure;
}

}
