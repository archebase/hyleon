#pragma once

#include <exception>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include "duckdb/common/exception.hpp"
#include "hyleon/common/failure/errors.hpp"

namespace hyleon::common::failure {
using namespace ::duckdb;

inline bool HyleonIsFatalException(const std::exception& error,
                                   ::hyleon::common::failure::FailureGranularity scope =
                                       ::hyleon::common::failure::FailureGranularity::Row) {
  return ::hyleon::common::failure::IsFatalException(error, scope);
}

inline std::string HyleonDescribeCaughtException(std::string_view fallback_message) {
  try {
    throw;
  } catch (const std::exception& error) {
    return error.what();
  } catch (...) {
    return std::string(fallback_message);
  }
}

inline void HyleonRethrowIfFatal(const std::exception& error,
                                 ::hyleon::common::failure::FailureGranularity scope =
                                     ::hyleon::common::failure::FailureGranularity::Row) {
  if (!HyleonIsFatalException(error, scope)) {
    return;
  }
  std::rethrow_exception(std::current_exception());
}

[[noreturn]] inline void HyleonRethrowNonStandard() {
  std::rethrow_exception(std::current_exception());
}

struct HyleonClassifiedMessage {
  ExceptionType type = ExceptionType::INVALID;
  std::string message;
  bool parsed = false;
};

inline constexpr std::string_view kExceptionMessageKey = R"("exception_message":")";

inline std::string HyleonDecodedExceptionMessage(std::string_view encoded) {
  const auto begin = encoded.find(kExceptionMessageKey);
  if (begin == std::string_view::npos) {
    return {};
  }
  const auto position = begin + kExceptionMessageKey.size();
  const auto end = encoded.find('"', position);
  const std::string_view body = encoded.substr(
      position, end == std::string_view::npos ? std::string_view::npos : end - position);
  std::string decoded;
  for (size_t index = 0; index < body.size(); index++) {
    const char current = body[index];
    if (current != '\\' || index + 1 >= body.size()) {
      decoded.push_back(current);
      continue;
    }
    index++;
    const char escaped = body[index];
    char expanded = escaped;
    if (escaped == 'n') {
      expanded = '\n';
    } else if (escaped == 't') {
      expanded = '\t';
    }
    decoded.push_back(expanded);
  }
  return decoded;
}

inline HyleonClassifiedMessage HyleonClassifyExceptionMessage(const std::string& text) {
  static const std::string kTypeKey = R"("exception_type":")";
  HyleonClassifiedMessage classified;
  classified.message = text;
  const auto type_begin = text.find(kTypeKey);
  if (type_begin == std::string::npos) {
    return classified;
  }
  const auto type_start = type_begin + kTypeKey.size();
  const auto type_end = text.find('"', type_start);
  if (type_end == std::string::npos) {
    return classified;
  }
  classified.type =
      Exception::StringToExceptionType(text.substr(type_start, type_end - type_start));
  classified.parsed = true;
  std::string payload = HyleonDecodedExceptionMessage(text);
  if (payload.empty()) {
    return classified;
  }
  classified.message = std::move(payload);
  return classified;
}

class HyleonFatalException : public FatalException {
public:
  HyleonFatalException(ExceptionType type, const std::string& message)
      : FatalException(type, message) {}
};

inline void HyleonThrowFatal(ExceptionType type, const std::string& message) {
  throw HyleonFatalException(type, message);
}

inline void HyleonRethrowFatalAsFatal(const std::exception& error) {
  if (HyleonIsFatalException(error, ::hyleon::common::failure::FailureGranularity::Protocol)) {
    std::rethrow_exception(std::current_exception());
  }
  const auto* duck_error = dynamic_cast<const Exception*>(&error);
  if (duck_error == nullptr) {
    throw FatalException(error.what());
  }
  auto classified = HyleonClassifyExceptionMessage(duck_error->what());
  if (!classified.parsed) {
    throw FatalException(duck_error->what());
  }
  HyleonThrowFatal(classified.type, classified.message);
}

inline void HyleonRethrowFatalAsFatal(ExceptionType type, const std::string& message) {
  HyleonThrowFatal(type, message);
}

template <class BODY>
void HyleonRunOrTranslateFailure(const std::string& operation, BODY&& body) {
  try {
    std::forward<BODY>(body)();
  } catch (const IOException& error) {
    throw IOException("%s: %s", operation, error.what());
  } catch (std::exception& error) {
    HyleonRethrowIfFatal(error, ::hyleon::common::failure::FailureGranularity::Row);
    throw InvalidInputException("%s: %s", operation, error.what());
  } catch (...) {
    HyleonRethrowFatalAsFatal(ExceptionType::INVALID_INPUT,
                              operation + ": it failed with a non-standard exception");
  }
}

}
