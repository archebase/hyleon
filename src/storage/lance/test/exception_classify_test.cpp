#include "catch.hpp"
#include "hyleon/common/failure/errors.hpp"

#include "hyleon/common/failure/exception_classify.hpp"

#include <exception>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
namespace duckdb::hyleon::storage::lance {}
using namespace duckdb::hyleon::storage::lance;
using namespace ::hyleon::common::failure;

namespace {

using duckdb::Exception;
using duckdb::ExceptionType;
using duckdb::FatalException;
using duckdb::InternalException;
using duckdb::InterruptException;
using duckdb::InvalidInputException;
using duckdb::IOException;
using duckdb::OutOfMemoryException;
using ::hyleon::common::failure::HyleonRethrowIfFatal;

template <class FN>
bool RethrowsFatal(FN&& thrower) {
  try {
    std::forward<FN>(thrower)();
  } catch (const std::exception& error) {
    try {
      HyleonRethrowIfFatal(error);
    } catch (...) {
      return true;
    }
  }
  return false;
}

}

TEST_CASE("The shared classifier rethrows fatal exceptions", "[exception_classify]") {
  REQUIRE(RethrowsFatal([] { throw OutOfMemoryException("out of memory"); }));
  REQUIRE(RethrowsFatal([] { throw std::bad_alloc(); }));
  REQUIRE(RethrowsFatal([] { throw InterruptException(); }));
  REQUIRE(RethrowsFatal([] { throw FatalException("fatal"); }));
  REQUIRE(RethrowsFatal([] { throw InternalException("internal"); }));
}

TEST_CASE("The shared classifier returns for ordinary exceptions", "[exception_classify]") {
  REQUIRE_FALSE(RethrowsFatal([] { throw std::runtime_error("ordinary"); }));
}

TEST_CASE("The shared classifier treats a row-recoverable storage failure as ordinary",
          "[exception_classify]") {
  REQUIRE_FALSE(HyleonIsFatalException(IOException("cannot read the dataset")));
  REQUIRE_FALSE(RethrowsFatal([] { throw IOException("cannot write the dataset"); }));
  REQUIRE_NOTHROW([] {
    try {
      throw IOException("cannot write the dataset");
    } catch (const std::exception& error) {
      HyleonRethrowIfFatal(error);
    }
  }());
}

TEST_CASE("The shared classifier keeps a protocol-scoped storage failure fatal",
          "[exception_classify]") {
  using ::hyleon::common::failure::FailureGranularity;
  REQUIRE(HyleonIsFatalException(IOException("the storage backend stopped responding"),
                                 FailureGranularity::Protocol));
  REQUIRE_THROWS_AS(
      [] {
        try {
          throw IOException("the storage backend stopped responding");
        } catch (const std::exception& error) {
          HyleonRethrowIfFatal(error, FailureGranularity::Protocol);
        }
      }(),
      IOException);
}

TEST_CASE("The non-standard fallback rethrows whatever is in flight", "[exception_classify]") {
  const auto rethrown = [] {
    try {
      throw 7;
    } catch (...) {
      HyleonRethrowNonStandard();
    }
    return 0;
  };
  REQUIRE_THROWS_AS(rethrown(), int);
}

TEST_CASE("The shared classifier names the fatal exception set", "[exception_classify]") {
  REQUIRE(HyleonIsFatalException(OutOfMemoryException("out of memory")));
  REQUIRE(HyleonIsFatalException(std::bad_alloc()));
  REQUIRE(HyleonIsFatalException(InterruptException()));
  REQUIRE(HyleonIsFatalException(FatalException("fatal")));
  REQUIRE(HyleonIsFatalException(InternalException("internal")));
  REQUIRE_FALSE(HyleonIsFatalException(std::runtime_error("ordinary")));
}

TEST_CASE("The shared classifier keeps the original exception type", "[exception_classify]") {
  REQUIRE_THROWS_AS(
      [] {
        try {
          throw OutOfMemoryException("out of memory");
        } catch (const std::exception& error) {
          HyleonRethrowIfFatal(error);
        }
      }(),
      OutOfMemoryException);
}

TEST_CASE("The fatal conversion keeps an ordinary exception type", "[exception_classify]") {
  const auto run = [](Exception error) {
    try {
      try {
        throw std::move(error);
      } catch (const std::exception& raised) {
        HyleonRethrowFatalAsFatal(raised);
      }
    } catch (const std::exception& fatal) {
      return HyleonClassifyExceptionMessage(fatal.what());
    }
    return ::hyleon::common::failure::HyleonClassifiedMessage{};
  };

  const auto io = run(Exception(ExceptionType::IO, "the source went away"));
  REQUIRE(io.parsed);
  REQUIRE((io.type == ExceptionType::IO));
  REQUIRE((io.message == "the source went away"));

  const auto invalid = run(InvalidInputException("the file is not an mcap container"));
  REQUIRE((invalid.type == ExceptionType::INVALID_INPUT));
  REQUIRE((invalid.message == "the file is not an mcap container"));

  const auto parser = run(Exception(ExceptionType::PARSER, "'nope' is not a type name"));
  REQUIRE((parser.type == ExceptionType::PARSER));
  REQUIRE((parser.message == "'nope' is not a type name"));
}

