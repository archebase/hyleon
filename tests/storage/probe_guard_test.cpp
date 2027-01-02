#include "catch.hpp"

#include "hyleon/sql/optimizer/lance_expr_ir.hpp"
#include "hyleon/sql/optimizer/lance_pushdown_probe.hpp"

#include <new>
#include <stdexcept>
#include <string>

using namespace hyleon::storage;
using namespace hyleon::sql;

namespace {

using duckdb::FatalException;
using duckdb::InternalException;
using duckdb::InterruptException;
using duckdb::InvalidInputException;
using duckdb::InvalidTypeException;
using duckdb::LogicalType;
using duckdb::NotImplementedException;
using duckdb::OutOfMemoryException;
using duckdb::Value;
using ::hyleon::storage::LancePushdownAllows;

template <typename Failure, typename Probe>
void RequireProbeFatalFailureRethrown(Probe probe) {
  REQUIRE_THROWS_AS(LancePushdownAllows(probe), Failure);
}

}

TEST_CASE("Lance probes swallow only an unencodable expression", "[lance_probe_guard]") {
  bool ran = false;
  REQUIRE(LancePushdownAllows([&] { ran = true; }));
  REQUIRE(ran);

  REQUIRE_FALSE(LancePushdownAllows([] { throw std::runtime_error("probe failed"); }));
  REQUIRE_THROWS_AS(LancePushdownAllows([] { throw 7; }), FatalException);

  RequireProbeFatalFailureRethrown<OutOfMemoryException>(
      [] { throw OutOfMemoryException("probe out of memory"); });
  RequireProbeFatalFailureRethrown<std::bad_alloc>([] { throw std::bad_alloc(); });
  RequireProbeFatalFailureRethrown<InterruptException>([] { throw InterruptException(); });
  RequireProbeFatalFailureRethrown<FatalException>([] { throw FatalException("probe fatal"); });
  RequireProbeFatalFailureRethrown<InternalException>(
      [] { throw InternalException("probe internal"); });
}

TEST_CASE("Lance probes name the failures they propagate", "[lance_probe_guard]") {
  REQUIRE(LancePushdownRethrows(OutOfMemoryException("probe out of memory")));
  REQUIRE(LancePushdownRethrows(std::bad_alloc()));
  REQUIRE(LancePushdownRethrows(InterruptException()));
  REQUIRE(LancePushdownRethrows(FatalException("probe fatal")));
  REQUIRE(LancePushdownRethrows(InternalException("probe internal")));
  REQUIRE_FALSE(LancePushdownRethrows(std::runtime_error("probe failed")));
}

TEST_CASE("Lance constant cast probe keeps encodable values", "[lance_probe_guard]") {
  Value cast_value;
  REQUIRE(LanceTryCastConstant(Value::BIGINT(7), LogicalType::VARCHAR, cast_value));
  REQUIRE((cast_value == Value("7")));

  std::string literal_ir;
  REQUIRE(TryEncodeLanceExprIRLiteral(Value::BIGINT(7), literal_ir));
  REQUIRE_FALSE(literal_ir.empty());

  Value unchanged = Value::BIGINT(7);
  REQUIRE_FALSE(LanceTryCastConstant(Value("not a number"), LogicalType::BIGINT, unchanged));
  REQUIRE((unchanged == Value::BIGINT(7)));
}

TEST_CASE("Lance probes swallow every non fatal failure family", "[lance_probe_guard]") {
  REQUIRE(LancePushdownAllows([] {}));
  REQUIRE_FALSE(LancePushdownAllows([] { throw InvalidInputException("probe invalid input"); }));
  REQUIRE_FALSE(LancePushdownAllows([] { throw InvalidTypeException("probe type"); }));
  REQUIRE_FALSE(LancePushdownAllows([] { throw NotImplementedException("probe unsupported"); }));
  REQUIRE_FALSE(LancePushdownAllows([] { throw std::out_of_range("probe range"); }));
  REQUIRE_THROWS_AS(LancePushdownAllows([] { throw 7; }), FatalException);
}
