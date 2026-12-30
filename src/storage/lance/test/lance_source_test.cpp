#include "catch.hpp"

#include <exception>
#include <string>
#include <utility>

#include "hyleon/common/failure/exception_classify.hpp"
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::failure;

namespace {

using duckdb::Exception;
using duckdb::ExceptionType;
using ::hyleon::common::failure::HyleonClassifyExceptionMessage;
using ::hyleon::common::failure::HyleonRethrowFatalAsFatal;

::hyleon::common::failure::HyleonClassifiedMessage ClassifyRethrow(std::exception_ptr raised) {
  try {
    std::rethrow_exception(std::move(raised));
  } catch (const std::exception& error) {
    try {
      HyleonRethrowFatalAsFatal(error);
    } catch (const std::exception& fatal) {
      return HyleonClassifyExceptionMessage(fatal.what());
    }
  }
  return ::hyleon::common::failure::HyleonClassifiedMessage{};
}

}

TEST_CASE("a cancelled pushdown is not turned into a reason to give up", "[lance_source]") {
  const auto classified = ClassifyRethrow(std::make_exception_ptr(duckdb::InterruptException()));
  REQUIRE(classified.parsed);
  REQUIRE((classified.type == ExceptionType::INTERRUPT));
}

TEST_CASE("a cancelled replaced-version cleanup stays a cancellation", "[lance_source]") {
  REQUIRE_THROWS_AS(
      [] {
        try {
          throw duckdb::InterruptException();
        } catch (const std::exception& error) {
          ::hyleon::common::failure::HyleonRethrowIfFatal(error);
        }
      }(),
      duckdb::InterruptException);
}

TEST_CASE("an ordinary pushdown failure keeps its own type", "[lance_source]") {
  const auto classified = ClassifyRethrow(std::make_exception_ptr(
      Exception(ExceptionType::IO, "the exec plan could not read the dataset")));
  REQUIRE(classified.parsed);
  REQUIRE((classified.type == ExceptionType::IO));
  REQUIRE((classified.message == "the exec plan could not read the dataset"));
}