TEST_CASE("The fatal conversion keeps the type of the fatal exceptions", "[exception_classify]") {
  const auto interrupt = [] {
    try {
      throw InterruptException();
    } catch (const std::exception& raised) {
      HyleonRethrowFatalAsFatal(raised);
    }
  };
  const auto memory = [] {
    try {
      throw OutOfMemoryException("out of memory");
    } catch (const std::exception& raised) {
      HyleonRethrowFatalAsFatal(raised);
    }
  };

  REQUIRE_THROWS_AS(interrupt(), InterruptException);
  REQUIRE_THROWS_AS(memory(), OutOfMemoryException);
}

TEST_CASE("A message without the encoder keeps its text and reports no type",
          "[exception_classify]") {
  const auto plain = HyleonClassifyExceptionMessage("the dataset is gone");
  REQUIRE_FALSE(plain.parsed);
  REQUIRE((plain.type == ExceptionType::INVALID));
  REQUIRE((plain.message == "the dataset is gone"));
}

TEST_CASE("The shared classifier rethrows the handled exception it is handed",
          "[exception_classify]") {
  REQUIRE_THROWS_AS(
      [] {
        try {
          throw InterruptException();
        } catch (const std::exception& error) {
          HyleonRethrowIfFatal(error);
        }
      }(),
      InterruptException);
  REQUIRE_NOTHROW([] {
    try {
      throw Exception(ExceptionType::IO, "the source went away");
    } catch (const std::exception& error) {
      HyleonRethrowIfFatal(error);
    }
  }());
}

TEST_CASE("the encoded message key decodes without the JSON envelope", "[exception_classify]") {
  const auto decoded = ::hyleon::common::failure::HyleonDecodedExceptionMessage(
      R"({"exception_type":"Invalid Input","exception_message":"line one\nline\ttwo done"})");
  REQUIRE((decoded == "line one\nline\ttwo done"));
}

TEST_CASE("a plain message has no encoded message key to decode", "[exception_classify]") {
  REQUIRE(::hyleon::common::failure::HyleonDecodedExceptionMessage("the dataset is gone").empty());
  REQUIRE(::hyleon::common::failure::HyleonDecodedExceptionMessage(R"({"exception_message":""})")
              .empty());
}

TEST_CASE("a failed operation keeps a storage failure and names the operation",
          "[exception_classify]") {
  try {
    HyleonRunOrTranslateFailure("cannot write /tmp/out",
                                [] { throw Exception(ExceptionType::IO, "no space"); });
    FAIL("a storage failure escaped the operation");
  } catch (const std::exception& error) {
    INFO(error.what());
    REQUIRE((std::string(error.what()).find("cannot write /tmp/out: ") != std::string::npos));
    REQUIRE((std::string(error.what()).find("no space") != std::string::npos));
  }
}

TEST_CASE("a failed operation reports an ordinary exception as invalid input",
          "[exception_classify]") {
  try {
    HyleonRunOrTranslateFailure("cannot write /tmp/out",
                                [] { throw std::runtime_error("the channel is missing"); });
    FAIL("an ordinary exception escaped the operation");
  } catch (const std::exception& error) {
    const auto classified = HyleonClassifyExceptionMessage(error.what());
    INFO(error.what());
    REQUIRE((classified.type == ExceptionType::INVALID_INPUT));
    REQUIRE((classified.message == "cannot write /tmp/out: the channel is missing"));
  }
}

TEST_CASE("a failed operation keeps a fatal exception fatal", "[exception_classify]") {
  REQUIRE_THROWS_AS(
      [] {
        HyleonRunOrTranslateFailure("cannot write /tmp/out",
                                    [] { throw OutOfMemoryException("out of memory"); });
      }(),
      OutOfMemoryException);
  REQUIRE_THROWS_AS(
      [] {
        HyleonRunOrTranslateFailure("cannot write /tmp/out", [] { throw InterruptException(); });
      }(),
      InterruptException);
  REQUIRE_THROWS_AS(
      [] {
        HyleonRunOrTranslateFailure("cannot write /tmp/out",
                                    [] { throw InternalException("the writer broke"); });
      }(),
      InternalException);
}

TEST_CASE("a failed operation turns a non-standard exception into a fatal one, not a refusal",
          "[exception_classify]") {
  try {
    HyleonRunOrTranslateFailure("cannot write /tmp/out", [] { throw 7; });
    FAIL("a non-standard exception escaped the operation");
  } catch (const std::exception& error) {
    const auto classified = HyleonClassifyExceptionMessage(error.what());
    INFO(error.what());
    REQUIRE((classified.type == ExceptionType::INVALID_INPUT));
    REQUIRE(
        (classified.message == "cannot write /tmp/out: it failed with a non-standard exception"));
    REQUIRE_THROWS_AS(HyleonRethrowFatalAsFatal(error), FatalException);
  }
}

TEST_CASE("a failed operation that returns normally stays silent", "[exception_classify]") {
  REQUIRE_NOTHROW(HyleonRunOrTranslateFailure("cannot write /tmp/out", [] {}));
}

TEST_CASE("the classified message and the decoded message extract the same text",
          "[exception_classify]") {
  const std::string encoded =
      R"({"exception_type":"Binder Error","exception_message":"cannot bind 12"})";
  const auto classified = HyleonClassifyExceptionMessage(encoded);
  REQUIRE((classified.parsed && classified.message == "cannot bind 12"));
  REQUIRE((::hyleon::common::failure::HyleonDecodedExceptionMessage(encoded) == "cannot bind 12"));
}
